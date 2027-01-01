// yupei-present-gnome: show a headless GNOME Shell on the yupei panel.
//
// GNOME Shell runs with mutter's headless backend. This client asks it (over
// D-Bus, the RemoteDesktop + ScreenCast APIs gnome-remote-desktop uses) for a
// virtual monitor the size of the panel (created by gnome-shell at startup),
// receives its frames over PipeWire,
// and shows them as two side-by-side planes (the panel needs one plane per
// DSI half). Touches from the panel's touchscreen are forwarded back as
// RemoteDesktop touch events, so GNOME behaves as on a touch device.
//
// Touch mapping (the digitizer is portrait, the panel landscape) can be
// adjusted with YUPEI_TOUCH_SWAP=0/1, YUPEI_TOUCH_INVERT_X=1, YUPEI_TOUCH_INVERT_Y=1.
//
// Build: gcc -O2 yupei-present-gnome.c $(pkg-config --cflags --libs gio-2.0 libpipewire-0.3) -lpthread
#define _GNU_SOURCE
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <linux/dma-buf.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <linux/input.h>
#include <pipewire/pipewire.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spa/param/video/format-utils.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stddef.h>
#include <time.h>
#include <unistd.h>

#define U64(p) ((uint64_t)(uintptr_t)(p))

static void die(const char *what)
{
	fprintf(stderr, "yupei-present-gnome: %s: %s\n", what, strerror(errno));
	exit(1);
}

/* ---------------------------------------------------------------- KMS */

static int drm;
static uint32_t crtc_id, conn_id, planes[2], mode_blob;
static struct drm_mode_modeinfo mode;
struct dumb { uint32_t fb, pitch; uint8_t *map; };
static struct dumb scan[2];
static int front = -1, blanked, shown_idx;
// active: the CRTC is lit (otherwise the next commit is a full modeset).
// shown_fb: the framebuffer on screen (a dumb buffer or an imported DMA-BUF).
static int active;
static uint32_t shown_fb;

static void kio(unsigned long req, void *arg, const char *what)
{
	if (ioctl(drm, req, arg) < 0)
		die(what);
}

static uint32_t prop(uint32_t obj, uint32_t type, const char *name)
{
	struct drm_mode_obj_get_properties gp = { .obj_id = obj, .obj_type = type };
	kio(DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp, "OBJ_GETPROPERTIES");
	uint32_t ids[gp.count_props + 1];
	uint64_t vals[gp.count_props + 1];
	gp.props_ptr = U64(ids);
	gp.prop_values_ptr = U64(vals);
	kio(DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp, "OBJ_GETPROPERTIES");
	for (uint32_t i = 0; i < gp.count_props; i++) {
		struct drm_mode_get_property p = { .prop_id = ids[i] };
		kio(DRM_IOCTL_MODE_GETPROPERTY, &p, "GETPROPERTY");
		if (!strcmp(p.name, name))
			return ids[i];
	}
	fprintf(stderr, "yupei-present-gnome: object %u has no property %s\n", obj, name);
	exit(1);
}

static void kms_init(void)
{
	drm = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (drm < 0)
		die("open /dev/dri/card0");
	if (ioctl(drm, DRM_IOCTL_SET_MASTER, 0) < 0)
		die("DRM master (is another compositor running?)");
	struct drm_set_client_cap cap = { DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1 };
	kio(DRM_IOCTL_SET_CLIENT_CAP, &cap, "CAP_UNIVERSAL_PLANES");
	cap = (struct drm_set_client_cap){ DRM_CLIENT_CAP_ATOMIC, 1 };
	kio(DRM_IOCTL_SET_CLIENT_CAP, &cap, "CAP_ATOMIC");

	struct drm_mode_card_res res = {0};
	kio(DRM_IOCTL_MODE_GETRESOURCES, &res, "GETRESOURCES");
	uint32_t crtcs[res.count_crtcs + 1], conns[res.count_connectors + 1], encs[res.count_encoders + 1];
	res.count_fbs = 0;
	res.crtc_id_ptr = U64(crtcs);
	res.connector_id_ptr = U64(conns);
	res.encoder_id_ptr = U64(encs);
	kio(DRM_IOCTL_MODE_GETRESOURCES, &res, "GETRESOURCES");

	uint32_t enc_id = 0;
	for (uint32_t i = 0; i < res.count_connectors && !conn_id; i++) {
		struct drm_mode_get_connector c = { .connector_id = conns[i] };
		kio(DRM_IOCTL_MODE_GETCONNECTOR, &c, "GETCONNECTOR");
		if (c.connector_type != DRM_MODE_CONNECTOR_DSI || c.connection != 1 || !c.count_modes)
			continue;
		struct drm_mode_modeinfo modes[c.count_modes];
		uint32_t e[c.count_encoders + 1];
		c.count_props = 0;
		c.modes_ptr = U64(modes);
		c.encoders_ptr = U64(e);
		kio(DRM_IOCTL_MODE_GETCONNECTOR, &c, "GETCONNECTOR");
		mode = modes[0];
		for (uint32_t m = 0; m < c.count_modes; m++)
			if (modes[m].type & DRM_MODE_TYPE_PREFERRED)
				mode = modes[m];
		// Refresh rate: YUPEI_REFRESH (Hz) if the panel has that mode at the
		// preferred size, otherwise the preferred mode (120 Hz on yupei).
		const char *hz = getenv("YUPEI_REFRESH");
		for (uint32_t m = 0; hz && m < c.count_modes; m++)
			if (modes[m].hdisplay == mode.hdisplay && modes[m].vdisplay == mode.vdisplay &&
			    modes[m].vrefresh == (uint32_t)atoi(hz)) {
				mode = modes[m];
				break;
			}
		conn_id = conns[i];
		enc_id = e[0];
	}
	if (!conn_id) {
		fprintf(stderr, "yupei-present-gnome: no connected DSI panel\n");
		exit(1);
	}
	struct drm_mode_get_encoder enc = { .encoder_id = enc_id };
	kio(DRM_IOCTL_MODE_GETENCODER, &enc, "GETENCODER");
	int crtc_idx = __builtin_ctz(enc.possible_crtcs);
	crtc_id = crtcs[crtc_idx];

	struct drm_mode_get_plane_res pr = {0};
	kio(DRM_IOCTL_MODE_GETPLANERESOURCES, &pr, "GETPLANERESOURCES");
	uint32_t pids[pr.count_planes + 1];
	pr.plane_id_ptr = U64(pids);
	kio(DRM_IOCTL_MODE_GETPLANERESOURCES, &pr, "GETPLANERESOURCES");
	int np = 0;
	for (uint32_t i = 0; i < pr.count_planes && np < 2; i++) {
		struct drm_mode_get_plane gp = { .plane_id = pids[i] };
		kio(DRM_IOCTL_MODE_GETPLANE, &gp, "GETPLANE");
		if (gp.possible_crtcs & (1u << crtc_idx))
			planes[np++] = pids[i];
	}

	for (int i = 0; i < 2; i++) {
		struct drm_mode_create_dumb cd = { .width = mode.hdisplay, .height = mode.vdisplay, .bpp = 32 };
		kio(DRM_IOCTL_MODE_CREATE_DUMB, &cd, "CREATE_DUMB");
		struct drm_mode_fb_cmd2 fb = { .width = cd.width, .height = cd.height,
					       .pixel_format = DRM_FORMAT_XRGB8888 };
		fb.handles[0] = cd.handle;
		fb.pitches[0] = cd.pitch;
		kio(DRM_IOCTL_MODE_ADDFB2, &fb, "ADDFB2");
		struct drm_mode_map_dumb md = { .handle = cd.handle };
		kio(DRM_IOCTL_MODE_MAP_DUMB, &md, "MAP_DUMB");
		uint8_t *map = mmap(0, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm, md.offset);
		if (map == MAP_FAILED)
			die("mmap dumb");
		memset(map, 0, cd.size);
		scan[i] = (struct dumb){ fb.fb_id, cd.pitch, map };
	}
	struct drm_mode_create_blob mb = { .data = U64(&mode), .length = sizeof mode };
	kio(DRM_IOCTL_MODE_CREATEPROPBLOB, &mb, "CREATEPROPBLOB");
	mode_blob = mb.blob_id;
}

// Show fb on both planes (one per DSI half). With nonblock, the commit
// returns at once and a page-flip event arrives on the DRM fd at the vblank
// that shows it; a modeset always blocks. Returns 0, or -errno.
static int kms_commit(uint32_t fb, int nonblock)
{
	uint32_t objs[4], counts[4], props[32];
	uint64_t vals[32];
	int no = 0, k = 0, modeset = !active;
	uint32_t w = mode.hdisplay / 2, h = mode.vdisplay;
	if (modeset) {
		objs[no] = conn_id; counts[no++] = 1;
		props[k] = prop(conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID"); vals[k++] = crtc_id;
		objs[no] = crtc_id; counts[no++] = 2;
		props[k] = prop(crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID"); vals[k++] = mode_blob;
		props[k] = prop(crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE"); vals[k++] = 1;
	}
	for (int i = 0; i < 2; i++) {
		uint32_t p = planes[i], t = DRM_MODE_OBJECT_PLANE;
		objs[no] = p;
		counts[no++] = modeset ? 10 : 1;
		props[k] = prop(p, t, "FB_ID"); vals[k++] = fb;
		if (modeset) {
			props[k] = prop(p, t, "CRTC_ID"); vals[k++] = crtc_id;
			props[k] = prop(p, t, "SRC_X"); vals[k++] = (uint64_t)(i * w) << 16;
			props[k] = prop(p, t, "SRC_Y"); vals[k++] = 0;
			props[k] = prop(p, t, "SRC_W"); vals[k++] = (uint64_t)w << 16;
			props[k] = prop(p, t, "SRC_H"); vals[k++] = (uint64_t)h << 16;
			props[k] = prop(p, t, "CRTC_X"); vals[k++] = i * w;
			props[k] = prop(p, t, "CRTC_Y"); vals[k++] = 0;
			props[k] = prop(p, t, "CRTC_W"); vals[k++] = w;
			props[k] = prop(p, t, "CRTC_H"); vals[k++] = h;
		}
	}
	struct drm_mode_atomic at = {
		.flags = modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET
				 : nonblock ? DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT : 0,
		.count_objs = no, .objs_ptr = U64(objs), .count_props_ptr = U64(counts),
		.props_ptr = U64(props), .prop_values_ptr = U64(vals),
	};
	if (ioctl(drm, DRM_IOCTL_MODE_ATOMIC, &at) < 0)
		return -errno;
	active = 1;
	shown_fb = fb;
	return modeset || !nonblock ? 1 : 0;   // 1: already on screen, no event follows
}

// Show dumb buffer idx (blocking).
static void kms_show(int idx)
{
	int r = kms_commit(scan[idx].fb, 0);
	if (r < 0) {
		errno = -r;
		die("ATOMIC commit");
	}
	front = idx;
	shown_idx = idx;
}

// Screen off: detach the planes and deactivate the CRTC (the panel powers
// down and the touch controller follows it). Screen on: modeset again with
// the last frame.

static void kms_blank(void)
{
	uint32_t objs[4], counts[4], props[8];
	uint64_t vals[8];
	int no = 0, k = 0;
	for (int i = 0; i < 2; i++) {
		objs[no] = planes[i]; counts[no++] = 2;
		props[k] = prop(planes[i], DRM_MODE_OBJECT_PLANE, "FB_ID"); vals[k++] = 0;
		props[k] = prop(planes[i], DRM_MODE_OBJECT_PLANE, "CRTC_ID"); vals[k++] = 0;
	}
	objs[no] = crtc_id; counts[no++] = 1;
	props[k] = prop(crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE"); vals[k++] = 0;
	struct drm_mode_atomic at = {
		.flags = DRM_MODE_ATOMIC_ALLOW_MODESET, .count_objs = no, .objs_ptr = U64(objs),
		.count_props_ptr = U64(counts), .props_ptr = U64(props), .prop_values_ptr = U64(vals),
	};
	if (ioctl(drm, DRM_IOCTL_MODE_ATOMIC, &at) < 0)
		fprintf(stderr, "yupei-present-gnome: blank failed: %s\n", strerror(errno));
	active = 0;   // next commit does a full modeset
}

/* -------------------------------------------------------- GNOME D-Bus */

static GDBusConnection *bus;
static char *rd_session, *sc_stream;
static uint32_t node_id;

static GVariant *call(const char *name, const char *path, const char *iface,
		      const char *method, GVariant *args, const char *reply)
{
	GError *err = NULL;
	GVariant *r = g_dbus_connection_call_sync(bus, name, path, iface, method, args,
						   reply ? G_VARIANT_TYPE(reply) : NULL,
						   G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &err);
	if (!r) {
		fprintf(stderr, "yupei-present-gnome: %s.%s: %s\n", iface, method, err->message);
		exit(1);
	}
	return r;
}

static void on_session_closed(GDBusConnection *c, const char *sender, const char *path,
			      const char *iface, const char *signal, GVariant *params, gpointer d)
{
	fprintf(stderr, "yupei-present-gnome: remote desktop session closed, exiting\n");
	exit(2);
}

static void on_stream_added(GDBusConnection *c, const char *sender, const char *path,
			    const char *iface, const char *signal, GVariant *params, gpointer d)
{
	g_variant_get(params, "(u)", &node_id);
}

static void gnome_init(void)
{
	GError *err = NULL;
	bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
	if (!bus) {
		fprintf(stderr, "yupei-present-gnome: session bus: %s\n", err->message);
		exit(1);
	}
	// We start before GNOME (so we, not mutter, become DRM master): wait for it.
	for (int i = 0;; i++) {
		GVariant *o = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
			"org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", "org.gnome.Mutter.ScreenCast"),
			G_VARIANT_TYPE("(b)"), 0, -1, NULL, NULL);
		gboolean up = FALSE;
		if (o)
			g_variant_get(o, "(b)", &up);
		if (up)
			break;
		if (i > 900) {
			fprintf(stderr, "yupei-present-gnome: GNOME Shell did not appear on the bus\n");
			exit(1);
		}
		usleep(100000);
	}
	GVariant *r = call("org.gnome.Mutter.RemoteDesktop", "/org/gnome/Mutter/RemoteDesktop",
			   "org.gnome.Mutter.RemoteDesktop", "CreateSession", NULL, "(o)");
	g_variant_get(r, "(o)", &rd_session);
	r = call("org.gnome.Mutter.RemoteDesktop", rd_session, "org.freedesktop.DBus.Properties", "Get",
		 g_variant_new("(ss)", "org.gnome.Mutter.RemoteDesktop.Session", "SessionId"), "(v)");
	GVariant *v;
	g_variant_get(r, "(v)", &v);
	const char *session_id = g_variant_get_string(v, NULL);

	GVariantBuilder opts;
	g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&opts, "{sv}", "remote-desktop-session-id", g_variant_new_string(session_id));
	r = call("org.gnome.Mutter.ScreenCast", "/org/gnome/Mutter/ScreenCast",
		 "org.gnome.Mutter.ScreenCast", "CreateSession", g_variant_new("(a{sv})", &opts), "(o)");
	char *sc_session;
	g_variant_get(r, "(o)", &sc_session);

	// Record the virtual monitor gnome-shell created at startup
	// (--virtual-monitor WxH, connector Meta-0), cursor drawn into frames.
	// Hot-adding one with RecordVirtual makes headless, software-rendered
	// mutter crash or stall when the stream starts.
	const char *connector = getenv("YUPEI_MONITOR") ? getenv("YUPEI_MONITOR") : "Meta-0";
	g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&opts, "{sv}", "cursor-mode", g_variant_new_uint32(1));
	r = call("org.gnome.Mutter.ScreenCast", sc_session, "org.gnome.Mutter.ScreenCast.Session",
		 "RecordMonitor", g_variant_new("(sa{sv})", connector, &opts), "(o)");
	g_variant_get(r, "(o)", &sc_stream);

	g_dbus_connection_signal_subscribe(bus, NULL, "org.gnome.Mutter.ScreenCast.Stream",
					   "PipeWireStreamAdded", sc_stream, NULL,
					   G_DBUS_SIGNAL_FLAGS_NONE, on_stream_added, NULL, NULL);
	g_dbus_connection_signal_subscribe(bus, NULL, "org.gnome.Mutter.RemoteDesktop.Session",
					   "Closed", rd_session, NULL,
					   G_DBUS_SIGNAL_FLAGS_NONE, on_session_closed, NULL, NULL);
	call("org.gnome.Mutter.RemoteDesktop", rd_session, "org.gnome.Mutter.RemoteDesktop.Session",
	     "Start", NULL, NULL);
	for (int i = 0; !node_id && i < 1000; i++)
		g_main_context_iteration(NULL, FALSE), usleep(10000);
	if (!node_id) {
		fprintf(stderr, "yupei-present-gnome: no PipeWire stream from mutter\n");
		exit(1);
	}
	fprintf(stderr, "yupei-present-gnome: remote desktop %s, stream %s, pipewire node %u\n",
		rd_session, sc_stream, node_id);
}

/* -------------------------------------------------------------- touch */

// Prefer yupei-touchd's screen-oriented device; the panel's own
// NVTCapacitiveTouchScreen (portrait axes) only reports in non-THP setups.
static int open_touch(char *name, size_t len, int *oriented)
{
	for (int pass = 0; pass < 2; pass++)
		for (int i = 0; i < 64; i++) {
			char path[64];
			snprintf(path, sizeof path, "/dev/input/event%d", i);
			int f = open(path, O_RDONLY | O_CLOEXEC);
			if (f < 0)
				continue;
			if (ioctl(f, EVIOCGNAME(len), name) >= 0 &&
			    (pass == 0 ? !strcmp(name, "yupei-thp-touch") : strstr(name, "TouchScreen") != NULL)) {
				*oriented = pass == 0;
				return f;
			}
			close(f);
		}
	return -1;
}

static void touch_loop(int fd, const char *name, int oriented);

static void *touch_thread(void *arg)
{
	for (;;) {   // re-open if the device goes away (e.g. yupei-touchd restarts)
		char name[128] = "";
		int oriented = 0, fd = -1;
		for (int tries = 0; tries < 20 && fd < 0; tries++) {   // give yupei-touchd a moment
			fd = open_touch(name, sizeof name, &oriented);
			if (fd >= 0 && !oriented && tries < 19) {
				close(fd);
				fd = -1;
				sleep(1);
			}
		}
		if (fd < 0) {
			sleep(2);
			continue;
		}
		touch_loop(fd, name, oriented);
		close(fd);
		sleep(1);
	}
	return NULL;
}

static void touch_loop(int fd, const char *name, int oriented)
{
	struct input_absinfo ax, ay;
	if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) < 0 ||
	    ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) < 0 ||
	    ax.maximum <= 0 || ay.maximum <= 0)
		return;
	const char *e;
	int swap = (e = getenv("YUPEI_TOUCH_SWAP")) ? atoi(e) : !oriented;
	int inv_x = (e = getenv("YUPEI_TOUCH_INVERT_X")) ? atoi(e) : 0;
	int inv_y = (e = getenv("YUPEI_TOUCH_INVERT_Y")) ? atoi(e) : 0;
	fprintf(stderr, "yupei-present-gnome: touch %s x 0..%d y 0..%d swap=%d invx=%d invy=%d\n",
		name, ax.maximum, ay.maximum, swap, inv_x, inv_y);
	if (oriented)
		inv_x = inv_y = 0;

	enum { MAXS = 16 };
	struct { int id, x, y, dirty, down; } s[MAXS];
	memset(s, 0, sizeof s);
	for (int i = 0; i < MAXS; i++)
		s[i].id = -1;
	int slot = 0;
	const char *ifc = "org.gnome.Mutter.RemoteDesktop.Session", *svc = "org.gnome.Mutter.RemoteDesktop";
	struct input_event ev;
	while (read(fd, &ev, sizeof ev) == sizeof ev) {
		if (ev.type == EV_ABS) {
			if (ev.code == ABS_MT_SLOT)
				slot = ev.value >= 0 && ev.value < MAXS ? ev.value : MAXS;
			else if (slot == MAXS)
				continue;
			else if (ev.code == ABS_MT_TRACKING_ID)
				s[slot].id = ev.value, s[slot].dirty = 1;
			else if (ev.code == ABS_MT_POSITION_X)
				s[slot].x = ev.value, s[slot].dirty = 1;
			else if (ev.code == ABS_MT_POSITION_Y)
				s[slot].y = ev.value, s[slot].dirty = 1;
		} else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
			for (int i = 0; i < MAXS; i++) {
				if (!s[i].dirty)
					continue;
				s[i].dirty = 0;
				double fx = (double)s[i].x / (ax.maximum + 1), fy = (double)s[i].y / (ay.maximum + 1);
				double u = swap ? fy : fx, v = swap ? fx : fy;
				if (inv_x) u = 1 - u;
				if (inv_y) v = 1 - v;
				double px = u * mode.hdisplay, py = v * mode.vdisplay;
				if (s[i].id >= 0 && !s[i].down) {
					s[i].down = 1;
					g_dbus_connection_call(bus, svc, rd_session, ifc, "NotifyTouchDown",
							       g_variant_new("(sudd)", sc_stream, i, px, py),
							       NULL, 0, -1, NULL, NULL, NULL);
				} else if (s[i].id >= 0) {
					g_dbus_connection_call(bus, svc, rd_session, ifc, "NotifyTouchMotion",
							       g_variant_new("(sudd)", sc_stream, i, px, py),
							       NULL, 0, -1, NULL, NULL, NULL);
				} else if (s[i].down) {
					s[i].down = 0;
					g_dbus_connection_call(bus, svc, rd_session, ifc, "NotifyTouchUp",
							       g_variant_new("(u)", i), NULL, 0, -1, NULL, NULL, NULL);
				}
			}
			g_dbus_connection_flush_sync(bus, NULL, NULL);
		}
	}
	// Device gone: release any fingers still down.
	for (int i = 0; i < MAXS; i++)
		if (s[i].down)
			g_dbus_connection_call(bus, svc, rd_session, ifc, "NotifyTouchUp",
					       g_variant_new("(u)", i), NULL, 0, -1, NULL, NULL, NULL);
}

/* ------------------------------------------------- mouse and keyboard */

// Headless mutter ignores physical input devices: forward mice and keyboards
// (anything with relative axes or letter keys) as RemoteDesktop events.
// Devices are rescanned every 2 s so hot-plugged ones are picked up.
#define BITS(n) (((n) + 8 * sizeof(long) - 1) / (8 * sizeof(long)))
static int test_bit(const unsigned long *b, int n) { return (b[n / (8 * sizeof(long))] >> (n % (8 * sizeof(long)))) & 1; }

static void rd_call(const char *method, GVariant *args)
{
	g_dbus_connection_call(bus, "org.gnome.Mutter.RemoteDesktop", rd_session,
			       "org.gnome.Mutter.RemoteDesktop.Session", method, args,
			       NULL, 0, -1, NULL, NULL, NULL);
}

static void *input_thread(void *arg)
{
	enum { MAXDEV = 32 };
	int fds[MAXDEV];
	char paths[MAXDEV][32];
	int n = 0;
	for (;;) {
		// (Re)scan for new devices.
		for (int i = 0; i < 64; i++) {
			char p[32], name[128] = "";
			snprintf(p, sizeof p, "/dev/input/event%d", i);
			int known = 0;
			for (int k = 0; k < n; k++)
				if (!strcmp(paths[k], p)) known = 1;
			if (known || n == MAXDEV)
				continue;
			int fd = open(p, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
			if (fd < 0)
				continue;
			unsigned long ev[BITS(EV_MAX + 1)] = {0}, keys[BITS(KEY_MAX + 1)] = {0}, rel[BITS(REL_MAX + 1)] = {0};
			ioctl(fd, EVIOCGNAME(sizeof name), name);
			ioctl(fd, EVIOCGBIT(0, sizeof ev), ev);
			ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
			ioctl(fd, EVIOCGBIT(EV_REL, sizeof rel), rel);
			int mouse = test_bit(ev, EV_REL) && test_bit(rel, REL_X) && test_bit(keys, BTN_LEFT);
			int kbd = test_bit(ev, EV_KEY) && test_bit(keys, KEY_A) && test_bit(keys, KEY_Z);
			if (!mouse && !kbd) {
				close(fd);
				continue;
			}
			fprintf(stderr, "yupei-present-gnome: input %s: %s (%s)\n", p, name,
				mouse && kbd ? "mouse+keyboard" : mouse ? "mouse" : "keyboard");
			strcpy(paths[n], p);
			fds[n++] = fd;
		}
		// Forward events for ~2 s, then rescan.
		struct pollfd pfd[MAXDEV];
		for (int k = 0; k < n; k++)
			pfd[k] = (struct pollfd){ .fd = fds[k], .events = POLLIN };
		for (int t = 0; t < 20; t++) {
			if (poll(pfd, n, 100) <= 0)
				continue;
			int dx = 0, dy = 0;
			for (int k = 0; k < n; k++) {
				if (pfd[k].revents & (POLLERR | POLLHUP)) {   // unplugged
					close(fds[k]);
					if (k != n - 1) {
						fds[k] = fds[n - 1];
						memcpy(paths[k], paths[n - 1], sizeof paths[k]);
						pfd[k] = pfd[n - 1];
					}
					n--; k--;
					continue;
				}
				struct input_event e;
				while (read(fds[k], &e, sizeof e) == sizeof e) {
					if (e.type == EV_REL && e.code == REL_X)
						dx += e.value;
					else if (e.type == EV_REL && e.code == REL_Y)
						dy += e.value;
					else if (e.type == EV_REL && e.code == REL_WHEEL)
						rd_call("NotifyPointerAxisDiscrete", g_variant_new("(ui)", 0, -e.value));
					else if (e.type == EV_REL && e.code == REL_HWHEEL)
						rd_call("NotifyPointerAxisDiscrete", g_variant_new("(ui)", 1, e.value));
					else if (e.type == EV_KEY && e.value != 2 && e.code >= BTN_MOUSE && e.code < BTN_JOYSTICK)
						rd_call("NotifyPointerButton", g_variant_new("(ib)", e.code, e.value));
					else if (e.type == EV_KEY && e.value != 2 && e.code < BTN_MISC)
						rd_call("NotifyKeyboardKeycode", g_variant_new("(ub)", e.code, e.value));
				}
			}
			if (dx || dy)
				rd_call("NotifyPointerMotionRelative", g_variant_new("(dd)", (double)dx, (double)dy));
			g_dbus_connection_flush_sync(bus, NULL, NULL);
		}
	}
	return NULL;
}

/* ----------------------------------------------------------- PipeWire */

static struct pw_stream *stream;
static struct pw_core *core;
static struct spa_video_info_raw info;

static int use_dmabuf;
static double copy_ms, commit_ms;

static void on_param_changed(void *d, uint32_t id, const struct spa_pod *param)
{
	if (!param || id != SPA_PARAM_Format)
		return;
	spa_format_video_raw_parse(param, &info);
	fprintf(stderr, "yupei-present-gnome: stream %ux%u format %u, max %u/%u fps\n",
		info.size.width, info.size.height, info.format, info.max_framerate.num, info.max_framerate.denom);
	// A format with a modifier means mutter renders into DMA-BUFs that we can
	// scan out directly; otherwise it copies frames into shared memory.
	use_dmabuf = (info.flags & SPA_VIDEO_FLAG_MODIFIER) != 0;
	fprintf(stderr, "yupei-present-gnome: %s, modifier 0x%llx\n",
		use_dmabuf ? "zero-copy DMA-BUF scanout" : "shared-memory copy",
		(unsigned long long)info.modifier);
	uint8_t buf[256];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
	const struct spa_pod *p = spa_pod_builder_add_object(&b,
		SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
		// 4 buffers: one on screen, one queued for the next flip, two for mutter.
		SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 3, 8),
		SPA_PARAM_BUFFERS_dataType, SPA_POD_Int(use_dmabuf ? (1 << SPA_DATA_DmaBuf)
							: (1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
	pw_stream_update_params(stream, &p, 1);
}

/* ------------------------------------------------- zero-copy scanout */

// Each DMA-BUF from mutter is imported once as a KMS framebuffer (kept in
// pw_buffer.user_data). A buffer stays dequeued while it is on screen or
// waiting to flip, so mutter never renders into a buffer being scanned out.
static struct pw_buffer *on_screen, *flipping, *next_buf;
static unsigned n_recv, n_flip, n_done, n_bufs, n_waited;
static struct pw_loop *pwloop;

// Frames whose GPU rendering has not finished yet. mutter hands a buffer over
// as soon as its draw is submitted (msm_drm has no syncobj, so no explicit
// sync); scanning it out then shows a half-drawn frame. Its DMA-BUF carries
// KGSL's implicit fence: export it as a sync_file and flip only once it has
// signalled. Kept in arrival order (the GPU finishes them in order).
#define MAX_WAIT 3
static struct waiting { struct pw_buffer *b; struct spa_source *src; double t; } wait_q[MAX_WAIT];

// Frame-time statistics, logged with the fps line: gaps between mutter's
// frames while something moves (< 100 ms apart), and how long each frame
// waited for the GPU after mutter handed it over.
static double now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
// Tell yupei-gpu-power (abstract socket) to raise the GPU clock floor now:
// 't' = frames started after a pause, 's' = a frame was slow on the GPU.
// It otherwise polls the GPU load and would react only after the first
// frames of an animation had already run at the idle clock.
static void gpu_hint(char c)
{
	static int fd = -1;
	static const char name[] = "yupei-gpu-power";
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	if (fd < 0)
		fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return;
	memcpy(a.sun_path + 1, name, sizeof name - 1);
	sendto(fd, &c, 1, MSG_DONTWAIT, (struct sockaddr *)&a, offsetof(struct sockaddr_un, sun_path) + sizeof name);
}
static unsigned gap_hist[6], gpu_hist[6];   // <7, 7-10, 10-14, 14-21, 21-35, >=35 ms
static double gpu_max, last_frame_ms;
static void hist_add(unsigned *h, double ms)
{
	static const double edge[5] = { 7, 10, 14, 21, 35 };
	int i = 0;
	while (i < 5 && ms >= edge[i])
		i++;
	h[i]++;
}
static int n_wait;

static uint32_t import_fb(struct pw_buffer *b)
{
	struct spa_data *sd = &b->buffer->datas[0];
	if (sd->type != SPA_DATA_DmaBuf || sd->fd < 0 || !sd->chunk)
		return 0;
	struct drm_prime_handle ph = { .fd = (int)sd->fd };
	if (ioctl(drm, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph) < 0) {
		fprintf(stderr, "yupei-present-gnome: PRIME import: %s\n", strerror(errno));
		return 0;
	}
	struct drm_mode_fb_cmd2 fb = {
		.width = info.size.width, .height = info.size.height,
		.pixel_format = DRM_FORMAT_XRGB8888,   // SPA BGRx/BGRA (alpha ignored)
	};
	fb.handles[0] = ph.handle;
	fb.pitches[0] = sd->chunk->stride;
	fb.offsets[0] = sd->chunk->offset;
	if (info.modifier != DRM_FORMAT_MOD_INVALID) {
		fb.flags = DRM_MODE_FB_MODIFIERS;
		fb.modifier[0] = info.modifier;
	}
	int r = ioctl(drm, DRM_IOCTL_MODE_ADDFB2, &fb);
	int e = errno;
	struct drm_gem_close gc = { .handle = ph.handle };
	ioctl(drm, DRM_IOCTL_GEM_CLOSE, &gc);   // the framebuffer keeps its own reference
	if (r < 0) {
		fprintf(stderr, "yupei-present-gnome: ADDFB2 dmabuf %ux%u stride %u: %s\n",
			fb.width, fb.height, fb.pitches[0], strerror(e));
		return 0;
	}
	return fb.fb_id;
}

static void on_add_buffer(void *d, struct pw_buffer *b)
{
	b->user_data = NULL;
	n_bufs++;
}

static void on_remove_buffer(void *d, struct pw_buffer *b)
{
	uint32_t fb = (uint32_t)(uintptr_t)b->user_data;
	if (b == on_screen)
		on_screen = NULL;
	if (b == flipping)
		flipping = NULL;
	if (b == next_buf)
		next_buf = NULL;
	for (int i = 0; i < n_wait; i++)
		if (wait_q[i].b == b) {
			pw_loop_destroy_source(pwloop, wait_q[i].src);
			memmove(&wait_q[i], &wait_q[i + 1], (n_wait - i - 1) * sizeof *wait_q);
			n_wait--;
			break;
		}
	// Still scanned out: keep the framebuffer (it holds the memory) until
	// the next frame replaces it; RMFB on the shown fb would blank the panel.
	if (fb && fb != shown_fb) {
		ioctl(drm, DRM_IOCTL_MODE_RMFB, &fb);
	}
	b->user_data = NULL;
}

static void count_frame(void);

// Start the flip to b; false if it could not be shown (b is then requeued).
static int flip_to(struct pw_buffer *b)
{
	uint32_t fb = (uint32_t)(uintptr_t)b->user_data;
	if (!fb) {
		fb = import_fb(b);
		if (!fb) {
			pw_stream_queue_buffer(stream, b);
			return 0;
		}
		b->user_data = (void *)(uintptr_t)fb;
	}
	int r = kms_commit(fb, 1);
	if (r < 0) {
		fprintf(stderr, "yupei-present-gnome: flip: %s\n", strerror(-r));
		pw_stream_queue_buffer(stream, b);
		return 0;
	}
	count_frame();
	n_flip++;
	if (r == 1) {   // modeset: shown already
		if (on_screen)
			pw_stream_queue_buffer(stream, on_screen);
		on_screen = b;
	} else {
		flipping = b;
	}
	return 1;
}

// DRM fd readable: a flip finished. Release the buffer it replaced and
// start the newest frame that arrived in the meantime.
static void on_drm_event(void *data, int fd, uint32_t mask)
{
	char ev[1024];
	ssize_t n = read(drm, ev, sizeof ev);
	int done = 0;
	for (ssize_t o = 0; n > 0 && o + (ssize_t)sizeof(struct drm_event) <= n;) {
		struct drm_event *e = (struct drm_event *)(ev + o);
		if (e->type == DRM_EVENT_FLIP_COMPLETE)
			done = 1, n_done++;
		o += e->length ? e->length : n;
	}
	if (!done || !flipping)
		return;
	if (on_screen)
		pw_stream_queue_buffer(stream, on_screen);
	on_screen = flipping;
	flipping = NULL;
	if (blanked) {
		kms_blank();
		if (next_buf)
			pw_stream_queue_buffer(stream, next_buf);
		next_buf = NULL;
		return;
	}
	if (next_buf) {
		struct pw_buffer *b = next_buf;
		next_buf = NULL;
		flip_to(b);
	}
}

// A finished frame: flip now, or after the flip in flight (newest wins).
static void frame_ready(struct pw_buffer *b)
{
	if (blanked) {   // the screen went off while this frame was rendering
		pw_stream_queue_buffer(stream, b);
		return;
	}
	if (flipping) {
		if (next_buf)
			pw_stream_queue_buffer(stream, next_buf);
		next_buf = b;
		return;
	}
	flip_to(b);
}

// A waiting frame's fence signalled: it and every older frame are done.
// Show it; give the older ones straight back to mutter.
static void on_fence(void *data, int fd, uint32_t mask)
{
	struct pw_buffer *b = data;
	int k;
	for (k = 0; k < n_wait && wait_q[k].b != b; k++);
	if (k == n_wait)
		return;
	double w = now_ms() - wait_q[k].t;
	hist_add(gpu_hist, w);
	if (w > 5)
		gpu_hint('s');
	if (w > gpu_max)
		gpu_max = w;
	for (int i = 0; i <= k; i++) {
		pw_loop_destroy_source(pwloop, wait_q[i].src);   // closes the sync_file
		if (i < k)
			pw_stream_queue_buffer(stream, wait_q[i].b);
	}
	memmove(&wait_q[0], &wait_q[k + 1], (n_wait - k - 1) * sizeof *wait_q);
	n_wait -= k + 1;
	frame_ready(b);
}

static void present_dmabuf(struct pw_buffer *b)
{
	struct spa_data *sd = &b->buffer->datas[0];
	if (!sd->chunk || !sd->chunk->size || (sd->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) {
		pw_stream_queue_buffer(stream, b);
		return;
	}
	n_recv++;
	double t = now_ms();
	if (last_frame_ms && t - last_frame_ms < 100)
		hist_add(gap_hist, t - last_frame_ms);
	else
		gpu_hint('t');   // first frame after a pause
	{
		static double last_hint;   // keep the floor up while frames flow
		if (t - last_hint > 200) {
			gpu_hint('t');
			last_hint = t;
		}
	}
	last_frame_ms = t;
	struct dma_buf_export_sync_file es = { .flags = DMA_BUF_SYNC_READ, .fd = -1 };
	if (ioctl((int)sd->fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &es) == 0) {
		struct pollfd pf = { .fd = es.fd, .events = POLLIN };
		if (poll(&pf, 1, 0) == 0) {   // still rendering: wait for it
			if (n_wait == MAX_WAIT) {   // drop the oldest waiting frame
				pw_loop_destroy_source(pwloop, wait_q[0].src);
				pw_stream_queue_buffer(stream, wait_q[0].b);
				memmove(&wait_q[0], &wait_q[1], (MAX_WAIT - 1) * sizeof *wait_q);
				n_wait--;
			}
			wait_q[n_wait].b = b;
			wait_q[n_wait].t = t;
			wait_q[n_wait].src = pw_loop_add_io(pwloop, es.fd, SPA_IO_IN, true, on_fence, b);
			n_wait++;
			n_waited++;
			return;
		}
		close(es.fd);
	}
	frame_ready(b);
}

static void on_process(void *d)
{
	struct pw_buffer *b = NULL, *t;
	while ((t = pw_stream_dequeue_buffer(stream))) {   // keep only the newest frame
		if (b)
			pw_stream_queue_buffer(stream, b);
		b = t;
	}
	if (!b)
		return;
	if (blanked) {
		pw_stream_queue_buffer(stream, b);
		return;
	}
	if (!b->buffer || !b->buffer->n_datas) {
		pw_stream_queue_buffer(stream, b);
		return;
	}
	if (use_dmabuf) {
		present_dmabuf(b);
		return;
	}
	struct spa_data *sd = &b->buffer->datas[0];
	static unsigned frames;
	if (frames++ < 5 || frames % 600 == 0)
		fprintf(stderr, "yupei-present-gnome: frame %u type=%u data=%p size=%u stride=%d flags=0x%x\n",
			frames, sd->type, sd->data, sd->chunk ? sd->chunk->size : 0,
			sd->chunk ? sd->chunk->stride : 0, sd->chunk ? sd->chunk->flags : 0);
	if (sd->data && sd->chunk && sd->chunk->size &&
	    !(sd->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) {
		uint8_t *src = (uint8_t *)sd->data + sd->chunk->offset;
		int stride = sd->chunk->stride ? sd->chunk->stride : (int)info.size.width * 4;
		struct dumb *dst = &scan[front ^ 1];
		uint32_t w = info.size.width < mode.hdisplay ? info.size.width : mode.hdisplay;
		uint32_t h = info.size.height < mode.vdisplay ? info.size.height : mode.vdisplay;
		size_t need = h ? (size_t)(h - 1) * (stride > 0 ? (size_t)stride : 0) + (size_t)w * 4 : 0;
		if (stride <= 0 || (size_t)stride < (size_t)w * 4 ||
		    sd->chunk->offset > sd->maxsize ||
		    need > sd->chunk->size || need > sd->maxsize - sd->chunk->offset) {
			fprintf(stderr, "yupei-present-gnome: invalid PipeWire frame geometry\n");
			pw_stream_queue_buffer(stream, b);
			return;
		}
		struct timespec c0, c1, c2;
		clock_gettime(CLOCK_MONOTONIC, &c0);
		for (uint32_t y = 0; y < h; y++)
			memcpy(dst->map + (size_t)y * dst->pitch, src + (size_t)y * stride, w * 4);
		clock_gettime(CLOCK_MONOTONIC, &c1);
		kms_show(front ^ 1);
		clock_gettime(CLOCK_MONOTONIC, &c2);
		copy_ms += (c1.tv_sec - c0.tv_sec) * 1e3 + (c1.tv_nsec - c0.tv_nsec) / 1e6;
		commit_ms += (c2.tv_sec - c1.tv_sec) * 1e3 + (c2.tv_nsec - c1.tv_nsec) / 1e6;
		count_frame();
	}
	pw_stream_queue_buffer(stream, b);
}

// Frames shown per second, logged every 10 s.
static void count_frame(void)
{
	static unsigned shown;
	static struct timespec t0;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (!t0.tv_sec)
		t0 = now;
	shown++;
	double el = (now.tv_sec - t0.tv_sec) + (now.tv_nsec - t0.tv_nsec) / 1e9;
	if (el >= 10) {
		if (use_dmabuf) {
			fprintf(stderr, "yupei-present-gnome: %.1f fps (zero-copy; %u frames in, %u flips) "
				"gaps <7/7-10/10-14/14-21/21-35/35+ ms: %u/%u/%u/%u/%u/%u, "
				"GPU wait: %u/%u/%u/%u/%u/%u max %.1f ms\n",
				shown / el, n_recv, n_flip,
				gap_hist[0], gap_hist[1], gap_hist[2], gap_hist[3], gap_hist[4], gap_hist[5],
				gpu_hist[0], gpu_hist[1], gpu_hist[2], gpu_hist[3], gpu_hist[4], gpu_hist[5], gpu_max);
			memset(gap_hist, 0, sizeof gap_hist);
			memset(gpu_hist, 0, sizeof gpu_hist);
			gpu_max = 0;
		} else
			fprintf(stderr, "yupei-present-gnome: %.1f fps (copy %.2f ms, commit %.2f ms per frame)\n",
				shown / el, copy_ms / shown, commit_ms / shown);
		copy_ms = commit_ms = 0;
		shown = 0;
		t0 = now;
	}
}

static int was_streaming;

// If the cast is stopped (e.g. "Stop" in GNOME's screen-sharing menu) or the
// stream breaks, exit; the session script restarts us with a new session.
static void on_state_changed(void *d, enum pw_stream_state old, enum pw_stream_state state, const char *err)
{
	fprintf(stderr, "yupei-present-gnome: stream state %s%s%s\n", pw_stream_state_as_string(state),
		err ? ": " : "", err ? err : "");
	if (state == PW_STREAM_STATE_STREAMING)
		was_streaming = 1;
	if (state == PW_STREAM_STATE_ERROR || (was_streaming && state == PW_STREAM_STATE_UNCONNECTED))
		exit(2);
}

static const struct pw_stream_events stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = on_state_changed,
	.param_changed = on_param_changed,
	.process = on_process,
	.add_buffer = on_add_buffer,
	.remove_buffer = on_remove_buffer,
};

// SIGUSR1 (/usr/lib/yupei/screen-toggle, short power-key press): screen off/on.
// Mutter is put into power saving too, so it stops rendering while dark.
static void on_toggle(void *data, int signo)
{
	blanked = !blanked;
	fprintf(stderr, "yupei-present-gnome: screen %s\n", blanked ? "off" : "on");
	g_dbus_connection_call(bus, "org.gnome.Mutter.DisplayConfig", "/org/gnome/Mutter/DisplayConfig",
			       "org.freedesktop.DBus.Properties", "Set",
			       g_variant_new("(ssv)", "org.gnome.Mutter.DisplayConfig", "PowerSaveMode",
					     g_variant_new_int32(blanked ? 3 : 0)),
			       NULL, 0, -1, NULL, NULL, NULL);
	if (blanked) {
		if (!flipping)   // otherwise on_drm_event blanks once the flip lands
			kms_blank();
	} else if (use_dmabuf && on_screen && on_screen->user_data) {
		kms_commit((uint32_t)(uintptr_t)on_screen->user_data, 0);
	} else {
		kms_show(shown_idx);
	}
}

// D-Bus signals (session Closed) are dispatched on GLib's default context,
// while the main thread runs PipeWire's loop.
static void *glib_thread(void *arg)
{
	g_main_loop_run(g_main_loop_new(NULL, FALSE));
	return NULL;
}

int main(int argc, char **argv)
{
	kms_init();
	fprintf(stderr, "yupei-present-gnome: panel mode %s %ux%u@%u\n", mode.name, mode.hdisplay, mode.vdisplay, mode.vrefresh);
	kms_show(0);
	gnome_init();
	// SIGUSR1 is handled by PipeWire's loop (signalfd): block it everywhere.
	sigset_t usr1;
	sigemptyset(&usr1);
	sigaddset(&usr1, SIGUSR1);
	pthread_sigmask(SIG_BLOCK, &usr1, NULL);
	pthread_t th;
	pthread_create(&th, NULL, touch_thread, NULL);
	pthread_t th2, th3;
	pthread_create(&th2, NULL, input_thread, NULL);
	pthread_create(&th3, NULL, glib_thread, NULL);

	pw_init(&argc, &argv);
	struct pw_main_loop *loop = pw_main_loop_new(NULL);
	pwloop = pw_main_loop_get_loop(loop);
	pw_loop_add_signal(pw_main_loop_get_loop(loop), SIGUSR1, on_toggle, NULL);
	struct pw_context *ctx = pw_context_new(pw_main_loop_get_loop(loop), NULL, 0);
	core = pw_context_connect(ctx, NULL, 0);
	if (!core)
		die("pipewire connect");
	// No autoconnect: WirePlumber >= 0.5.19 fails the stream ("no target node
	// available") because target.object would be mutter's node id, not its
	// serial. gnome-session's pw-link loop links gnome-shell:output_1 to
	// yupei-present-gnome:input_1 by port name instead.
	stream = pw_stream_new(core, "yupei-present-gnome",
			       pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
						 PW_KEY_MEDIA_ROLE, "Screen", NULL));
	struct spa_hook hook;
	pw_stream_add_listener(stream, &hook, &stream_events, NULL);

	// First choice: linear DMA-BUFs (scanned out as they are). Fallback:
	// shared memory, copied into dumb buffers. YUPEI_NO_DMABUF=1 forces the copy.
	uint8_t buf[2048];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
	const struct spa_pod *params[2];
	int np = 0;
	for (int dmabuf = getenv("YUPEI_NO_DMABUF") ? 0 : 1; dmabuf >= 0; dmabuf--) {
		struct spa_pod_frame f;
		spa_pod_builder_push_object(&b, &f, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
		spa_pod_builder_add(&b,
			SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
			SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
			SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(3, SPA_VIDEO_FORMAT_BGRx,
								       SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA),
			SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&SPA_RECTANGLE(mode.hdisplay, mode.vdisplay)),
			SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(0, 1),
										  &SPA_FRACTION(0, 1),
										  &SPA_FRACTION(1000, 1)),
			// mutter skips any frame that comes sooner than 1/maxFramerate
			// after the previous one; at maxFramerate = refresh rate, normal
			// jitter dropped ~1 frame in 5 (113 of 144 fps). Ask for no limit:
			// flips are paced by the panel's vblank and only the newest frame
			// is kept (present_dmabuf).
			SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(1000, 1),
										     &SPA_FRACTION(1, 1),
										     &SPA_FRACTION(1000, 1)),
			0);
		if (dmabuf) {
			spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
			spa_pod_builder_long(&b, DRM_FORMAT_MOD_LINEAR);
		}
		params[np++] = spa_pod_builder_pop(&b, &f);
	}
	pw_loop_add_io(pw_main_loop_get_loop(loop), drm, SPA_IO_IN, false, on_drm_event, NULL);
	if (pw_stream_connect(stream, PW_DIRECTION_INPUT, PW_ID_ANY,
			      PW_STREAM_FLAG_MAP_BUFFERS, params, np) < 0)
		die("pw_stream_connect");
	pw_main_loop_run(loop);
	return 0;
}
