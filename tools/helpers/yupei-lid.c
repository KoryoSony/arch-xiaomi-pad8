#include "bus.h"
#include "hinge.h"
#define SENSOR "net.hadess.SensorProxy"
#define SP "/net/hadess/SensorProxy"
#define LOGIN "org.freedesktop.login1"
#define LP "/org/freedesktop/login1"
#define TILT "AccelerometerTilt"
static int hall, inhibit = -1;
static bool down, defined, seen, mine, asleep, hold, claimed, kbd = true;
static sd_event_source *timer;

static int find_hall(void) {
    glob_t g = {0};
    glob("/sys/class/input/event*", GLOB_NOSORT, NULL, &g);
    for (size_t i = 0; i < g.gl_pathc; i++) {
        char p[PATH_MAX], name[256], *d = g.gl_pathv[i];
        snprintf(p, sizeof p, "%s/device/name", d);
        if (!read_text(p, name, sizeof name))
            fatal(p);
        if (eq(name, "xiaomi-hall")) {
            snprintf(p, sizeof p, "/dev/input%s", strrchr(d, '/'));
            globfree(&g);
            int fd = open(p, O_RDWR | O_CLOEXEC);
            if (fd < 0)
                fatal(p);
            return fd;
        }
    }
    fprintf(stderr, "yupei-lid: xiaomi-hall not found\n");
    exit(1);
}

static int closed(void) {
    uint64_t sw = 0;
    if (ioctl(hall, EVIOCGSW(8), &sw) < 0) {
        perror("EVIOCGSW");
        return -1;
    }
    return sw & 1;
}

static bool set_lid(bool on) {
    struct input_event ev[2] = {{.type = EV_SW, .code = SW_LID, .value = on}, {.type = EV_SYN}};
    if (write(hall, ev, sizeof ev) < 0) {
        perror("write");
        return false;
    }
    mine = on;
    printf("yupei-lid: tilt says %s\n", on ? "closed" : "open");
    return true;
}

/* Closed by tilt: the tablet lies on its screen and the keyboard under it with the keys up. */
static bool shuts(struct keyboard k) { return defined && down && k.attached && k.known && k.z < -3000; }

static int settled(TIMER);

/* Open again: the keyboard is gone, or screen and keyboard really stand apart. The tablet's own position says nothing: a closed one
 * stands upright in every bag (until 2026-12-30 that opened it). */
static bool opens(struct keyboard k) {
    double deg = 0;
    if (!seen)
        return false;
    if (!k.attached)
        return true;
    if (down || !defined)
        return false;
    enum hinge h = measure(1.6, &deg);
    if (h == H_OPEN)
        printf("yupei-lid: hinge %.0f degrees\n", deg);
    else if (h == H_CLOSED && fabs(deg) > 12) /* on its way */
        after(&timer, 200, settled, NULL);
    return h == H_OPEN;
}

static void evaluate(void) {
    int shut = closed();
    if (shut < 0)
        return;
    if (shut && down)
        seen = mine = true;
    if (!shut)
        seen = mine = false;
    if ((shut && hold) || (!shut && !down))
        return;
    struct keyboard k = {.attached = true};
    if (keyboard(&k) && (shut ? opens(k) : shuts(k)) && set_lid(!shut))
        seen = !shut;
}

static int settled(TIMER) {
    timer = sd_event_source_unref(timer);
    evaluate();
    return 0;
}

/* The tilt service sometimes starts before the sensor chip answers and then says "undefined" for good: no cover was noticed for a whole
 * boot (2026-12-30). While it is claimed it always has a word for the position, so 14 s without one means that; it is started again,
 * and owner() claims it again. Less and less often when that does not help. */
static double dumb, pause_s = 14;
static void watchdog(void) {
    if (defined || asleep || !claimed) {
        dumb = 0;
        if (defined)
            pause_s = 14;
        return;
    }
    if (!dumb)
        dumb = now();
    if (now() - dumb < pause_s)
        return;
    printf("yupei-lid: no word from the tilt sensor for %.0f s, starting its service again\n", now() - dumb);
    dumb = 0;
    pause_s = fmin(pause_s * 2, 900);
    sd_bus_error e = SD_BUS_ERROR_NULL;
    if (sd_bus_call_method(bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager",
                           "RestartUnit", &e, NULL, "ss", "iio-sensor-proxy.service", "replace") < 0)
        printf("yupei-lid: %s\n", bus_error(&e));
    sd_bus_error_free(&e);
}

static void sensor(const char *method), claim(void);

/* Without a keyboard there is no cover to notice: the tilt sensor then rests, or its chip and this one wake each other 35 times a
 * second all day (2027-01-01). */
static void rest(void) {
    struct keyboard k = {.attached = true};
    if (asleep || !keyboard(&k) || k.attached == kbd)
        return;
    kbd = k.attached;
    if (kbd)
        claim();
    else if (!mine) {
        sensor("ReleaseAccelerometer");
        claimed = defined = false;
    } else
        kbd = true; /* first evaluate() says "open", the next tick releases it */
}

static int tick(TIMER) {
    rest();
    watchdog();
    if (mine && !asleep && !timer)
        evaluate();
    repeat(source, 2000);
    return 0;
}

static void tilt(const char *s) {
    down = eq(s, "face-down");
    defined = *s && !eq(s, "undefined");
    if (getenv("LID_DEBUG"))
        printf("yupei-lid: tilt %s\n", s);
    timer = sd_event_source_unref(timer);
    after(&timer, down ? 700 : 300, settled, NULL);
}

static void sensor(const char *method) {
    sd_bus_error e = SD_BUS_ERROR_NULL;
    if (sd_bus_call_method(bus, SENSOR, SP, SENSOR, method, &e, NULL, "") < 0)
        printf("yupei-lid: %s %s\n", method, bus_error(&e));
    sd_bus_error_free(&e);
}

static void claim(void) {
    if (!kbd)
        return;
    sensor("ClaimAccelerometer");
    claimed = true;
    char *s = NULL;
    if (sd_bus_get_property_string(bus, SENSOR, SP, SENSOR, TILT, NULL, &s) >= 0) {
        tilt(s);
        free(s);
    }
}

static int owner(CALLBACK) {
    const char *name, *old, *current;
    if (sd_bus_message_read(m, "sss", &name, &old, &current) > 0 && *current && !asleep)
        claim();
    return 0;
}

static int changed(CALLBACK) {
    if (asleep || sd_bus_message_skip(m, "s") < 0 ||
        sd_bus_message_enter_container(m, 'a', "{sv}") <= 0)
        return 0;
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        const char *key, *s;
        if (sd_bus_message_read(m, "s", &key) <= 0)
            break;
        if (eq(key, TILT)) {
            if (sd_bus_message_read(m, "v", "s", &s) > 0) {
                hold = false;
                tilt(s);
            }
            break;
        }
        if (sd_bus_message_skip(m, "v") < 0 || sd_bus_message_exit_container(m) < 0)
            break;
    }
    return 0;
}

static void take_inhibitor(void) {
    sd_bus_message *reply = NULL;
    sd_bus_error e = SD_BUS_ERROR_NULL;
    int fd;
    if (sd_bus_call_method(bus, LOGIN, LP, LOGIN ".Manager", "Inhibit", &e, &reply, "ssss", "sleep",
                           "yupei-lid", "Release the tilt sensor", "delay") < 0)
        printf("yupei-lid: inhibitor: %s\n", bus_error(&e));
    else if (sd_bus_message_read(reply, "h", &fd) > 0) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (copy < 0)
            printf("yupei-lid: inhibitor: %s\n", strerror(errno));
        else {
            if (inhibit >= 0)
                close(inhibit);
            inhibit = copy;
        }
    }
    sd_bus_error_free(&e);
    sd_bus_message_unref(reply);
}

static int sleep_change(CALLBACK) {
    int b;
    if (sd_bus_message_read(m, "b", &b) <= 0)
        return 0;
    asleep = b;
    defined = false; /* the claim ends with the sleep */
    if (asleep) {
        timer = sd_event_source_unref(timer);
        if (claimed)
            sensor("ReleaseAccelerometer");
        claimed = false;
        if (inhibit >= 0)
            close(inhibit);
        inhibit = -1;
    } else {
        hold = !access("/run/yupei/rtc-wake", F_OK);
        take_inhibitor();
        claim();
    }
    return 0;
}

static int quit(sd_event_source *s UNUSED, const struct signalfd_siginfo *info UNUSED,
                void *data UNUSED) {
    if (mine && closed() == 1)
        set_lid(false);
    return sd_event_exit(loop, 0);
}

/* yupei-lid angle: for the sleep hook. "closed", "open", "unclear" (gravity along the hinge) or "none" (no answer), and degrees */
static int angle(void) {
    static const char *const word[] = {"closed", "open", "unclear", "none"};
    double deg = 0;
    enum hinge h = measure(1.6, &deg);
    printf("%s %.0f\n", word[h], deg);
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && eq(argv[1], "angle"))
        return angle();
    hall = find_hall();
    init_bus();
    check(sd_bus_match_signal(bus, NULL, SENSOR, SP, PROPS, "PropertiesChanged", changed, NULL));
    check(sd_bus_match_signal(bus, NULL, LOGIN, LP, LOGIN ".Manager", "PrepareForSleep",
                              sleep_change, NULL));
    check(sd_bus_add_match(bus, NULL,
                           "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop."
                           "DBus',member='NameOwnerChanged',arg0='" SENSOR "'",
                           owner, NULL));
    take_inhibitor();
    after(NULL, 2000, tick, NULL);
    watch_signal(SIGTERM, quit, 0);
    watch_signal(SIGINT, quit, 0);
    sd_bus_message *r = NULL;
    int owned = 0;
    if (sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                           "org.freedesktop.DBus", "NameHasOwner", NULL, &r, "s", SENSOR) >= 0 &&
        sd_bus_message_read(r, "b", &owned) > 0 && owned)
        claim();
    sd_bus_message_unref(r);
    check(sd_event_loop(loop));
}
