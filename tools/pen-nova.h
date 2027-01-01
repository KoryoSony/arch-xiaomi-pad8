// Pen position and tilt exactly as HyperOS calculates them on this tablet:
// integer port of libtouchreport_alg.so (OS4.0.11.0) with the values of
// yupei_nova_{boe,csot}_thp_config.cfg for the P81c (Focus Pen Pro). Checked
// against the original code by pen-nova-test.py. Unit: 1000 = one sensor cell,
// 0 = outer edge of the first cell.
#define NOVA_CELL 1000
#define NOVA_SLOPE 6             // stylus_tip_slope_{tx,rx}
#define NOVA_SLOPE_HOVER 14      // stylus_tip_slope_{tx,rx}_hover
#define NOVA_RING 200            // stylus_ring_threshold
#define NOVA_TILT_THD 300        // stylus_tilt_calibration_thd: 0.30 cell
#define NOVA_TILT_RATE 6         // stylus_tilt_calibration_rate
static const int nova_angle[6] = { 0, 1500, 3000, 4500, 6000, 7000 };   // stylus_angle, 1/100 degree
static const int nova_diff[6] = { 0, 28, 51, 67, 81, 87 };              // stylus_coor_diff, 1/100 cell

struct nova {
	int x, y;               // tip, tilt taken into account
	int dx, dy;             // ring minus tip
	int tilt_x, tilt_y;     // degrees
	int ring, had_ring, lost_ring, frames;
	int kept_x, kept_y;     // last accepted dx, dy
};

static int nova_max(const int *a, int n)
{
	int k = 0;
	for (int i = 1; i < n; i++)
		if (a[i] > a[k])
			k = i;
	return k;
}

// One strip (n fine cells, g coarse groups) becomes one line: the group with
// the peak plus the stronger group beside it, less 1/div of the peak's group.
// near: for the ring, the group and cell of the tip; a ring further than two
// cells away is noise, then the tip's group is read.
static void nova_line(const int16_t *a, int n, int g, int across, int div, int *out, int *cell, int *group)
{
	int top = 0, c = 0, m = 0;
	#define AT(gr, i) (across ? a[(i) * g + (gr)] : a[(gr) * n + (i)])
	for (int i = 0; i < n; i++)
		for (int k = 0; k < g; k++)
			if (AT(k, i) > top) { top = AT(k, i); c = i; m = k; }
	if (*cell >= 0 && abs(c - *cell) > 2) { c = *cell; m = *group; }
	*cell = c; *group = m;
	for (int i = 0; i < n; i++)
		out[i] = AT(m, i);
	int side = m == 0 ? 1 : m == g - 1 ? g - 2 : AT(m - 1, c) > AT(m + 1, c) ? m - 1 : m + 1;
	if (m > 0 && m < g - 1 && div == 6 && (c == 0 || c == n - 1)) {
		for (int i = 0; i < n; i++)
			for (int k = m - 1; k <= m + 1; k += 2)
				if (AT(k, i) > 0)
					out[i] += AT(k, i);
	} else if (AT(side, c) > top / div) {
		for (int i = 0; i < n; i++) {
			int v = AT(side, i) - AT(m, i) / div;
			if (div == 8 || v > 0)
				out[i] += v;
		}
	}
	#undef AT
}

// The mean of everything outside the peak is the floor.
static void nova_floor(int *a, int n)
{
	int k = nova_max(a, n), s = 0, c = 0;
	for (int i = 0; i < n; i++)
		if (i < k - 3 || i > k + 3) { s += a[i]; c++; }
	s = c ? s / c : 0;
	for (int i = 0; i < n; i++)
		a[i] -= s;
}

static int nova_strength(const int *a, int n)
{
	int k = nova_max(a, n), s = a[k];
	if (k > 0 && a[k - 1] > 0) s += a[k - 1];
	if (k < n - 1 && a[k + 1] > 0) s += a[k + 1];
	return s;
}

// edge: stylus_*_edge_param, 8, more in the corners at the last rows
static int nova_tip(const int *a, int n, int slope, int edge)
{
	int k = nova_max(a, n), P = a[k], half = NOVA_CELL / 2;
	if (k == 0 || k == n - 1) {
		int s = abs(a[k ? k - 1 : 1]);
		if (!s) s = 1;
		int v = s * P / 128;
		v = v ? 2 * NOVA_CELL * (P - s) / v * 64 / (edge * 16) : 0;
		if (v > NOVA_CELL) v = NOVA_CELL;
		return k * NOVA_CELL + half + (k ? v - half : half - v);
	}
	int L = a[k - 1], R = a[k + 1], far, low;
	if (L > R) {
		low = R;
		if (k >= 2) far = a[k - 2];
		else { far = P ? R * L / P : 0; if (far > L) far = L * L / far; }
		far -= L;
	} else {
		low = L;
		if (k < n - 2) far = a[k + 2];
		else { far = P ? L * R / P : 0; if (far > R) far = R * R / far; }
		far -= R;
	}
	int d = ((low - P) * slope + far * (16 - slope)) / 8;
	int o = d ? (L - R) * NOVA_CELL / d : 0;
	o = o < -half ? -half : o > half ? half : o;
	return k * NOVA_CELL + half + o;
}

static int nova_ring(const int *a, int n)
{
	int k = nova_max(a, n), in = k > 3 && k < n - 4;
	int hi = in ? 100 : 300, lo = in ? 35 : 105, l = k, r = k;
	while (l > 0) {
		if (a[--l] >= hi) continue;
		if (a[l] < lo) l++;
		break;
	}
	while (r < n - 1) {
		if (a[++r] >= hi) continue;
		if (a[r] < lo) r--;
		break;
	}
	int64_t s = 0, m = 0;
	for (int i = l; i <= r; i++) {
		int w = a[i] > lo ? a[i] - lo : 0;
		s += w; m += (int64_t)w * (i * NOVA_CELL + NOVA_CELL / 2);
	}
	return s ? m / s : 0;
}

// The ring's offset may change by a hundredth of a cell per frame (240 Hz).
static int nova_offset(int v, int edge, int *kept, const struct nova *s)
{
	if (edge)
		return s->frames || s->had_ring ? *kept : 0;
	if (!s->frames) {
		if (abs(v) > nova_diff[5] * 10 * 3 / 2) v = 0;
		*kept = v;
	}
	int step = NOVA_CELL / 100;
	v = v - *kept > step ? *kept + step : v - *kept < -step ? *kept - step : v;
	return *kept = v;
}

static int nova_degrees(int a, int b)   // tilt along the axis whose offset is a
{
	int top = nova_diff[5] * 10, lim = (nova_diff[5] - 1) * 10;
	if (abs(a) >= top) a = a < 0 ? -lim : lim;
	if (abs(b) >= top) b = b < 0 ? -lim : lim;
	int m = (int)(sqrt(abs(a) + abs(b)) * abs(a) / sqrt((int)sqrt((double)a * a + (double)b * b) + 1));
	if (m >= top) m = lim;
	int i = 0;
	while (i < 4 && m >= nova_diff[i + 1] * 10) i++;
	int t = (m - nova_diff[i] * 10) * ((nova_angle[i + 1] - nova_angle[i]) / (nova_diff[i + 1] - nova_diff[i])) / 10 + nova_angle[i];
	return a > 0 ? t / 100 : -(t / 100);
}

// a: four strips of 480: tip 40 x 12, tip 8 x 60, ring 40 x 12, ring 8 x 60.
static void nova_frame(struct nova *s, const int16_t *a, int hover)
{
	int ty[40], tx[60], ry[40], rx[60], cy = -1, cx = -1, gy = 0, gx = 0;
	nova_line(a, 40, 12, 1, 6, ty, &cy, &gy);
	nova_line(a + 480, 60, 8, 0, 6, tx, &cx, &gx);
	nova_floor(ty, 40); nova_floor(tx, 60);
	s->ring = 0;
	if (!s->lost_ring) {
		nova_line(a + 960, 40, 12, 1, 8, ry, &cy, &gy);
		nova_line(a + 1440, 60, 8, 0, 8, rx, &cx, &gx);
		nova_floor(ry, 40); nova_floor(rx, 60);
		s->ring = nova_strength(ry, 40) > NOVA_RING && nova_strength(rx, 60) > NOVA_RING;
		if (!s->ring && s->had_ring) s->lost_ring = 1;
	}
	int slope = hover ? NOVA_SLOPE_HOVER : NOVA_SLOPE;
	int px = nova_max(tx, 60), corner = nova_max(ty, 40) < 38 ? 0 : px == 0 || px == 59 ? 2 : px == 1 || px == 58;
	s->x = nova_tip(tx, 60, slope, 8 + (corner == 2 ? 3 : corner));
	s->y = nova_tip(ty, 40, slope, 8 + (corner == 2 ? 5 : 2 * corner));
	if (s->ring) {
		int kx = nova_max(rx, 60), ky = nova_max(ry, 40);
		s->dy = nova_offset(nova_ring(ry, 40) - s->y, ky < 3 || ky >= 37, &s->kept_y, s);
		s->dx = nova_offset(nova_ring(rx, 60) - s->x, kx < 3 || kx >= 57, &s->kept_x, s);
		if (abs(s->dx) > NOVA_TILT_THD) s->x -= (s->dx - (s->dx > 0 ? NOVA_TILT_THD : -NOVA_TILT_THD)) / NOVA_TILT_RATE;
		if (abs(s->dy) > NOVA_TILT_THD) s->y -= (s->dy - (s->dy > 0 ? NOVA_TILT_THD : -NOVA_TILT_THD)) / NOVA_TILT_RATE;
		s->tilt_x = nova_degrees(s->dx, s->dy);
		s->tilt_y = nova_degrees(s->dy, s->dx);
	}
	s->had_ring = s->ring;
	s->frames++;
}
