/*
 * LD_PRELOAD shim for Xorg's modesetting driver on msm_drm (Xiaomi Pad 8).
 * Loaded by the /usr/bin/Xorg wrapper (rootfs overlay).
 *
 * 1. Connector properties. modesetting only builds RandR atoms for RANGE and
 *    ENUM connector properties, yet keeps every non-blob property in its
 *    list. msm_drm connectors also carry extended-type (OBJECT /
 *    SIGNED_RANGE) and BITMASK properties; their atoms pointer stays NULL and
 *    drmmode_output_set_property dereferences it during xf86RandR12Init:
 *    Xorg segfaults at startup. Mark those properties as blobs: modesetting
 *    then skips them.
 *
 * 2. Split scanout. The 3200x2136 dual-DSI + DSC panel is driven by two
 *    layer mixers, one plane per half (max 2560 px per plane). modesetting's
 *    legacy drmModeSetCrtc puts one full-width plane on the CRTC and the
 *    kernel refuses it ("failed to set mode: Invalid argument"). For msm_drm
 *    modes wider than 2560 px, do the modeset and every page flip as an
 *    atomic commit with the left half of the framebuffer on one plane and
 *    the right half on a second plane (the same as mutter patch 0001 and
 *    yupei-present-gnome). YUPEI_XORG_SPLIT=0 turns this off.
 *
 * 3. Asynchronous DIRTYFB. modesetting calls drmModeDirtyFB after every
 *    damage to the front buffer; on msm_drm that is a synchronous atomic
 *    commit that blocks the X server until the next vblank (~20 fps, laggy
 *    input). It cannot be dropped either: the SDE shows new pixels only
 *    after a commit (without it the screen updated about every 10 s). So
 *    return at once and let a worker thread commit the front buffer again
 *    on both planes, at most one commit per refresh, merging all damage that
 *    arrives meanwhile. YUPEI_XORG_DIRTYFB=sync keeps the original call.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <pthread.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define MAX_MIXER_WIDTH 2560
#define MAX_CRTCS 8

static drmModePropertyPtr (*real_get_property)(int, uint32_t);
static int (*real_set_crtc)(int, uint32_t, uint32_t, uint32_t, uint32_t,
                            uint32_t *, int, drmModeModeInfoPtr);
static int (*real_page_flip)(int, uint32_t, uint32_t, uint32_t, void *);
static int (*real_page_flip_target)(int, uint32_t, uint32_t, uint32_t, void *, uint32_t);

static void init_syms(void)
{
    if (real_get_property)
        return;
    real_get_property = dlsym(RTLD_NEXT, "drmModeGetProperty");
    real_set_crtc = dlsym(RTLD_NEXT, "drmModeSetCrtc");
    real_page_flip = dlsym(RTLD_NEXT, "drmModePageFlip");
    real_page_flip_target = dlsym(RTLD_NEXT, "drmModePageFlipTarget");
}

static int is_msm(int fd);

/* Standard DRM property names: everything else on msm_drm is SDE/Xiaomi
 * vendor state (RETIRE_FENCE, sde_drm_roi_v1, mi_emv_info: user pointers;
 * LP: panel low-power mode; ...) that modesetting would write back as RandR
 * output properties. */
static const char *const standard_props[] = {
    "EDID", "DPMS", "link-status", "non-desktop", "TILE", "CRTC_ID", "FB_ID",
    "type", "IN_FORMATS", "SRC_X", "SRC_Y", "SRC_W", "SRC_H", "CRTC_X",
    "CRTC_Y", "CRTC_W", "CRTC_H", "MODE_ID", "ACTIVE", "rotation", "zpos",
    "VRR_ENABLED", "vrr_capable", "max bpc", "Broadcast RGB", "scaling mode",
    "content type", "Colorspace", "GAMMA_LUT", "GAMMA_LUT_SIZE", "DEGAMMA_LUT",
    "DEGAMMA_LUT_SIZE", "CTM", "IN_FENCE_FD", "OUT_FENCE_PTR", "alpha",
    "pixel blend mode", "COLOR_ENCODING", "COLOR_RANGE", "panel orientation",
    "PATH", "HDR_OUTPUT_METADATA", "Content Protection", NULL,
};

drmModePropertyPtr drmModeGetProperty(int fd, uint32_t id)
{
    drmModePropertyPtr p;
    int std = 0;

    init_syms();
    p = real_get_property(fd, id);
    if (!p)
        return p;
    if (!(p->flags & (DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ENUM | DRM_MODE_PROP_BLOB)))
        p->flags |= DRM_MODE_PROP_BLOB;
    if (is_msm(fd)) {
        for (int i = 0; standard_props[i] && !std; i++)
            std = !strcmp(p->name, standard_props[i]);
        if (!std) {
            p->flags &= ~(DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ENUM | DRM_MODE_PROP_BITMASK);
            p->flags |= DRM_MODE_PROP_BLOB;
        }
    }
    return p;
}

/* ---- split scanout ---- */

struct split {
    uint32_t crtc;
    uint32_t planes[2];
    uint32_t x, y, w, h;   /* source origin in the fb, mode size */
    uint32_t fb;           /* framebuffer on screen */
    int on;
};
static struct split splits[MAX_CRTCS];

static int is_msm(int fd)
{
    static int cached = -1;
    drmVersionPtr v;

    if (cached >= 0)
        return cached;
    if (getenv("YUPEI_XORG_SPLIT") && !strcmp(getenv("YUPEI_XORG_SPLIT"), "0"))
        return cached = 0;
    v = drmGetVersion(fd);
    cached = v && v->name && !strcmp(v->name, "msm_drm");
    drmFreeVersion(v);
    if (cached) {
        /* The kernel refuses atomic to any process whose name starts with
         * 'X' ("broken atomic modeset userspace detected"): borrow another
         * name for the call. */
        char comm[17] = "";
        prctl(PR_GET_NAME, comm);
        prctl(PR_SET_NAME, "yupei-xorg");
        if (drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1))
            fprintf(stderr, "yupei-xorg-split: no atomic: %s\n", strerror(errno)), cached = 0;
        prctl(PR_SET_NAME, comm);
    }
    return cached;
}

/* Property id of name on an object (0 if missing). Uses the real getter, so
 * property flags are not touched here. */
static struct { uint32_t obj; const char *name; uint32_t id; } prop_cache[128];
static pthread_mutex_t prop_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t prop_id_uncached(int fd, uint32_t obj, uint32_t type, const char *name);

/* Cached: property ids never change; names are string literals. */
static uint32_t prop_id(int fd, uint32_t obj, uint32_t type, const char *name)
{
    uint32_t id = 0;
    int i;

    pthread_mutex_lock(&prop_lock);
    for (i = 0; i < 128 && prop_cache[i].obj; i++)
        if (prop_cache[i].obj == obj && prop_cache[i].name == name) {
            id = prop_cache[i].id;
            break;
        }
    pthread_mutex_unlock(&prop_lock);
    if (id)
        return id;
    id = prop_id_uncached(fd, obj, type, name);
    pthread_mutex_lock(&prop_lock);
    for (i = 0; i < 128; i++)
        if (!prop_cache[i].obj) {
            prop_cache[i].obj = obj;
            prop_cache[i].name = name;
            prop_cache[i].id = id;
            break;
        }
    pthread_mutex_unlock(&prop_lock);
    return id;
}

static uint32_t prop_id_uncached(int fd, uint32_t obj, uint32_t type, const char *name)
{
    drmModeObjectPropertiesPtr props = drmModeObjectGetProperties(fd, obj, type);
    uint32_t id = 0;

    for (uint32_t i = 0; props && i < props->count_props && !id; i++) {
        drmModePropertyPtr p = real_get_property(fd, props->props[i]);
        if (p && !strcmp(p->name, name))
            id = p->prop_id;
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return id;
}

static int add(drmModeAtomicReqPtr req, int fd, uint32_t obj, uint32_t type,
               const char *name, uint64_t val)
{
    uint32_t id = prop_id(fd, obj, type, name);

    if (!id) {
        fprintf(stderr, "yupei-xorg-split: object %u has no %s\n", obj, name);
        return -1;
    }
    return drmModeAtomicAddProperty(req, obj, id, val) < 0 ? -1 : 0;
}

static struct split *find_split(int fd, uint32_t crtc, int create)
{
    drmModeResPtr res;
    drmModePlaneResPtr pr;
    int idx = -1, np = 0;
    struct split *s = NULL;

    for (int i = 0; i < MAX_CRTCS; i++)
        if (splits[i].crtc == crtc)
            return &splits[i];
    if (!create)
        return NULL;
    for (int i = 0; i < MAX_CRTCS && !s; i++)
        if (!splits[i].crtc)
            s = &splits[i];
    if (!s)
        return NULL;

    res = drmModeGetResources(fd);
    for (int i = 0; res && i < res->count_crtcs; i++)
        if (res->crtcs[i] == crtc)
            idx = i;
    drmModeFreeResources(res);
    if (idx < 0)
        return NULL;

    /* Two planes usable on this CRTC: the primary first, then an overlay. */
    pr = drmModeGetPlaneResources(fd);
    uint32_t primary = 0, overlay = 0, other = 0;
    uint32_t type_prop;
    for (uint32_t i = 0; pr && i < pr->count_planes; i++) {
        drmModePlanePtr p = drmModeGetPlane(fd, pr->planes[i]);
        if (p && (p->possible_crtcs & (1u << idx))) {
            drmModeObjectPropertiesPtr op = drmModeObjectGetProperties(fd, p->plane_id, DRM_MODE_OBJECT_PLANE);
            uint64_t type = DRM_PLANE_TYPE_OVERLAY;
            type_prop = 0;
            for (uint32_t k = 0; op && k < op->count_props; k++) {
                drmModePropertyPtr pp = real_get_property(fd, op->props[k]);
                if (pp && !strcmp(pp->name, "type"))
                    type = op->prop_values[k], type_prop = 1;
                drmModeFreeProperty(pp);
            }
            drmModeFreeObjectProperties(op);
            if (type_prop && type == DRM_PLANE_TYPE_PRIMARY && !primary)
                primary = p->plane_id;
            else if (type == DRM_PLANE_TYPE_OVERLAY && !overlay)
                overlay = p->plane_id;
            else if (type != DRM_PLANE_TYPE_CURSOR && !other)
                other = p->plane_id;
        }
        drmModeFreePlane(p);
    }
    drmModeFreePlaneResources(pr);
    if (primary)
        s->planes[np++] = primary;
    if (overlay)
        s->planes[np++] = overlay;
    if (np < 2 && other)
        s->planes[np++] = other;
    if (np < 2) {
        fprintf(stderr, "yupei-xorg-split: CRTC %u: no second plane\n", crtc);
        return NULL;
    }
    s->crtc = crtc;
    fprintf(stderr, "yupei-xorg-split: CRTC %u uses planes %u + %u\n", crtc, s->planes[0], s->planes[1]);
    return s;
}

static void add_planes(drmModeAtomicReqPtr req, int fd, struct split *s, uint32_t fb, int full, int *err)
{
    uint32_t half = s->w / 2;

    for (int i = 0; i < 2; i++) {
        uint32_t p = s->planes[i], t = DRM_MODE_OBJECT_PLANE;
        uint32_t w = i ? s->w - half : half;
        *err |= add(req, fd, p, t, "FB_ID", fb);
        if (!full)
            continue;
        *err |= add(req, fd, p, t, "CRTC_ID", s->crtc);
        *err |= add(req, fd, p, t, "SRC_X", (uint64_t)(s->x + i * half) << 16);
        *err |= add(req, fd, p, t, "SRC_Y", (uint64_t)s->y << 16);
        *err |= add(req, fd, p, t, "SRC_W", (uint64_t)w << 16);
        *err |= add(req, fd, p, t, "SRC_H", (uint64_t)s->h << 16);
        *err |= add(req, fd, p, t, "CRTC_X", i * half);
        *err |= add(req, fd, p, t, "CRTC_Y", 0);
        *err |= add(req, fd, p, t, "CRTC_W", w);
        *err |= add(req, fd, p, t, "CRTC_H", s->h);
    }
}

int drmModeSetCrtc(int fd, uint32_t crtc, uint32_t fb, uint32_t x, uint32_t y,
                   uint32_t *connectors, int count, drmModeModeInfoPtr mode)
{
    struct split *s;
    drmModeAtomicReqPtr req;
    uint32_t blob = 0;
    int err = 0, r;

    init_syms();
    if (!is_msm(fd))
        return real_set_crtc(fd, crtc, fb, x, y, connectors, count, mode);

    if (!fb || !mode) {
        /* Off: detach our planes and deactivate (MODE_ID kept, like DPMS). */
        s = find_split(fd, crtc, 0);
        if (!s || !s->on)
            return real_set_crtc(fd, crtc, fb, x, y, connectors, count, mode);
        req = drmModeAtomicAlloc();
        for (int i = 0; i < 2; i++) {
            err |= add(req, fd, s->planes[i], DRM_MODE_OBJECT_PLANE, "FB_ID", 0);
            err |= add(req, fd, s->planes[i], DRM_MODE_OBJECT_PLANE, "CRTC_ID", 0);
        }
        err |= add(req, fd, crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", 0);
        r = err ? -EINVAL : drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
        drmModeAtomicFree(req);
        s->on = 0;
        return r;
    }
    if (mode->hdisplay <= MAX_MIXER_WIDTH || !(s = find_split(fd, crtc, 1)))
        return real_set_crtc(fd, crtc, fb, x, y, connectors, count, mode);

    s->x = x;
    s->y = y;
    s->w = mode->hdisplay;
    s->h = mode->vdisplay;
    if (drmModeCreatePropertyBlob(fd, mode, sizeof(*mode), &blob))
        return -errno;
    req = drmModeAtomicAlloc();
    for (int i = 0; i < count; i++)
        err |= add(req, fd, connectors[i], DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", crtc);
    err |= add(req, fd, crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", blob);
    err |= add(req, fd, crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", 1);
    add_planes(req, fd, s, fb, 1, &err);
    r = err ? -EINVAL : drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
    if (r)
        fprintf(stderr, "yupei-xorg-split: modeset %ux%u on CRTC %u failed: %s\n",
                s->w, s->h, crtc, strerror(errno));
    else
        s->on = 1, s->fb = fb;
    drmModeAtomicFree(req);
    drmModeDestroyPropertyBlob(fd, blob);
    return r;
}

static int split_flip(int fd, struct split *s, uint32_t fb, uint32_t flags, void *data)
{
    drmModeAtomicReqPtr req = drmModeAtomicAlloc();
    uint32_t aflags = DRM_MODE_ATOMIC_NONBLOCK;
    int err = 0, r;

    if (flags & DRM_MODE_PAGE_FLIP_EVENT)
        aflags |= DRM_MODE_PAGE_FLIP_EVENT;
    add_planes(req, fd, s, fb, 0, &err);
    r = err ? -EINVAL : drmModeAtomicCommit(fd, req, aflags, data);
    drmModeAtomicFree(req);
    if (!r)
        s->fb = fb;
    return r;
}

int drmModePageFlip(int fd, uint32_t crtc, uint32_t fb, uint32_t flags, void *data)
{
    struct split *s;

    init_syms();
    if (is_msm(fd) && (s = find_split(fd, crtc, 0)) && s->on)
        return split_flip(fd, s, fb, flags, data);
    return real_page_flip(fd, crtc, fb, flags, data);
}

int drmModePageFlipTarget(int fd, uint32_t crtc, uint32_t fb, uint32_t flags,
                          void *data, uint32_t target)
{
    struct split *s;

    init_syms();
    if (is_msm(fd) && (s = find_split(fd, crtc, 0)) && s->on)
        return split_flip(fd, s, fb, flags & ~(DRM_MODE_PAGE_FLIP_TARGET), data);
    return real_page_flip_target(fd, crtc, fb, flags, data, target);
}

/* ---- asynchronous DIRTYFB ---- */

static pthread_mutex_t dirty_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t dirty_cond = PTHREAD_COND_INITIALIZER;
static int dirty_fd = -1;
static uint32_t dirty_fb;
static int dirty_pending, dirty_thread_up;

static void *dirty_worker(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "yupei-dirtyfb");
    pthread_mutex_lock(&dirty_lock);
    for (;;) {
        while (!dirty_pending)
            pthread_cond_wait(&dirty_cond, &dirty_lock);
        int fd = dirty_fd;
        uint32_t fb = dirty_fb;
        dirty_pending = 0;
        pthread_mutex_unlock(&dirty_lock);

        /* Re-commit the front buffer on every split CRTC that shows it;
         * blocking, so this paces itself to one commit per refresh. */
        for (int i = 0; i < MAX_CRTCS; i++) {
            struct split *s = &splits[i];
            if (!s->crtc || !s->on || s->fb != fb)
                continue;
            drmModeAtomicReqPtr req = drmModeAtomicAlloc();
            int err = 0;
            add_planes(req, fd, s, fb, 0, &err);
            if (!err && drmModeAtomicCommit(fd, req, 0, NULL) && errno == EBUSY) {
                /* A flip or modeset from the X thread is in flight: retry. */
                pthread_mutex_lock(&dirty_lock);
                dirty_pending = 1;
                pthread_mutex_unlock(&dirty_lock);
            }
            drmModeAtomicFree(req);
        }
        pthread_mutex_lock(&dirty_lock);
    }
    return NULL;
}

int drmModeDirtyFB(int fd, uint32_t fb, drmModeClipPtr clips, uint32_t num)
{
    static int (*real_dirty)(int, uint32_t, drmModeClipPtr, uint32_t);
    const char *mode = getenv("YUPEI_XORG_DIRTYFB");
    int split_fb = 0;

    if (!real_dirty)
        real_dirty = dlsym(RTLD_NEXT, "drmModeDirtyFB");
    if (!is_msm(fd) || (mode && !strcmp(mode, "sync")))
        return real_dirty(fd, fb, clips, num);
    for (int i = 0; i < MAX_CRTCS; i++)
        if (splits[i].crtc && splits[i].on && splits[i].fb == fb)
            split_fb = 1;
    if (!split_fb)   /* not ours (e.g. an external display): original path */
        return real_dirty(fd, fb, clips, num);

    pthread_mutex_lock(&dirty_lock);
    if (!dirty_thread_up) {
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        dirty_thread_up = !pthread_create(&t, &at, dirty_worker, NULL);
        pthread_attr_destroy(&at);
    }
    dirty_fd = fd;
    dirty_fb = fb;
    dirty_pending = 1;
    pthread_cond_signal(&dirty_cond);
    pthread_mutex_unlock(&dirty_lock);
    if (!dirty_thread_up)
        return real_dirty(fd, fb, clips, num);
    return 0;
}
