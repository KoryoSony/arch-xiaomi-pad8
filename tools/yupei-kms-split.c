/*
 * LD_PRELOAD shim: split scanout for Wayland compositors (niri / smithay) on
 * msm_drm, Xiaomi Pad 8.
 *
 * The 3200x2136 dual-DSI + DSC panel is driven by two layer mixers; one plane
 * may be at most 2560 px wide, so a full-width primary plane is refused
 * (EINVAL). mutter has patch 0001 for this; compositors that talk to the
 * kernel with raw ioctls (smithay's drm crate) get it here instead:
 *
 *  - DRM_IOCTL_MODE_ATOMIC: any plane whose destination is wider than
 *    2560 px is cut in two. The plane keeps the left half; a companion
 *    overlay plane on the same CRTC shows the right half of the same
 *    framebuffer. Commits that only change FB_ID (page flips) are mirrored
 *    onto the companion; disabling the plane disables the companion.
 *  - DRM_IOCTL_MODE_GETPLANERESOURCES: companion planes are hidden from the
 *    compositor so it never uses them for anything else.
 *
 * Only DRM devices whose driver is msm_drm are touched. YUPEI_KMS_SPLIT=0
 * turns it off. Built by tools/build-tools.sh into /usr/lib/yupei/kms-split.so
 * and preloaded for niri.service (user drop-in).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>

#define MAX_MIXER_WIDTH 2560
/* Values of the plane "type" enum (uapi has no names for them). */
#ifndef DRM_PLANE_TYPE_OVERLAY
#define DRM_PLANE_TYPE_OVERLAY 0
#define DRM_PLANE_TYPE_PRIMARY 1
#define DRM_PLANE_TYPE_CURSOR 2
#endif
#define MAX_PLANES 64
#define MAX_CRTCS 8

static int (*real_ioctl)(int, unsigned long, ...);
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

enum { P_FB, P_CRTC, P_SX, P_SY, P_SW, P_SH, P_CX, P_CY, P_CW, P_CH, P_N };
static const char *const pnames[P_N] = {
    "FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H",
    "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H",
};

struct plane {
    uint32_t id;
    uint32_t possible;      /* possible_crtcs */
    int type;               /* DRM_PLANE_TYPE_* */
    uint32_t prop[P_N];     /* property ids */
    uint64_t val[P_N];      /* last committed values (as the compositor sees them) */
    int companion_of;       /* index of the plane this one serves, -1 */
    int split;              /* this plane is currently split */
};

static struct {
    int ready, msm;
    dev_t rdev;
    uint32_t crtcs[MAX_CRTCS];
    int ncrtcs;
    struct plane planes[MAX_PLANES];
    int nplanes;
    int companion[MAX_CRTCS];   /* companion plane index per CRTC index */
} st;

#define U64(p) ((uint64_t)(uintptr_t)(p))

static int rio(int fd, unsigned long req, void *arg)
{
    int r;
    do r = real_ioctl(fd, req, arg); while (r < 0 && (errno == EINTR || errno == EAGAIN));
    return r;
}

static uint32_t find_prop(int fd, uint32_t obj, uint32_t type, const char *name, uint64_t *val)
{
    struct drm_mode_obj_get_properties gp = { .obj_id = obj, .obj_type = type };
    if (rio(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp) || !gp.count_props)
        return 0;
    uint32_t ids[gp.count_props];
    uint64_t vals[gp.count_props];
    gp.props_ptr = U64(ids);
    gp.prop_values_ptr = U64(vals);
    if (rio(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp))
        return 0;
    for (uint32_t i = 0; i < gp.count_props; i++) {
        struct drm_mode_get_property p = { .prop_id = ids[i] };
        if (rio(fd, DRM_IOCTL_MODE_GETPROPERTY, &p))
            continue;
        if (!strcmp(p.name, name)) {
            if (val)
                *val = vals[i];
            return ids[i];
        }
    }
    return 0;
}

/* Is fd an msm_drm device? Discover CRTCs, planes and companions once. */
static int setup(int fd)
{
    struct stat sb;

    if (fstat(fd, &sb) || !S_ISCHR(sb.st_mode) || major(sb.st_rdev) != 226)
        return 0;
    if (st.ready)
        return st.msm && sb.st_rdev == st.rdev;

    st.ready = 1;
    const char *off = getenv("YUPEI_KMS_SPLIT");
    if (off && !strcmp(off, "0"))
        return 0;
    char name[32] = "";
    struct drm_version v = { .name_len = sizeof name - 1, .name = name };
    if (rio(fd, DRM_IOCTL_VERSION, &v) || strcmp(name, "msm_drm"))
        return 0;

    /* Universal planes, so primary and overlay planes are all listed. */
    struct drm_set_client_cap cap = { DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1 };
    rio(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap);

    struct drm_mode_card_res res = {0};
    if (rio(fd, DRM_IOCTL_MODE_GETRESOURCES, &res))
        return 0;
    uint32_t crtcs[res.count_crtcs + 1];
    struct drm_mode_card_res res2 = { .count_crtcs = res.count_crtcs, .crtc_id_ptr = U64(crtcs) };
    if (rio(fd, DRM_IOCTL_MODE_GETRESOURCES, &res2))
        return 0;
    st.ncrtcs = res2.count_crtcs < MAX_CRTCS ? res2.count_crtcs : MAX_CRTCS;
    memcpy(st.crtcs, crtcs, st.ncrtcs * sizeof *crtcs);

    struct drm_mode_get_plane_res pr = {0};
    if (rio(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr))
        return 0;
    uint32_t pids[pr.count_planes + 1];
    pr.plane_id_ptr = U64(pids);
    if (rio(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr))
        return 0;
    for (uint32_t i = 0; i < pr.count_planes && st.nplanes < MAX_PLANES; i++) {
        struct drm_mode_get_plane gp = { .plane_id = pids[i] };
        if (rio(fd, DRM_IOCTL_MODE_GETPLANE, &gp))
            continue;
        struct plane *p = &st.planes[st.nplanes];
        uint64_t type = DRM_PLANE_TYPE_OVERLAY;
        p->id = pids[i];
        p->possible = gp.possible_crtcs;
        p->companion_of = -1;
        if (!find_prop(fd, p->id, DRM_MODE_OBJECT_PLANE, "type", &type))
            type = DRM_PLANE_TYPE_OVERLAY;
        p->type = (int)type;
        int ok = 1;
        for (int k = 0; k < P_N; k++)
            ok &= !!(p->prop[k] = find_prop(fd, p->id, DRM_MODE_OBJECT_PLANE, pnames[k], NULL));
        if (ok)
            st.nplanes++;
    }

    /* One companion overlay per CRTC; distinct planes. */
    for (int c = 0; c < st.ncrtcs; c++) {
        st.companion[c] = -1;
        for (int i = 0; i < st.nplanes; i++) {
            struct plane *p = &st.planes[i];
            if (p->type == DRM_PLANE_TYPE_OVERLAY && (p->possible & (1u << c)) && p->companion_of < 0) {
                int used = 0;
                for (int d = 0; d < c; d++)
                    used |= st.companion[d] == i;
                if (used)
                    continue;
                st.companion[c] = i;
                p->companion_of = -2;   /* reserved; set per commit */
                break;
            }
        }
    }
    st.rdev = sb.st_rdev;
    st.msm = 1;
    fprintf(stderr, "yupei-kms-split: msm_drm, %d planes, %d CRTCs\n", st.nplanes, st.ncrtcs);
    return 1;
}

static int plane_index(uint32_t id)
{
    for (int i = 0; i < st.nplanes; i++)
        if (st.planes[i].id == id)
            return i;
    return -1;
}

static int crtc_index(uint32_t id)
{
    for (int c = 0; c < st.ncrtcs; c++)
        if (st.crtcs[c] == id)
            return c;
    return -1;
}

static int is_hidden(uint32_t id)
{
    int i = plane_index(id);
    return i >= 0 && st.planes[i].companion_of != -1;
}

/* ---- GETPLANERESOURCES: hide companions ---- */

static int do_getplaneres(int fd, struct drm_mode_get_plane_res *u)
{
    uint32_t want = u->count_planes;
    uint32_t all[MAX_PLANES * 2];
    struct drm_mode_get_plane_res pr = { .count_planes = MAX_PLANES * 2, .plane_id_ptr = U64(all) };
    int r = rio(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr);
    if (r)
        return r;
    uint32_t out[MAX_PLANES * 2], n = 0;
    for (uint32_t i = 0; i < pr.count_planes && i < MAX_PLANES * 2; i++)
        if (!is_hidden(all[i]))
            out[n++] = all[i];
    if (u->plane_id_ptr && want) {
        if (want < n) {
            errno = EFAULT;   /* the kernel would report the new size; keep it simple */
            u->count_planes = n;
            return 0;
        }
        memcpy((void *)(uintptr_t)u->plane_id_ptr, out, n * sizeof *out);
    }
    u->count_planes = n;
    return 0;
}

/* ---- ATOMIC: split wide planes ---- */

struct obj { uint32_t id; uint32_t n; uint32_t props[48]; uint64_t vals[48]; };

static int do_atomic(int fd, struct drm_mode_atomic *a)
{
    uint32_t *objs = (uint32_t *)(uintptr_t)a->objs_ptr;
    uint32_t *counts = (uint32_t *)(uintptr_t)a->count_props_ptr;
    uint32_t *props = (uint32_t *)(uintptr_t)a->props_ptr;
    uint64_t *vals = (uint64_t *)(uintptr_t)a->prop_values_ptr;
    uint32_t nobj = a->count_objs;
    int test = !!(a->flags & DRM_MODE_ATOMIC_TEST_ONLY);

    /* Copy into editable objects (plus room for companions). */
    struct obj *o = calloc(nobj + MAX_CRTCS, sizeof *o);
    if (!o)
        return rio(fd, DRM_IOCTL_MODE_ATOMIC, a);
    uint32_t no = 0, k = 0;
    for (uint32_t i = 0; i < nobj; i++) {
        o[no].id = objs[i];
        for (uint32_t j = 0; j < counts[i]; j++, k++)
            if (o[no].n < 48) {
                o[no].props[o[no].n] = props[k];
                o[no].vals[o[no].n++] = vals[k];
            }
        no++;
    }

    /* Per plane in the commit: its state after this commit. */
    uint64_t newval[MAX_PLANES][P_N];
    int touched[MAX_PLANES] = {0};
    for (int i = 0; i < st.nplanes; i++)
        memcpy(newval[i], st.planes[i].val, sizeof newval[i]);
    for (uint32_t i = 0; i < no; i++) {
        int pi = plane_index(o[i].id);
        if (pi < 0)
            continue;
        touched[pi] = 1;
        for (uint32_t j = 0; j < o[i].n; j++)
            for (int q = 0; q < P_N; q++)
                if (o[i].props[j] == st.planes[pi].prop[q])
                    newval[pi][q] = o[i].vals[j];
    }

    int split_now[MAX_PLANES] = {0};
    for (int pi = 0; pi < st.nplanes; pi++) {
        if (!touched[pi])
            continue;
        uint64_t *nv = newval[pi];
        int c = crtc_index((uint32_t)nv[P_CRTC]);
        int comp = c >= 0 ? st.companion[c] : -1;
        int wide = nv[P_FB] && c >= 0 && nv[P_CW] > MAX_MIXER_WIDTH && comp >= 0;
        uint64_t half_d = nv[P_CW] / 2;
        uint64_t half_s = ((nv[P_SW] >> 16) * half_d / (nv[P_CW] ? nv[P_CW] : 1)) << 16;

        /* Find this plane's object in the commit. */
        struct obj *po = NULL;
        for (uint32_t i = 0; i < no; i++)
            if (o[i].id == st.planes[pi].id)
                po = &o[i];

        if (wide) {
            split_now[pi] = 1;
            /* Left half on the plane itself: write all geometry. */
            uint64_t left[P_N];
            memcpy(left, nv, sizeof left);
            left[P_SW] = half_s;
            left[P_CW] = half_d;
            for (int q = 0; q < P_N; q++) {
                uint32_t j;
                for (j = 0; j < po->n; j++)
                    if (po->props[j] == st.planes[pi].prop[q])
                        break;
                if (j == po->n && po->n < 48)
                    po->props[po->n++] = st.planes[pi].prop[q];
                po->vals[j] = left[q];
            }
            /* Right half on the companion. */
            struct plane *cp = &st.planes[comp];
            struct obj *co = &o[no++];
            co->id = cp->id;
            uint64_t right[P_N];
            memcpy(right, nv, sizeof right);
            right[P_SX] = nv[P_SX] + half_s;
            right[P_SW] = nv[P_SW] - half_s;
            right[P_CX] = nv[P_CX] + half_d;
            right[P_CW] = nv[P_CW] - half_d;
            for (int q = 0; q < P_N; q++) {
                co->props[co->n] = cp->prop[q];
                co->vals[co->n++] = right[q];
            }
            if (!test)
                cp->companion_of = pi;
        } else if (st.planes[pi].split && comp >= 0) {
            /* Was split, now narrow or off: switch the companion off. */
            struct plane *cp = &st.planes[comp];
            struct obj *co = &o[no++];
            co->id = cp->id;
            co->props[co->n] = cp->prop[P_FB]; co->vals[co->n++] = 0;
            co->props[co->n] = cp->prop[P_CRTC]; co->vals[co->n++] = 0;
        }
    }

    /* Flatten and commit. */
    uint32_t tot = 0;
    for (uint32_t i = 0; i < no; i++)
        tot += o[i].n;
    uint32_t *nobjs = malloc(no * sizeof *nobjs), *ncounts = malloc(no * sizeof *ncounts);
    uint32_t *nprops = malloc((tot + 1) * sizeof *nprops);
    uint64_t *nvals = malloc((tot + 1) * sizeof *nvals);
    k = 0;
    for (uint32_t i = 0; i < no; i++) {
        nobjs[i] = o[i].id;
        ncounts[i] = o[i].n;
        for (uint32_t j = 0; j < o[i].n; j++, k++) {
            nprops[k] = o[i].props[j];
            nvals[k] = o[i].vals[j];
        }
    }
    struct drm_mode_atomic na = *a;
    na.count_objs = no;
    na.objs_ptr = U64(nobjs);
    na.count_props_ptr = U64(ncounts);
    na.props_ptr = U64(nprops);
    na.prop_values_ptr = U64(nvals);
    int r = rio(fd, DRM_IOCTL_MODE_ATOMIC, &na);
    int saved = errno;

    if (!r && !test)
        for (int pi = 0; pi < st.nplanes; pi++)
            if (touched[pi]) {
                memcpy(st.planes[pi].val, newval[pi], sizeof newval[pi]);
                st.planes[pi].split = split_now[pi];
            }
    free(nobjs); free(ncounts); free(nprops); free(nvals); free(o);
    errno = saved;
    return r;
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    if (!real_ioctl)
        real_ioctl = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT, "ioctl");
    if (req != DRM_IOCTL_MODE_ATOMIC && req != DRM_IOCTL_MODE_GETPLANERESOURCES)
        return real_ioctl(fd, req, arg);

    pthread_mutex_lock(&lock);
    int r;
    if (!setup(fd))
        r = real_ioctl(fd, req, arg);
    else if (req == DRM_IOCTL_MODE_ATOMIC)
        r = do_atomic(fd, arg);
    else
        r = do_getplaneres(fd, arg);
    pthread_mutex_unlock(&lock);
    return r;
}
