#pragma once
#include "common.h"
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>
_Static_assert(sizeof(struct input_event) == 24, "LP64 evdev");
#define PROPS "org.freedesktop.DBus.Properties"
#define MANAGER "org.freedesktop.DBus.ObjectManager"
#define MS 1000ULL
#define SEC 1000000ULL
#define UNUSED __attribute__((unused))
#define CALLBACK sd_bus_message *m UNUSED, void *data UNUSED, sd_bus_error *error UNUSED
#define TIMER sd_event_source *source UNUSED, uint64_t usec UNUSED, void *data UNUSED
static sd_bus *bus;
static sd_event *loop;

static inline void check(int r) {
    if (r < 0) {
        errno = -r;
        fatal("systemd");
    }
}

static void init_bus(void) {
    setbuf(stdout, NULL);
    check(sd_event_default(&loop));
    check(sd_bus_default_system(&bus));
    check(sd_bus_attach_event(bus, loop, 0));
    check(sd_bus_set_method_call_timeout(bus, 3 * SEC));
}

static inline uint64_t deadline(uint64_t ms) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * SEC + (ts.tv_nsec + 999) / 1000 + ms * MS;
}

static inline void after(sd_event_source **slot, uint64_t ms, sd_event_time_handler_t cb,
                         void *data) {
    sd_event_source *s = NULL;
    check(sd_event_add_time(loop, &s, CLOCK_MONOTONIC, deadline(ms), 1, cb, data));
    if (slot)
        *slot = s;
}

static inline void repeat(sd_event_source *s, uint64_t ms) {
    check(sd_event_source_set_time(s, deadline(ms)));
    check(sd_event_source_set_enabled(s, SD_EVENT_ONESHOT));
}

static inline void watch_signal(int sig, sd_event_signal_handler_t cb, int priority) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, sig);
    if (sigprocmask(SIG_BLOCK, &mask, NULL))
        fatal("sigprocmask");
    sd_event_source *s = NULL;
    check(sd_event_add_signal(loop, &s, sig, cb, NULL));
    check(sd_event_source_set_priority(s, priority));
}

static inline const char *bus_error(const sd_bus_error *e) {
    static char buf[2048];
    if (!e || !e->name)
        return NULL;
    if (eq(e->name, "org.freedesktop.DBus.Error.NoReply"))
        return "Timeout was reached";
    snprintf(buf, sizeof buf, "GDBus.Error:%s: %s", e->name, e->message ? e->message : "");
    return buf;
}
