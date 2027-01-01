#pragma once
/* The angle between screen and keyboard from their two tilt sensors.
 * Tablet (ssccli, m/s2): x points away from the hinge, z out of the screen. Keyboard (4096 = 1 g): -x away from the hinge, -z out of
 * the keys. Closed 0, a laptop's usual opening 120 (measured 2026-12-30: 116 to 129 in every position of the open tablet).
 * Gravity along the hinge says nothing about the angle: the answer is then "unclear" and the cover stays as it was. */
#include "common.h"
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
struct keyboard {
    bool attached, known;
    int x, y, z;
    double at; /* CLOCK_MONOTONIC, s */
};
enum hinge { H_CLOSED, H_OPEN, H_UNCLEAR, H_NONE };
#define OPEN_FROM 30.0 /* degrees */
#define NEEDED 3       /* readings one after the other that have to say the same */

static bool hinge_angle(double tx, double ty, double tz, const struct keyboard *k, double *deg) {
    double g = 9.81, u = 4096, tp = hypot(tx, tz) / g, kp = hypot(k->x, k->z) / u;
    double tl = hypot(hypot(tx, ty), tz) / g, kl = hypot(hypot(k->x, k->y), k->z) / u;
    if (tp < .35 || kp < .35 || tl > 1.5 || kl > 1.5) /* along the hinge, or a knock */
        return false;
    double a = (atan2(tz, tx) + atan2(-k->z, -k->x)) * 180 / M_PI;
    *deg = a - 360 * floor((a + 180) / 360);
    return true;
}

static void parse_line(struct keyboard *k, char *line, double at) {
    const char prefix[] = "_16byte_ -> [[[223138806406";
    for (char *p = line; (p = strstr(p, prefix));) {
        p += strlen(prefix);
        if (strspn(p, "0123456789ABCDEF") < 12)
            continue;
        unsigned b[6];
        sscanf(p, "%2x%2x%2x%2x%2x%2x", b, b + 1, b + 2, b + 3, b + 4, b + 5);
        k->x = (int16_t)(b[0] | b[1] << 8);
        k->y = (int16_t)(b[2] | b[3] << 8);
        k->z = (int16_t)(b[4] | b[5] << 8);
        k->known = true;
        k->at = at;
        return;
    }
    const char state[] = "KeyboardState=[";
    for (char *p = line; (p = strstr(p, state));) {
        p += strlen(state);
        if (*p >= '0' && *p <= '9' && p[1] == ']') {
            k->attached = *p == '1';
            return;
        }
    }
}

/* The keyboard driver tells its state only in the kernel log. The log stays open and only what is new is read: this runs every 2 s
 * while the cover is closed, and `dmesg` each time cost 6 % of a core. What was read once is remembered, also when the log forgets it. */
static bool keyboard(struct keyboard *out) {
    static struct keyboard k = {.attached = true};
    static int fd = -1;
    char rec[8192];
    if (fd < 0 && (fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0)
        return false;
    for (;;) {
        ssize_t n = read(fd, rec, sizeof rec - 1);
        if (n > 0) {
            unsigned long long us = 0;
            rec[n] = 0;
            sscanf(rec, "%*u,%*u,%llu", &us);
            parse_line(&k, rec, us * 1e-6);
        } else if (n < 0 && (errno == EPIPE || errno == EINTR || errno == EINVAL))
            continue; /* overwritten in the meantime: goes on with the oldest there is */
        else
            break;
    }
    *out = k;
    return true;
}

/* Asks both sensors for at most `limit` s. Every reading of the tablet is set against the newest one of the keyboard, which only
 * reports while it moves: silent, it lies still. Moving, both have to be of the same moment, so in the first second after a start
 * an old report counts only when no new one comes. */
static enum hinge measure(double limit, double *deg) {
    struct keyboard k = {.attached = true};
    if (!keyboard(&k) || !k.known)
        return H_NONE;
    int p[2], state, open_n = 0, shut_n = 0;
    if (pipe2(p, O_CLOEXEC) < 0)
        return H_NONE;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, p[1], 1);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    char *av[] = {"stdbuf", "-oL", "ssccli", "--sensor", "accelerometer", "--timeout", "5", NULL};
    pid_t pid;
    int err = posix_spawnp(&pid, "stdbuf", &fa, NULL, av, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(p[1]);
    if (err) {
        close(p[0]);
        return H_NONE;
    }
    double t0 = now(), first = 0, a = 0;
    char buf[1024];
    size_t have = 0;
    enum hinge out = H_NONE;
    while (now() - t0 < limit) {
        struct pollfd pf = {.fd = p[0], .events = POLLIN};
        int ms = (int)((limit - (now() - t0)) * 1000);
        if (poll(&pf, 1, ms > 0 ? ms : 0) <= 0)
            break;
        ssize_t r = read(p[0], buf + have, sizeof buf - 1 - have);
        if (r <= 0)
            break;
        have += r;
        buf[have] = 0;
        for (char *e; (e = strchr(buf, '\n'));) {
            *e = 0;
            double x, y, z;
            char *s = strstr(buf, "X=");
            if (s && sscanf(s, "X=%lf Y=%lf Z=%lf", &x, &y, &z) == 3) {
                keyboard(&k);
                if (!first)
                    first = now();
                bool fresh = now() - k.at < .25;
                if (fresh || (now() - k.at > 1 && now() - first > .5)) {
                    if (hinge_angle(x, y, z, &k, &a)) {
                        *deg = a;
                        if (fabs(a) > OPEN_FROM)
                            open_n++, shut_n = 0;
                        else
                            shut_n++, open_n = 0;
                    } else
                        open_n = shut_n = 0;
                }
            }
            have -= e + 1 - buf;
            memmove(buf, e + 1, have + 1);
        }
        if (have > sizeof buf / 2)
            have = 0;
        if (open_n >= NEEDED || shut_n >= NEEDED) {
            out = open_n ? H_OPEN : H_CLOSED;
            break;
        }
    }
    if (out == H_NONE && first)
        out = H_UNCLEAR;
    kill(pid, SIGTERM);
    close(p[0]);
    waitpid(pid, &state, 0);
    return out;
}
