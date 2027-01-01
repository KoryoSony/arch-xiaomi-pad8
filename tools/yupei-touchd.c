// yupei-touchd: touch input for the Xiaomi Pad 8 without Xiaomi's THP HAL.
//
// The NT36532 touch controller runs in Xiaomi "THP" mode: it streams raw
// mutual-capacitance frames (60 x 40 cells, 120 Hz) and expects Android's
// proprietary libtouchreport to compute finger positions. This daemon reads
// the frames from /dev/xiaomi-touch (interface from Xiaomi's GPL touch
// driver), finds fingers itself and publishes them as a standard multi-touch
// screen through uinput ("yupei-thp-touch", 0..3199 x 0..2135, landscape).
//
// Frame: struct tp_frame { s64 time_ns; u64 frame_cnt; int fod_pressed;
// int fod_trackingId; char tp_raw[]; }; tp_raw[56] = type (3 = finger),
// [48]/[49] = cols/rows, int16 matrix at tp_raw + 64. A finger raises the
// cell values by ~1000 over a baseline of ~10000; noise is ~20.
// Measured orientation: column 0..59 = screen left..right, row 39..0 = top..bottom.
//
// Pipeline, every frame (none are skipped: a quick tap lasts only a few):
//  1. signal = raw - baseline; the baseline follows slow drift, is re-taken
//     when the charger is plugged/unplugged (it shifts the readings) and
//     corrects a baseline captured under a finger when that finger lifts.
//  2. contacts = local maxima, merged when two maxima belong to one blob;
//     position by Gaussian sub-cell interpolation of the peak and its
//     neighbours (no inward bias at the screen edges, unlike a clipped
//     centroid: the keyboard's bottom row is on the edge).
//  3. tracking: each finger is matched to the nearest contact around where
//     it is predicted to be (position + velocity); the search radius grows
//     with speed. A contact that is not near any finger is a new touch, so
//     two quick taps on different keys stay two taps.
//  4. a finger goes down at the first frame above T_DOWN and up as soon as
//     its contact falls below T_UP (hysteresis); fast-moving fingers may
//     skip one weak frame.
//  5. 1-euro filter: steady when still, no lag when moving.
//  6. 240 Hz output: the controller scans at 120 Hz, the panel runs at
//     144 Hz, so some refreshes would see no new position and a drag would
//     judder (two moves in one refresh, none in the next). While a finger
//     moves, each frame is reported in two steps half a frame apart: the
//     midpoint to the new position at once, the position itself ~4 ms later.
//     Every refresh then gets a fresh, evenly spaced position. Slow or still
//     fingers, touch down and lift are reported at once.
//     YUPEI_TOUCH_INTERP=0 turns this off.
//  7. Folio cover: while the magnetic cover (xiaomi-hall SW_LID) is closed,
//     all touches are lifted and frames are ignored (the cover lies on the
//     glass); after it opens the baseline is taken again.
//  8. SIGUSR1 (sent after resume from suspend): take a new baseline.
//
// Testing without the screen:
//   YUPEI_TOUCH_RECORD=file  also append every frame to file
//   yupei-touchd --replay file   run a recording through the decoder and
//                                print the touch events instead of uinput
//
// Build: gcc -O2 -static -o yupei-touchd yupei-touchd.c -lm
#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <math.h>
#include <stddef.h>
#include <poll.h>
#include <signal.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

typedef struct {
	uint16_t x_resolution, y_resolution, rx_num, tx_num;
	uint8_t super_resolution_factor, frame_data_page_size, frame_data_buf_size;
	uint8_t raw_data_page_size, raw_data_buf_size;
	uint8_t lockdown_info[8];
	char config_file_name[64], driver_version[64], fw_version[64];
	uint8_t temp_change_value;
} hardware_param_t;

enum { COMMON_DATA_CMD, HARDWARE_PARAM_CMD, SELECT_MMAP_CMD, SELECT_TOUCH_ID,
       GET_FRAME_DATA_INDEX, RAW_DATA_INDEX, UPDATE_REPORT_POINT };
struct tp_frame_hdr { int64_t time_ns; uint64_t frame_cnt; int32_t fod_pressed, fod_tracking; };

#define SCREEN_W 3200
#define SCREEN_H 2136
#define MAXCELLS (64 * 64)
#define MAXF 10
#define MAXC 32

// Signal thresholds (raw counts above baseline; a finger peaks at ~600-1500).
static int T_DOWN = 260;   // a new touch
static int T_UP = 140;     // a touching finger lifts below this
#define T_STUCK 150        // baseline below raw by this much: taken under a finger
#define DRIFT 0.002f       // baseline drift per frame (~4 s at 120 Hz); 0.02 (0.4 s)
                           // absorbed slowly approaching or lightly resting fingers
#define DRIFT_GUARD 3      // cells around a touching finger whose baseline is frozen
#define PALM_AREA 22       // cells >= half the peak in the 5x5 window: a palm, not a finger
#define BOOST_EVERY_NS 100000000LL  // keep the GPU/CPU boost alive during a gesture
#define CHARGER_ONLINE "/sys/class/power_supply/usb/online"

// Tracking.
#define MATCH_BASE_PX 160.0    // search radius around the predicted position
#define MATCH_SPEED_K 1.6      // + this many frames of travel at current speed
#define MATCH_MAX_PX 420.0
#define FAST_PX_S 1500.0       // above this a finger may skip one weak frame

// 1-euro filter (Casiez et al.), per axis, in pixels.
#define EURO_MINCUT 4.0        // Hz, at rest (measured: 0.5 px jitter, 2 ms lag at 1500 px/s)
#define EURO_BETA 0.05         // cutoff increase per px/s
#define EURO_DCUT 1.0

// Sensor cell <-> screen pixel. Cell centres sit half a cell inside the
// screen edges: mapping the first and last cell onto the edges themselves
// (the old cx / (C - 1) * (W - 1)) stretched Y by 2.5 %, so touches landed up
// to 27 px off at the top and bottom (measured with a 12-point target page:
// on the on-screen keyboard, taps hit the row below). AIM_Y: a finger's
// contact centre lies below the point the user aims at (measured +14 px,
// ~1 mm, over the whole screen once the stretch was fixed); phones correct
// for it the same way.
#define AIM_Y (-12.0)

static double clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }
static double cell_to_x(double cx, int C) { return clampd((cx + 0.5) / C * SCREEN_W, 0, SCREEN_W - 1); }
static double cell_to_y(double cy, int R) { return clampd((R - 0.5 - cy) / R * SCREEN_H + AIM_Y, 0, SCREEN_H - 1); }
static int x_to_cell(double x, int C) { return (int)lround(x / SCREEN_W * C - 0.5); }
static int y_to_cell(double y, int R) { return (int)lround(R - 0.5 - (y - AIM_Y) / SCREEN_H * R); }

struct euro { double x, dx; int init; };

static double euro_alpha(double cutoff, double dt)
{
	double tau = 1.0 / (2 * M_PI * cutoff);
	return 1.0 / (1.0 + tau / dt);
}

static double euro_filter(struct euro *e, double v, double dt)
{
	if (!e->init || dt <= 0) {
		e->x = v;
		e->dx = 0;
		e->init = 1;
		return v;
	}
	double dv = (v - e->x) / dt;
	double ad = euro_alpha(EURO_DCUT, dt);
	e->dx += ad * (dv - e->dx);
	double a = euro_alpha(EURO_MINCUT + EURO_BETA * fabs(e->dx), dt);
	e->x += a * (v - e->x);
	return e->x;
}

struct finger {
	int active, id, missed;
	double x, y;        // raw tracked position (px)
	double vx, vy;      // px per second
	double ox, oy;      // last reported (filtered) position
	int sent_x, sent_y, sent_major; // last values sent through uinput
	struct euro ex, ey;
	int major;
	int64_t t;          // time of last update (ns)
	int pend, px, py;   // second half of an interpolated move, still to send
};

struct cand { double x, y; int peak, major, used, palm; };

static struct finger fing[MAXF];
static int next_id = 1;

// ---------------------------------------------------------------- output
static int ufd = -1;
static int replay;
static int64_t replay_t0;

#ifdef YUPEI_HMOS
#include "../hmos/src/gesture-demand.h"
#endif
static int64_t last_boost;
static void gpu_touch(void)
{
#ifdef YUPEI_HMOS
    if (!replay) demand_hint();
    return;
#else
	static int fd = -1;
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	const char name[] = "yupei-gpu-power";
	if (replay)
		return;
	if (fd < 0)
		fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return;
	memcpy(addr.sun_path + 1, name, sizeof name - 1);
	sendto(fd, "t", 1, MSG_DONTWAIT, (struct sockaddr *)&addr,
	       offsetof(struct sockaddr_un, sun_path) + sizeof name);
#endif
}

// While fingers are down: re-arm the boost every 100 ms. It only lasts
// 0.3 s after a ping, and pinging only on touch-down let it lapse in the
// middle of a long scroll or drag (dropped frames on idle clocks).
static void gpu_touch_alive(int64_t t)
{
	if (t - last_boost >= BOOST_EVERY_NS) {
		last_boost = t;
		gpu_touch();
	}
}

#ifdef YUPEI_HMOS
// One write per evdev report. Never merge a lift and reuse across SYN_REPORT.
static struct input_event report_events[MAXF * 8 + 8];
static size_t report_count;
static void flush_report(void)
{
    size_t i = 0;
    while (i < report_count) {
        ssize_t n = write(ufd, report_events+i, (report_count-i)*sizeof(report_events[0]));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || (size_t)n % sizeof(report_events[0])) {
            if (n >= 0) errno = EIO;
            perror("uinput report");
            exit(1);
        }
        i += (size_t)n / sizeof(report_events[0]);
    }
    report_count = 0;
}
static void emit(int type, int code, int val)
{
    if (ufd < 0) return;
    if (report_count == sizeof(report_events)/sizeof(report_events[0]))
        flush_report();
    report_events[report_count++] = (struct input_event){
        .type = type, .code = code, .value = val
    };
    if (type == EV_SYN && code == SYN_REPORT) flush_report();
}
#else
static void emit(int type, int code, int val)
{
	struct input_event e = { .type = type, .code = code, .value = val };
	if (ufd >= 0 && write(ufd, &e, sizeof e) != sizeof e) {
		perror("uinput write");
		exit(1);  // systemd restarts us and recreates the input device
	}
}

#endif

static void uinput_setup(void)
{
	ufd = open("/dev/uinput", O_WRONLY | O_CLOEXEC);
	if (ufd < 0) { perror("/dev/uinput"); exit(1); }
	ioctl(ufd, UI_SET_EVBIT, EV_KEY);
	ioctl(ufd, UI_SET_KEYBIT, BTN_TOUCH);
	ioctl(ufd, UI_SET_KEYBIT, BTN_TOOL_FINGER);
	ioctl(ufd, UI_SET_EVBIT, EV_ABS);
	ioctl(ufd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);
	struct uinput_abs_setup a[] = {
		// 13 px/mm: the panel is 238.7 x 163.2 mm (246 x 164 mm reported)
		{ ABS_X, { .maximum = SCREEN_W - 1, .resolution = 13 } },
		{ ABS_Y, { .maximum = SCREEN_H - 1, .resolution = 13 } },
		{ ABS_MT_SLOT, { .maximum = MAXF - 1 } },
		{ ABS_MT_TRACKING_ID, { .maximum = 65535 } },
		{ ABS_MT_POSITION_X, { .maximum = SCREEN_W - 1, .resolution = 13 } },
		{ ABS_MT_POSITION_Y, { .maximum = SCREEN_H - 1, .resolution = 13 } },
		{ ABS_MT_TOUCH_MAJOR, { .maximum = SCREEN_W - 1, .resolution = 13 } },
	};
	for (unsigned i = 0; i < sizeof a / sizeof a[0]; i++) {
		ioctl(ufd, UI_SET_ABSBIT, a[i].code);
		ioctl(ufd, UI_ABS_SETUP, &a[i]);
	}
	struct uinput_setup us = { .id = { .bustype = BUS_VIRTUAL, .vendor = 0x2717, .product = 0x8820 } };
	strcpy(us.name, "yupei-thp-touch");
	if (ioctl(ufd, UI_DEV_SETUP, &us) < 0 || ioctl(ufd, UI_DEV_CREATE) < 0) {
		perror("uinput create");
		exit(1);
	}
}

static void report(int64_t t, const char *what, int f)
{
	if (replay)
		printf("%9.3f %-4s id %-4d x %4.0f y %4.0f%s\n", (t - replay_t0) / 1e9, what,
		       fing[f].id, fing[f].ox, fing[f].oy, "");
}

// ---------------------------------------------------------------- decoder
static volatile sig_atomic_t got_rebase;
static void on_usr1(int s) { (void)s; got_rebase = 1; }

static float base[MAXCELLS];
static int sig[MAXCELLS];
static int have_base, rebase_pending;

static inline int S(int c, int r, int C, int R)
{
	if (c < 0 || c >= C || r < 0 || r >= R)
		return 0;
	return sig[r * C + c];
}

// Sub-cell offset of a peak (in cells, -0.5..0.5) from its two neighbours
// along one axis. Gaussian interpolation (log-parabola) suits the blob shape;
// at the screen edge the outer neighbour is missing: the finger centre then
// lies between the edge cell and its inner neighbour, estimated from their
// ratio.
static double subcell(double l, double c, double r, int at_low_edge, int at_high_edge)
{
	if (c <= 1)
		return 0;
	if (at_low_edge)
		return 0.5 * fmax(0, r) / c;
	if (at_high_edge)
		return -0.5 * fmax(0, l) / c;
	l = fmax(l, 1); r = fmax(r, 1);
	double ll = log(l), lc = log(c), lr = log(r);
	double den = ll - 2 * lc + lr;
	if (den >= -1e-6)
		return 0;
	double d = 0.5 * (ll - lr) / den;
	return d < -0.5 ? -0.5 : d > 0.5 ? 0.5 : d;
}

static int find_candidates(int C, int R, struct cand *cand)
{
	int nc = 0;
	struct { int c, r, s; } pk[64];
	int np = 0;
	for (int r = 0; r < R; r++)
		for (int c = 0; c < C; c++) {
			int s = sig[r * C + c];
			if (s < T_UP)
				continue;
			int is_max = 1;
			for (int dr = -1; dr <= 1 && is_max; dr++)
				for (int dc = -1; dc <= 1; dc++) {
					if (!dr && !dc)
						continue;
					int t = S(c + dc, r + dr, C, R);
					// strict on one side to break plateaus
					if (t > s || (t == s && (dr < 0 || (dr == 0 && dc < 0)))) {
						is_max = 0;
						break;
					}
				}
			if (is_max && np < 64)
				pk[np++] = (typeof(pk[0])){ c, r, s };
		}
	// strongest first; a weaker maximum belongs to the same blob when the
	// signal between them never dips well below it (one finger, two bumps)
	for (int i = 0; i < np; i++)
		for (int j = i + 1; j < np; j++)
			if (pk[j].s > pk[i].s) { typeof(pk[0]) t = pk[i]; pk[i] = pk[j]; pk[j] = t; }
	for (int i = 0; i < np && nc < MAXC; i++) {
		int merged = 0;
		for (int k = 0; k < nc && !merged; k++) {
			int kc = x_to_cell(cand[k].x, C);
			int kr = y_to_cell(cand[k].y, R);
			int dc = pk[i].c - kc, dr = pk[i].r - kr;
			if (dc * dc + dr * dr > 9)
				continue;
			int valley = 1 << 30;
			for (int st = 1; st < 8; st++) {
				int c = kc + (int)lround(dc * st / 8.0), r = kr + (int)lround(dr * st / 8.0);
				int v = S(c, r, C, R);
				if (v < valley) valley = v;
			}
			if (valley > pk[i].s * 0.6)
				merged = 1;
		}
		if (merged)
			continue;
		int c = pk[i].c, r = pk[i].r, s = pk[i].s;
		double ox = subcell(S(c - 1, r, C, R), s, S(c + 1, r, C, R), c == 0, c == C - 1);
		double oy = subcell(S(c, r - 1, C, R), s, S(c, r + 1, C, R), r == 0, r == R - 1);
		double cx = c + ox, cy = r + oy;
		// contact size: cells above half the peak in a 5x5 window
		int area = 0;
		for (int dr = -2; dr <= 2; dr++)
			for (int dc = -2; dc <= 2; dc++)
				if (S(c + dc, r + dr, C, R) * 2 >= s)
					area++;
		cand[nc].x = cell_to_x(cx, C);
		cand[nc].y = cell_to_y(cy, R);
		cand[nc].peak = s;
		// contact diameter in screen pixels (same units as the position axes)
		cand[nc].major = (int)lround(2 * sqrt(area / M_PI) * SCREEN_W / C);
		cand[nc].palm = area >= PALM_AREA;
		cand[nc].used = 0;
		nc++;
	}
	return nc;
}

// Send a finger's position (selects its slot first).
// Changes under 2 px are THP noise and not sent. Returns 1 if anything
// was emitted.
#ifdef YUPEI_HMOS
// Deliver the measured, filtered point immediately.
static int interp = 0;
#else
static int interp = 1;
#endif
static int send_pos(int f, int x, int y)
{
	int dx = abs(x - fing[f].sent_x) >= 2, dy = abs(y - fing[f].sent_y) >= 2;
	if (!dx && !dy)
		return 0;
	emit(EV_ABS, ABS_MT_SLOT, f);
	if (dx) {
		emit(EV_ABS, ABS_MT_POSITION_X, x);
		fing[f].sent_x = x;
	}
	if (dy) {
		emit(EV_ABS, ABS_MT_POSITION_Y, y);
		fing[f].sent_y = y;
	}
	return 1;
}

static void sync_report(void)
{
	int any = 0, first = -1;
	for (int f = 0; f < MAXF; f++)
		if (fing[f].active) { any++; if (first < 0) first = f; }
	emit(EV_KEY, BTN_TOUCH, any > 0);
	emit(EV_KEY, BTN_TOOL_FINGER, any > 0);
	if (first >= 0) {   // single-touch axes follow the first finger
		emit(EV_ABS, ABS_X, fing[first].sent_x);
		emit(EV_ABS, ABS_Y, fing[first].sent_y);
	}
	emit(EV_SYN, SYN_REPORT, 0);
}

// The second half of interpolated moves (timer, or the next frame came first).
static void flush_pending(void)
{
	int changed = 0;
	for (int f = 0; f < MAXF; f++) {
		if (!fing[f].active || !fing[f].pend)
			continue;
		fing[f].pend = 0;
		changed |= send_pos(f, fing[f].px, fing[f].py);
	}
	if (changed)
		sync_report();
}

static int any_pending(void)
{
	for (int f = 0; f < MAXF; f++)
		if (fing[f].active && fing[f].pend)
			return 1;
	return 0;
}

// Set by lift(); a new touch in the same sensor frame must not follow it in
// the same evdev frame: reusing the slot without a SYN_REPORT in between
// reads as a second touch-down on a busy slot, which libinput rejects
// ("kernel bug: driver sent multiple touch down for the same slot") and
// drops. Fast typing (one finger up as the next lands) lost keys that way.
static int lifted_in_frame;

static void lift(int f, int64_t t)
{
	lifted_in_frame = 1;
	fing[f].active = 0;
	fing[f].pend = 0;
	emit(EV_ABS, ABS_MT_SLOT, f);
	emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
	report(t, "up", f);
}

static void lift_all(int64_t t);

// The controller streams frames all the time, touched or not, and stops when
// the panel goes off. A finger on the glass at that moment would otherwise stay
// down for the desktop until the next wake.
#define FRAMES_LOST_MS 200
static int fingers_down(void)
{
	int n = 0;
	for (int f = 0; f < MAXF; f++)
		n += fing[f].active;
	return n;
}

// The controller subtracts its own baseline: an untouched screen reads 10000
// +-80 in every cell. A baseline that disagrees with such a frame is wrong
// (taken while the pen scan or the charger shifted the readings), and shows up
// as fingers that never lift. Seen 2026-12-22: all ten slots held, touch dead.
#define FLAT 110
#define FLAT_FRAMES 3
static int flat_but_wrong(const int16_t *m, int N)
{
	static int run;
	int wrong = 0;
	for (int i = 0; i < N; i++) {
		if (m[i] > 10000 + FLAT || m[i] < 10000 - FLAT) {
			run = 0;
			return 0;
		}
		wrong |= abs(m[i] - (int)base[i]) >= T_UP;
	}
	run = wrong ? run + 1 : 0;
	return run >= FLAT_FRAMES;
}

static void process_frame(const int16_t *m, int C, int R, int64_t t)
{
	int N = C * R;
	lifted_in_frame = 0;
	flush_pending();
	if (rebase_pending) {   // wait until nothing touches the screen
		int any = 0;
		for (int f = 0; f < MAXF; f++)
			any |= fing[f].active;
		if (!any) {
			have_base = 0;
			rebase_pending = 0;
		}
	}
	if (!have_base) {
		for (int i = 0; i < N; i++) base[i] = m[i];
		have_base = 1;
		return;
	}
	if (flat_but_wrong(m, N)) {
		fprintf(stderr, "yupei-touchd: baseline was wrong, fingers released\n");
		lift_all(t);
		for (int i = 0; i < N; i++) base[i] = m[i];
		return;
	}
	// Cells near a touching finger keep their baseline: its weak outer
	// signal must not be learnt as "no touch".
	static unsigned char guard[MAXCELLS];
	memset(guard, 0, N);
	for (int f = 0; f < MAXF; f++) {
		if (!fing[f].active)
			continue;
		int fc = x_to_cell(fing[f].x, C);
		int fr = y_to_cell(fing[f].y, R);
		for (int r = fr - DRIFT_GUARD; r <= fr + DRIFT_GUARD; r++)
			for (int c = fc - DRIFT_GUARD; c <= fc + DRIFT_GUARD; c++)
				if (r >= 0 && r < R && c >= 0 && c < C)
					guard[r * C + c] = 1;
	}
	for (int i = 0; i < N; i++) {
		int s = m[i] - (int)base[i];
		if (s < -T_STUCK) {             // baseline captured under a finger
			base[i] = m[i];
			s = 0;
		} else if (s < T_UP / 2 && !guard[i]) {
			base[i] += (m[i] - base[i]) * DRIFT;   // slow drift tracking
		}
		sig[i] = s;
	}

	struct cand cand[MAXC];
	int nc = find_candidates(C, R, cand);

	// Match fingers to contacts: all pairs within each finger's radius
	// around its predicted position, closest first.
	struct { int f, k; double d; } pair[MAXF * MAXC];
	int npair = 0;
	for (int f = 0; f < MAXF; f++) {
		if (!fing[f].active)
			continue;
		double dt = (t - fing[f].t) / 1e9;
		if (dt <= 0 || dt > 0.1) dt = 1 / 120.0;
		double px = fing[f].x + fing[f].vx * dt, py = fing[f].y + fing[f].vy * dt;
		double speed = hypot(fing[f].vx, fing[f].vy);
		double rad = fmin(MATCH_MAX_PX, MATCH_BASE_PX + MATCH_SPEED_K * speed / 120.0);
		for (int k = 0; k < nc; k++) {
			double d = hypot(cand[k].x - px, cand[k].y - py);
			if (d < rad)
				pair[npair++] = (typeof(pair[0])){ f, k, d };
		}
	}
	for (int i = 0; i < npair; i++)
		for (int j = i + 1; j < npair; j++)
			if (pair[j].d < pair[i].d) { typeof(pair[0]) tmp = pair[i]; pair[i] = pair[j]; pair[j] = tmp; }
	int matched[MAXF] = { 0 };
	int changed = 0;
	for (int i = 0; i < npair; i++) {
		int f = pair[i].f, k = pair[i].k;
		if (matched[f] || cand[k].used)
			continue;
		matched[f] = 1;
		cand[k].used = 1;
		double dt = (t - fing[f].t) / 1e9;
		if (dt <= 0 || dt > 0.1) dt = 1 / 120.0;
		double nvx = (cand[k].x - fing[f].x) / dt, nvy = (cand[k].y - fing[f].y) / dt;
		fing[f].vx += 0.5 * (nvx - fing[f].vx);
		fing[f].vy += 0.5 * (nvy - fing[f].vy);
		fing[f].x = cand[k].x;
		fing[f].y = cand[k].y;
		fing[f].t = t;
		fing[f].missed = 0;
		fing[f].major = cand[k].major;
		fing[f].ox = euro_filter(&fing[f].ex, fing[f].x, dt);
		fing[f].oy = euro_filter(&fing[f].ey, fing[f].y, dt);
		int x = (int)lround(fing[f].ox), y = (int)lround(fing[f].oy);
		int major = fing[f].major;
		// THP noise changes the filtered position and contact area even when
		// a finger is held still. Re-reporting those every 8 ms wakes GNOME
		// and can continuously retrigger the kernel's input boost.
		if (abs(x - fing[f].sent_x) < 2 &&
		    abs(y - fing[f].sent_y) < 2 &&
		    abs(major - fing[f].sent_major) < 40)
			continue;
		gpu_touch_alive(t);
		// Moving: the midpoint now, the new position half a frame later.
		if (interp && hypot(fing[f].vx, fing[f].vy) > 150.0 &&
		    (abs(x - fing[f].sent_x) >= 4 || abs(y - fing[f].sent_y) >= 4)) {
			fing[f].pend = 1;
			fing[f].px = x;
			fing[f].py = y;
			x = (fing[f].sent_x + x) / 2;
			y = (fing[f].sent_y + y) / 2;
		}
		send_pos(f, x, y);
		if (abs(major - fing[f].sent_major) >= 40) {
			emit(EV_ABS, ABS_MT_SLOT, f);
			emit(EV_ABS, ABS_MT_TOUCH_MAJOR, major);
			fing[f].sent_major = major;
		}
		if (replay && getenv("YUPEI_TOUCH_TRACE"))
			report(t, "move", f);
		changed = 1;
	}
	// Unmatched fingers lift, except a fast-moving one gets one frame of grace.
	for (int f = 0; f < MAXF; f++) {
		if (!fing[f].active || matched[f])
			continue;
		if (hypot(fing[f].vx, fing[f].vy) > FAST_PX_S && fing[f].missed++ < 1)
			continue;
		lift(f, t);
		changed = 1;
	}
	// New touches: strong contacts that no finger claimed.
	for (int k = 0; k < nc; k++) {
		if (cand[k].used || cand[k].peak < T_DOWN || cand[k].palm)
			continue;   // palms (e.g. resting on the screen) never start a touch
		int f;
		for (f = 0; f < MAXF && fing[f].active; f++);
		if (f == MAXF)
			break;
		fing[f] = (struct finger){ .active = 1, .id = next_id++ & 0xffff,
					   .x = cand[k].x, .y = cand[k].y, .ox = cand[k].x,
					   .oy = cand[k].y, .major = cand[k].major, .t = t,
					   .sent_x = (int)lround(cand[k].x),
					   .sent_y = (int)lround(cand[k].y),
					   .sent_major = cand[k].major };
		euro_filter(&fing[f].ex, fing[f].x, 0);
		euro_filter(&fing[f].ey, fing[f].y, 0);
		if (lifted_in_frame) {
			sync_report();   // finish the lifts first (see lifted_in_frame)
			lifted_in_frame = 0;
		}
		emit(EV_ABS, ABS_MT_SLOT, f);
		emit(EV_ABS, ABS_MT_TRACKING_ID, fing[f].id);
		emit(EV_ABS, ABS_MT_POSITION_X, (int)lround(fing[f].x));
		emit(EV_ABS, ABS_MT_POSITION_Y, (int)lround(fing[f].y));
		emit(EV_ABS, ABS_MT_TOUCH_MAJOR, fing[f].major);
		report(t, "down", f);
		gpu_touch();
		last_boost = t;
		changed = 1;
	}
	if (!changed)
		return;
	sync_report();
}

// Lift every finger (cover closed).
static void lift_all(int64_t t)
{
	int changed = 0;
	for (int f = 0; f < MAXF; f++)
		if (fing[f].active) {
			lift(f, t);
			changed = 1;
		}
	if (changed)
		sync_report();
}

// ---------------------------------------------------------------- cover
static int open_hall(void)
{
	for (int i = 0; i < 64; i++) {
		char p[32], name[64] = "";
		snprintf(p, sizeof p, "/dev/input/event%d", i);
		int f = open(p, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
		if (f < 0)
			continue;
		if (ioctl(f, EVIOCGNAME(sizeof name), name) >= 0 && !strcmp(name, "xiaomi-hall"))
			return f;
		close(f);
	}
	return -1;
}

static int hall_closed(int f)
{
	unsigned long sw[SW_MAX / (8 * sizeof(long)) + 1] = {0};
	if (f < 0 || ioctl(f, EVIOCGSW(sizeof sw), sw) < 0)
		return 0;
	return sw[SW_LID / (8 * sizeof(long))] >> (SW_LID % (8 * sizeof(long))) & 1;
}

// ---------------------------------------------------------------- pen
// Xiaomi Focus Pen Pro. With the pen near the glass the controller sends type
// 0x1d frames at 240 Hz instead of finger frames (only while the panel runs at
// 120 Hz, see panel-rate, and after yupei-focus-pen has set the pen up).
// tp_raw + 64, int16: [8] = 1 hovering, 0 touching; from [18] four strips of
// 480 cells: tip 40 rows x 12 (columns summed by 5), tip 8 (rows summed by 5) x
// 60 columns, then the same two for the ring above the tip. Peaks ~1000, noise
// ~30. The ring's offset from the tip is the tilt. Pressure comes over
// Bluetooth: HID report 5, first little-endian word, 133 Hz; writing reaches
// ~2000, a hard press ~4500.
#define PEN_TYPE 0x1d
#define PEN_STRIPS 18
#define PEN_ENTER 70            // tip or ring peak: the pen is there
#define PEN_LEAVE 40
#define PEN_LOST_NS 60000000    // no pen signal for this long: gone
#define PEN_PALM_NS 250000000   // no fingers for this long after the pen
#define PEN_PRESSURE_MAX 6000
#define PEN_MINCUT 6.0          // one-euro: less lag than fingers, 240 Hz input
#define PEN_BETA 0.02

#include "pen-nova.h"

static struct {
	int fd, hid;
	int near, down, pressure, force;
	int64_t seen, pressed, scanned, last;
	struct euro x, y;
	struct nova nova;
} pen = { .fd = -1, .hid = -1 };

static void pen_emit(int type, int code, int val)
{
	struct input_event ev = { .type = type, .code = code, .value = val };
	if (pen.fd >= 0 && write(pen.fd, &ev, sizeof ev) != sizeof ev)
		perror("yupei-touchd: pen event");
}

static void pen_setup(void)
{
	pen.fd = open("/dev/uinput", O_WRONLY | O_CLOEXEC);
	if (pen.fd < 0)
		return;
	ioctl(pen.fd, UI_SET_EVBIT, EV_KEY);
	ioctl(pen.fd, UI_SET_KEYBIT, BTN_TOOL_PEN);
	ioctl(pen.fd, UI_SET_KEYBIT, BTN_TOUCH);
	ioctl(pen.fd, UI_SET_KEYBIT, BTN_STYLUS);   // libinput insists on one
	ioctl(pen.fd, UI_SET_EVBIT, EV_ABS);
	ioctl(pen.fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);
	struct uinput_abs_setup a[] = {
		{ ABS_X, { .maximum = SCREEN_W - 1, .resolution = 13 } },
		{ ABS_Y, { .maximum = SCREEN_H - 1, .resolution = 13 } },
		{ ABS_PRESSURE, { .maximum = PEN_PRESSURE_MAX } },
		{ ABS_TILT_X, { .minimum = -70, .maximum = 70, .resolution = 57 } },
		{ ABS_TILT_Y, { .minimum = -70, .maximum = 70, .resolution = 57 } },
	};
	for (unsigned i = 0; i < sizeof a / sizeof a[0]; i++) {
		ioctl(pen.fd, UI_SET_ABSBIT, a[i].code);
		ioctl(pen.fd, UI_ABS_SETUP, &a[i]);
	}
	struct uinput_setup us = { .id = { .bustype = BUS_VIRTUAL, .vendor = 0x2717, .product = 0x8821 } };
	strcpy(us.name, "yupei-focus-pen");
	if (ioctl(pen.fd, UI_DEV_SETUP, &us) < 0 || ioctl(pen.fd, UI_DEV_CREATE) < 0) {
		perror("yupei-touchd: pen device");
		close(pen.fd);
		pen.fd = -1;
	}
}

// yupei-focus-pen says here whether the pen is off its magnet and awake. With the
// scan locked (idle) the controller does not find the pen, so it stays unlocked then.
#define PEN_DIR "/run/yupei-pen"
static int pen_in_use(void)
{
	char c = '0';
	int f = open(PEN_DIR "/in-use", O_RDONLY | O_CLOEXEC);
	if (f >= 0) {
		if (read(f, &c, 1) != 1)
			c = '0';
		close(f);
	}
	return c == '1';
}

// The pen's hidraw node comes and goes with its Bluetooth link.
static void pen_find_hid(int64_t now)
{
	if (pen.hid >= 0 || now - pen.scanned < 1000000000)
		return;
	pen.scanned = now;
	for (int i = 0; i < 32 && pen.hid < 0; i++) {
		char p[64], text[512];
		snprintf(p, sizeof p, "/sys/class/hidraw/hidraw%d/device/uevent", i);
		int f = open(p, O_RDONLY | O_CLOEXEC);
		if (f < 0)
			continue;
		ssize_t n = read(f, text, sizeof text - 1);
		close(f);
		text[n > 0 ? n : 0] = 0;
		if (!strstr(text, "HID_NAME=Xiaomi Focus Pen"))
			continue;
		snprintf(p, sizeof p, "/dev/hidraw%d", i);
		pen.hid = open(p, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	}
}

static void pen_read_hid(int64_t now)
{
	uint8_t b[64];
	ssize_t n;
	while (pen.hid >= 0 && (n = read(pen.hid, b, sizeof b)) != -1) {
		if (n == 0)
			break;
		if (n >= 9 && b[0] == 5) {
			pen.pressure = b[1] | b[2] << 8;
			if (pen.pressure > PEN_PRESSURE_MAX)
				pen.pressure = PEN_PRESSURE_MAX;
			pen.pressed = now;
		}
	}
	if (pen.hid >= 0 && (n == 0 || errno != EAGAIN)) {
		close(pen.hid);
		pen.hid = -1;
	}
}

static double pen_smooth(struct euro *e, double v, double dt)
{
	if (!e->init || dt <= 0 || dt > 0.1) {
		*e = (struct euro){ .x = v, .init = 1 };
		return v;
	}
	e->dx += euro_alpha(EURO_DCUT, dt) * ((v - e->x) / dt - e->dx);
	e->x += euro_alpha(PEN_MINCUT + PEN_BETA * fabs(e->dx), dt) * (v - e->x);
	return e->x;
}

// Outside drawing apps the tip acts as a finger (tap, scroll); hovering stays a
// pen. The focus-pen extension writes "draw" while a drawing app is focused.
static int pen_draw_mode, pen_touching;
static void pen_mode_load(void)
{
	pen_draw_mode = 0;
	for (int uid = 1000; uid < 1010; uid++) {
		char p[64], m[8] = "";
		snprintf(p, sizeof p, "/run/user/%d/yupei-pen-mode", uid);
		int f = open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
		if (f < 0)
			continue;
		if (read(f, m, sizeof m - 1) > 0 && !strncmp(m, "draw", 4))
			pen_draw_mode = 1;
		close(f);
	}
}

// Slot 0: fingers are lifted and ignored while the pen is near.
static void pen_finger(int down, int x, int y)
{
	if (!down && !pen_touching)
		return;
	emit(EV_ABS, ABS_MT_SLOT, 0);
	if (down) {
		if (!pen_touching)
			emit(EV_ABS, ABS_MT_TRACKING_ID, next_id++ & 0xffff);
		emit(EV_ABS, ABS_MT_POSITION_X, x);
		emit(EV_ABS, ABS_MT_POSITION_Y, y);
		emit(EV_ABS, ABS_X, x);
		emit(EV_ABS, ABS_Y, y);
	} else {
		emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
	}
	emit(EV_KEY, BTN_TOUCH, down);
	emit(EV_KEY, BTN_TOOL_FINGER, down);
	emit(EV_SYN, SYN_REPORT, 0);
	pen_touching = down;
}

static void pen_leave(void)
{
	if (!pen.near)
		return;
	pen_finger(0, 0, 0);
	pen_emit(EV_KEY, BTN_TOUCH, 0);
	pen_emit(EV_ABS, ABS_PRESSURE, 0);
	pen_emit(EV_KEY, BTN_TOOL_PEN, 0);
	pen_emit(EV_SYN, SYN_REPORT, 0);
	pen.near = pen.down = pen.force = 0;
	pen.last = 0;
	pen.x.init = pen.y.init = 0;
	pen.nova = (struct nova){ 0 };
}

// Centre of the strongest peak of a strip along its fine axis (n cells,
// `step` apart); reach cells each side. *coarse: the group along the other axis.
static double pen_centre(const int16_t *a, int n, int step, int reach, int *peak, int *coarse)
{
	int k = 0;
	for (int i = 1; i < 480; i++)
		if (a[i] > a[k])
			k = i;
	*peak = a[k];
	int p = step == 1 ? k % n : k / step;
	*coarse = step == 1 ? k / n : k % step;
	const int16_t *line = a + (step == 1 ? k - p : k % step);
	double s = 0, m = 0;
	for (int q = p - reach; q <= p + reach; q++) {
		if (q < 0 || q >= n || line[q * step] <= 30)
			continue;
		s += line[q * step] - 30;
		m += (double)(line[q * step] - 30) * q;
	}
	return s > 0 ? m / s : p;
}

// t: when the frame was read. scan: the controller's time stamp, evenly spaced
// even when two frames are read at once.
static void pen_frame(const int16_t *w, int64_t t, int64_t scan)
{
	const int16_t *a = w + PEN_STRIPS;
	int py, px, cx, cy;
	double ty = pen_centre(a, 40, 12, 2, &py, &cx), tx = pen_centre(a + 480, 60, 1, 2, &px, &cy);
	// Each strip also gives the other axis, coarsely (groups of five): noise or
	// a hand on the glass does not agree with itself.
	if (abs((int)lround(tx) / 5 - cx) > 1 || abs((int)lround(ty) / 5 - cy) > 1)
		px = 0;
	int tip = py < px ? py : px, need = pen.near ? PEN_LEAVE : PEN_ENTER;
	if (tip < need) {
		if (pen.near && t - pen.seen > PEN_LOST_NS)
			pen_leave();
		return;
	}
	pen.seen = t;
	static long long mode_read;
	if (t - mode_read > 100000000LL) {
		mode_read = t;
		if (!pen.down)      // never switch in the middle of a stroke
			pen_mode_load();
	}
	double dt = pen.last ? (scan - pen.last) / 1e9 : 0;
	pen.last = scan;
	// The pen itself knows best whether it is pressed; the controller's flag
	// follows the end of a stroke ~10 ms late and drops out inside one. It
	// decides only while no report comes in.
	int fresh = t - pen.pressed < 100000000;
	pen.down = fresh ? pen.pressure > 0 : w[8] == 0;
	if (!pen.down)
		pen.force = 0;
	else if (fresh)
		pen.force = pen.pressure;
	else if (!pen.force)
		pen.force = 300;             // the first report is still on its way
	int force = pen.force;
	nova_frame(&pen.nova, a, !pen.down);
	double x = pen_smooth(&pen.x, clampd(pen.nova.x / 60000.0 * SCREEN_W, 0, SCREEN_W - 1), dt);
	double y = pen_smooth(&pen.y, clampd(SCREEN_H - pen.nova.y / 40000.0 * SCREEN_H, 0, SCREEN_H - 1), dt);
	int tilt_x = pen.nova.tilt_x, tilt_y = -pen.nova.tilt_y;   // the sensor's rows run upwards
	if (replay)
		printf("%9.3f pen  %-5s x %4.0f y %4.0f pressure %5d tilt %3.0f %3.0f\n",
		       (t - replay_t0) / 1e9, pen.down ? "down" : "hover", x, y, force, (double)tilt_x, (double)tilt_y);
	pen.near = 1;
	pen_emit(EV_KEY, BTN_TOOL_PEN, 1);
	pen_emit(EV_ABS, ABS_X, (int)lround(x));
	pen_emit(EV_ABS, ABS_Y, (int)lround(y));
	pen_emit(EV_ABS, ABS_TILT_X, tilt_x);
	pen_emit(EV_ABS, ABS_TILT_Y, tilt_y);
	int finger = !pen_draw_mode;
	pen_emit(EV_ABS, ABS_PRESSURE, finger ? 0 : force);
	pen_emit(EV_KEY, BTN_TOUCH, finger ? 0 : pen.down);
	pen_emit(EV_SYN, SYN_REPORT, 0);
	if (finger && pen.down) {
		pen_finger(1, (int)lround(x), (int)lround(y));
		gpu_touch();
	} else {
		pen_finger(0, 0, 0);
	}
}

// Pen recording: 'F' or 'H', int64 time, uint16 length, bytes
// (a whole frame, or one HID report).
static int run_pen_replay(const char *path)
{
	FILE *fp = fopen(path, "rb");
	if (!fp) { perror(path); return 1; }
	replay = 1;
	uint8_t kind, b[8192];
	int64_t t;
	uint16_t n;
	while (fread(&kind, 1, 1, fp) == 1 && fread(&t, 8, 1, fp) == 1 && fread(&n, 2, 1, fp) == 1 &&
	       n <= sizeof b && fread(b, 1, n, fp) == n) {
		if (!replay_t0)
			replay_t0 = t;
		if (kind == 'F') {
			pen_frame((const int16_t *)(b + sizeof(struct tp_frame_hdr) + 64), t,
			          ((const struct tp_frame_hdr *)b)->time_ns);
		} else if (n >= 9 && b[0] == 5) {
			pen.pressure = b[1] | b[2] << 8;
			if (pen.pressure > PEN_PRESSURE_MAX)
				pen.pressure = PEN_PRESSURE_MAX;
			pen.pressed = t;
		}
	}
	return 0;
}

// ---------------------------------------------------------------- replay
// Recording format, per frame: int64 time_ns, uint8 cols, uint8 rows,
// cols*rows int16 values.
static int run_replay(const char *path)
{
	FILE *fp = fopen(path, "rb");
	if (!fp) { perror(path); return 1; }
	replay = 1;
	int64_t t;
	uint8_t cr[2];
	static int16_t m[MAXCELLS];
	long frames = 0;
	while (fread(&t, sizeof t, 1, fp) == 1 && fread(cr, 2, 1, fp) == 1) {
		int N = cr[0] * cr[1];
		if (cr[0] < 3 || cr[1] < 3 || N > MAXCELLS ||
		    fread(m, 2, N, fp) != (size_t)N)
			break;
		if (!frames)
			replay_t0 = t;
		frames++;
		process_frame(m, cr[0], cr[1], t);
	}
	fprintf(stderr, "replayed %ld frames\n", frames);
	return 0;
}

// Touch IC idle mode, as HyperOS's THP HAL drives it: once no finger has
// been on the glass for a while, refresh the idle baseline (1071,
// THP_IDLE_BASALINE_UPDATE) and 250 ms later lock the scan (1000,
// THP_LOCK_SCAN_MODE). The IC then stops streaming 120 frames/s until a
// finger lands, which wakes it by itself. The first frame then has to be
// answered with "active" (1000 = 0, thp_set_active_mode in
// libtouchreport_alg.so): without it the IC goes back to its slow scan as soon
// as it can, and quick taps were lost. We re-arm after the next lift.
// Measured on yupei: idle touch IRQs 120/s -> <1/s. YUPEI_TOUCH_IDLE_MS=0 off.
// Frames with no finger after the lock (the IC woke on noise) re-arm it.
struct common_data {
	int8_t touch_id, cmd;
	uint16_t mode, data_len, pad;
	int32_t data_buf[256];
};
_Static_assert(sizeof(struct common_data) == 1032, "common_data layout");
static int idle_ms = 500;   // idle_normal in HyperOS's touch config
static void ic_set(int fd, int mode, int val)
{
	struct common_data d;
	memset(&d, 0, sizeof d);
	d.mode = mode;   // touch_id 0, cmd 0 = SET_CUR_VALUE
	d.data_len = 1;
	d.data_buf[0] = val;
	if (ioctl(fd, _IOWR('T', 0, struct common_data), &d) < 0)
		perror("yupei-touchd: set touch mode");
}

static int some_signal(int n)
{
	for (int i = 0; i < n; i++)
		if (sig[i] > T_UP / 2)
			return 1;
	return 0;
}

int main(int argc, char **argv)
{
	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa = { .sa_handler = on_usr1 };   // no SA_RESTART: poll wakes
	sigaction(SIGUSR1, &sa, NULL);
	const char *e;
	if ((e = getenv("YUPEI_TOUCH_DOWN"))) T_DOWN = atoi(e);
	if ((e = getenv("YUPEI_TOUCH_UP"))) T_UP = atoi(e);
	if ((e = getenv("YUPEI_TOUCH_INTERP"))) interp = atoi(e) != 0;
	if ((e = getenv("YUPEI_TOUCH_IDLE_MS"))) idle_ms = atoi(e);
	if (argc == 3 && !strcmp(argv[1], "--replay"))
		return run_replay(argv[2]);
	if (argc == 3 && !strcmp(argv[1], "--replay-pen"))
		return run_pen_replay(argv[2]);

#ifdef YUPEI_HMOS
    start_hints();
#endif
	int fd = open("/dev/xiaomi-touch", O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror("/dev/xiaomi-touch"); return 1; }
	if (ioctl(fd, _IO('T', SELECT_TOUCH_ID), 0) < 0) { perror("SELECT_TOUCH_ID"); return 1; }
	hardware_param_t hp = {0};
	if (ioctl(fd, _IOR('T', HARDWARE_PARAM_CMD, hardware_param_t), &hp) < 0) { perror("HARDWARE_PARAM"); return 1; }
	size_t fsz = (size_t)hp.frame_data_page_size * 4096, total = fsz * hp.frame_data_buf_size;
	if (fsz < sizeof(struct tp_frame_hdr) + 64 + 2 * 3 * 3 ||
	    !hp.frame_data_buf_size || total / hp.frame_data_buf_size != fsz) {
		fprintf(stderr, "yupei-touchd: invalid frame ring geometry\n");
		return 1;
	}
	if (ioctl(fd, _IO('T', SELECT_MMAP_CMD), 1) < 0) {
		perror("SELECT_MMAP");
		return 1;
	}
	uint8_t *ring = mmap(0, total, PROT_READ, MAP_SHARED, fd, 0);
	if (ring == MAP_FAILED) { perror("mmap frames"); return 1; }
	uinput_setup();
	pen_setup();
	FILE *rec = NULL;
	if ((e = getenv("YUPEI_TOUCH_RECORD")) && *e)
		rec = fopen(e, "ab");
	fprintf(stderr, "yupei-touchd: %ux%u cells, frames %zu x %u, down %d up %d%s\n",
		hp.tx_num, hp.rx_num, fsz, hp.frame_data_buf_size, T_DOWN, T_UP,
		rec ? ", recording" : "");

	int tfd = interp ? timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK) : -1;
	int ifd = idle_ms > 0 ? timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK) : -1;
	int idle_step = 0;   // 0 awake, 1 baseline sent, 2 scan locked (idle)
	int idle_armed = 0;
	int64_t idle_at = 0, woke_at = 0;
	int hall = open_hall(), closed = hall_closed(hall);
	if (hall < 0)
		fprintf(stderr, "yupei-touchd: xiaomi-hall not found, cover ignored\n");
	int64_t last_rx = 0;   // when the last frame was read
	mkdir(PEN_DIR, 0777);
	int pfd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	if (pfd >= 0)
		inotify_add_watch(pfd, PEN_DIR, IN_CLOSE_WRITE | IN_MOVED_TO);
	int pen_use = pen_in_use();
	int64_t last_frame_ns = 0, half_ns = 4166667;   // half a 120 Hz frame
	int charger = -1, nframe = 0;
	for (;;) {
		struct pollfd p[6] = {
			{ .fd = fd, .events = POLLPRI },
			{ .fd = tfd, .events = POLLIN },
			{ .fd = hall, .events = POLLIN },
			{ .fd = ifd, .events = POLLIN },
			{ .fd = pen.hid, .events = POLLIN },
			{ .fd = pfd, .events = POLLIN },
		};
		int pr = poll(p, 6, pen.near ? 50 : fingers_down() ? FRAMES_LOST_MS : hall < 0 ? 2000 : -1);
		struct timespec now_ts;
		clock_gettime(CLOCK_MONOTONIC, &now_ts);
		int64_t now = (int64_t)now_ts.tv_sec * 1000000000 + now_ts.tv_nsec;
		if (pr > 0 && p[4].revents)
			pen_read_hid(now);
		if (pen.near && now - pen.seen > PEN_LOST_NS)
			pen_leave();
		if (pr > 0 && (p[5].revents & POLLIN)) {
			char b[4096];
			while (read(pfd, b, sizeof b) > 0)
				;
			pen_use = pen_in_use();
			if (pen_use && idle_step) {
				if (idle_step == 2)
					ic_set(fd, 1000, 0);
				idle_step = 0;
				woke_at = 0;
			}
		}
		if (pr > 0 && (p[3].revents & POLLIN)) {
			uint64_t n;
			if (read(ifd, &n, sizeof n) == sizeof n) {
				int busy = pen.near || pen_use;
				for (int f = 0; f < MAXF; f++)
					busy |= fing[f].active;
				idle_armed = 0;
				if (woke_at) {           // a tap that was lost would show here
					fprintf(stderr, "yupei-touchd: woke for a signal, but no touch came\n");
					woke_at = 0;
				}
				if (!busy && idle_step == 0) {
					ic_set(fd, 1071, 1);
					idle_step = 1;
					struct itimerspec it = { .it_value = { 0, 250000000 } };
					timerfd_settime(ifd, 0, &it, NULL);
					idle_armed = 1;
				} else if (!busy && idle_step == 1) {
					ic_set(fd, 1000, 1);
					idle_at = now;
					idle_step = 2;
				}
			}
		}
		if (got_rebase) {
			got_rebase = 0;
			rebase_pending = 1;
		}
		if ((pr < 0 && errno != EINTR) || (pr > 0 && (p[0].revents & (POLLERR | POLLHUP | POLLNVAL))))
			break;
		if (pr > 0 && (p[1].revents & POLLIN)) {
			uint64_t n;
			if (read(tfd, &n, sizeof n) == sizeof n)
				flush_pending();
		}
		if (hall < 0) {
			hall = open_hall();   // the hall driver may load after us
			if (hall >= 0)
				closed = hall_closed(hall);
		} else if (pr > 0 && (p[2].revents & (POLLERR | POLLHUP | POLLNVAL))) {
			close(hall);
			hall = -1;
			closed = 0;
		} else if (pr > 0 && (p[2].revents & POLLIN)) {
			struct input_event ev;
			while (read(hall, &ev, sizeof ev) == sizeof ev)
				;
			int c = hall_closed(hall);
			if (c != closed) {
				struct timespec ts;
				clock_gettime(CLOCK_MONOTONIC, &ts);
				if (c)
					lift_all((int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec);
				else
					rebase_pending = 1;   // the cover pressed on the glass
				fprintf(stderr, "yupei-touchd: cover %s\n", c ? "closed, touch off" : "opened");
				closed = c;
			}
		}
		int idx;
		// every queued frame, in order: a quick tap lasts only a few
		// Timer and hall wakeups do not imply a queued touch frame.
		if (pr <= 0 || !(p[0].revents & POLLPRI)) {
			if (fingers_down() && now - last_rx >= FRAMES_LOST_MS * 1000000LL) {
				fprintf(stderr, "yupei-touchd: frames stopped (panel off), %d finger(s) released\n",
					fingers_down());
				lift_all(now);
			}
			continue;
		}
		last_rx = now;
		while ((idx = ioctl(fd, _IO('T', GET_FRAME_DATA_INDEX), 0)) >= 0) {
			if ((unsigned)idx >= hp.frame_data_buf_size) {
				fprintf(stderr, "yupei-touchd: invalid frame index %d\n", idx);
				return 1;
			}
			const struct tp_frame_hdr *h = (const void *)(ring + (size_t)idx * fsz);
			const uint8_t *raw = (const uint8_t *)(h + 1);
			if (raw[56] == PEN_TYPE) {
				if (closed)
					continue;
				if (idle_step == 2) {
					ic_set(fd, 1000, 0);
					idle_step = 0;
				}
				pen_find_hid(now);
				if (!pen.near)
					lift_all(now);   // finger frames stop now
				pen_frame((const int16_t *)(raw + 64), now, h->time_ns);
				continue;
			}
			if (raw[56] != 3)
				continue;
			if (pen.seen && now - pen.seen < PEN_PALM_NS)
				continue;   // the writing hand
			int C = raw[48], R = raw[49];
			if (C < 3 || R < 3 || C * R > MAXCELLS ||
			    sizeof(*h) + 64 + (size_t)C * R * sizeof(int16_t) > fsz)
				continue;
			const int16_t *m = (const int16_t *)(raw + 64);
			if (closed)
				continue;   // cover on the glass: not touches
			if (++nframe % 120 == 0) {   // ~1 s: charger plugged/unplugged?
				char c = 0;
				int f = open(CHARGER_ONLINE, O_RDONLY | O_CLOEXEC);
				if (f >= 0) {
					if (read(f, &c, 1) == 1 && charger >= 0 && (c == '1') != charger) {
						rebase_pending = 1;
						fprintf(stderr, "yupei-touchd: charger %s, re-baselining\n",
							c == '1' ? "connected" : "removed");
					}
					charger = c == '1';
					close(f);
				}
			}
			if (rec) {
				uint8_t cr[2] = { C, R };
				fwrite(&h->time_ns, sizeof h->time_ns, 1, rec);
				fwrite(cr, 2, 1, rec);
				fwrite(m, 2, C * R, rec);
			}
			if (last_frame_ns && h->time_ns > last_frame_ns) {
				int64_t d = (h->time_ns - last_frame_ns) / 2;
				if (d >= 2000000 && d <= 8000000)
					half_ns += (d - half_ns) / 8;   // follow the scan rate
			}
			last_frame_ns = h->time_ns;
			process_frame(m, C, R, h->time_ns);
			if (idle_step == 2 && now - idle_at > 50000000) {   // not a frame that was still on its way
				if (some_signal(C * R)) {        // a finger may be landing: stay awake for it
					ic_set(fd, 1000, 0);
					idle_step = 0;
					woke_at = now;
				} else if (now - idle_at > idle_ms * 1000000LL + 500000000) {
					idle_step = 0;           // still streaming: ask again
				}
			}
			if (ifd >= 0) {
				int busy = 0;
				for (int f = 0; f < MAXF; f++)
					busy |= fing[f].active;
				if (busy) {
					woke_at = 0;
					idle_step = 0;   // a finger woke the IC
					if (idle_armed) {
						struct itimerspec off = { 0 };
						timerfd_settime(ifd, 0, &off, NULL);
						idle_armed = 0;
					}
				} else if (!idle_armed && idle_step == 0) {
					// lifted, or the IC woke without a finger: idle again soon
					idle_armed = 1;
					struct itimerspec it = { .it_value = { idle_ms / 1000, (idle_ms % 1000) * 1000000L } };
					timerfd_settime(ifd, 0, &it, NULL);
				}
			}
			if (tfd >= 0 && any_pending()) {
				struct itimerspec it = { .it_value = { 0, half_ns } };
				timerfd_settime(tfd, 0, &it, NULL);
			}
		}
		if (rec)
			fflush(rec);
	}
	return 0;
}
