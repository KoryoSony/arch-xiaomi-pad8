#include "bus.h"
#include <linux/uinput.h>
#include <linux/netlink.h>
#include <sys/socket.h>
#include <sys/inotify.h>
#include <stdarg.h>
#include <ctype.h>
#define BUS "org.yupei.FocusPen"
#define PATH "/org/yupei/FocusPen"
#define AGENT PATH "/agent"
#define BLUE "org.bluez"
#define ADAPTER BLUE ".Adapter1"
#define DEVICE BLUE ".Device1"
#define GATT BLUE ".GattCharacteristic1"
#define SUFFIX "-aa6c-462a-964a-7f2ed5b3e512"
#define STATE "/var/lib/yupei/focus-pen.json"
#define IN_USE "/run/yupei-pen/in-use"
#define NAME "Xiaomi Focus Pen"
#define SEND(...) enqueue((const uint8_t[]){__VA_ARGS__}, sizeof((uint8_t[]){__VA_ARGS__}))
static int attached = -1, level = 100, tries, step = 1, channel;
static uint8_t touch_id;
static bool paired, connected, pairing, ready, screen_on = true;
static char mac[18], local[18], *adapter, *device, *write_path, *pairing_device;
static bool asleep;
static int touch_fd = -1;
static sd_event_source *dozing;
static void refresh(void), connect_pen(void), pump(void);
static void enqueue(const uint8_t *b, size_t n);

static void replace(char **dst, const char *s) {
    char *copy = s ? strdup(s) : NULL;
    if (s && !copy)
        fatal("strdup");
    free(*dst);
    *dst = copy;
}

static void event(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    char *s;
    if (vasprintf(&s, format, ap) < 0)
        fatal("event");
    va_end(ap);
    puts(s);
    sd_bus_emit_signal(bus, PATH, BUS, "Event", "s", s);
    free(s);
}

static void changed(const char *name, const char *other) {
    if (other)
        sd_bus_emit_properties_changed(bus, PATH, BUS, name, other, NULL);
    else
        sd_bus_emit_properties_changed(bus, PATH, BUS, name, NULL);
}

// Off its magnet and awake: the panel has to stay at 120 Hz and the touch controller may not lock its
// scan, or the tip is not seen (desktop/air.h and yupei-touchd watch the file). The pen reports sleep
// after a few still seconds; it counts as used for 10 s more.
static void in_use(void) {
    static int was = -1;
    int is = connected && attached != 1 && (!asleep || dozing);
    if (is == was)
        return;
    was = is;
    if ((mkdir("/run/yupei-pen", 0755) < 0 && errno != EEXIST) || !put_text(IN_USE, is ? "1" : "0"))
        printf("%s: [Errno %d] %s\n", IN_USE, errno, strerror(errno));
    printf("pen %s\n", is ? "in use" : "at rest");
}

static int dozed(TIMER) {
    dozing = sd_event_source_unref(source);
    in_use();
    return 0;
}

static void sleeping(bool on) {
    dozing = sd_event_source_unref(dozing);
    if (on && !asleep)
        after(&dozing, 10000, dozed, NULL);
    asleep = on;
    in_use();
}

static void load_state(void) {
    char s[512], addr[18];
    int n, used = 0;
    if (!read_text(STATE, s, sizeof s))
        return;
    if (sscanf(s, "{ \"level\" : %d , \"mac\" : \"%17[0-9A-Fa-f:]\" }%n", &n, addr, &used) == 2 &&
        used && !s[used]) {
        level = n;
        strcpy(mac, addr);
    } else if (sscanf(s, "{ \"level\" : %d , \"mac\" : null }%n", &n, &used) == 1 && used &&
               !s[used])
        level = n;
}

static bool save(void) {
    char s[160];
    snprintf(s, sizeof s, "{\"level\": %d, \"mac\": %s%s%s}", level, *mac ? "\"" : "",
             *mac ? mac : "null", *mac ? "\"" : "");
    if ((mkdir("/var/lib/yupei", 0777) < 0 && errno != EEXIST) || !put_text(STATE ".new", s) ||
        rename(STATE ".new", STATE)) {
        perror(STATE);
        return false;
    }
    return true;
}

static void touch_init(void) {
    touch_fd = open("/dev/xiaomi-touch", O_RDWR | O_CLOEXEC);
    if (touch_fd < 0 || ioctl(touch_fd, 0x5403, 0) < 0) {
        printf("/dev/xiaomi-touch: [Errno %d] %s%s: no pen drawing\n", errno, strerror(errno),
               touch_fd < 0 ? ": '/dev/xiaomi-touch'" : "");
        if (touch_fd >= 0)
            close(touch_fd);
        touch_fd = -1;
    }
}

static void touch(int mode, int value) {
    struct {
        uint8_t id, cmd;
        uint16_t mode, len, pad;
        int32_t data[256];
    } req = {0, 0, mode, 1, 0, {value}};

    _Static_assert(sizeof req == 1032 && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "common_data");
    if (touch_fd >= 0 && ioctl(touch_fd, 0xc4085400UL, &req) < 0)
        printf("touch mode %d = %d: [Errno %d] %s\n", mode, value, errno, strerror(errno));
}

struct input {
    struct input *next;
    char *path;
    bool tip;
};
static struct input *inputs;

static void hover(bool value) {
    sd_bus_emit_signal(bus, PATH, BUS, "Hover", "b", value);
}

#define IO sd_event_source *source UNUSED, int fd, uint32_t flags UNUSED, void *data UNUSED

static int input(IO) {
    struct input *in = data;
    struct input_event ev[64];
    ssize_t len = read(fd, ev, sizeof ev);
    if (len < 0 && errno == EAGAIN)
        return 0;
    if (len <= 0) {
        struct input **p = &inputs;
        while (*p != in)
            p = &(*p)->next;
        *p = in->next;
        sd_event_source_unref(source);
        close(fd);
        if (in->tip)
            hover(false);
        free(in->path);
        free(in);
        return 0;
    }
    for (size_t i = 0; i < (size_t)len / sizeof *ev; i++) {
        int kind = ev[i].type, c = ev[i].code, v = ev[i].value;
        if (in->tip) {
            if (kind == EV_KEY && c == BTN_TOOL_PEN)
                hover(v);
        } else if (kind == EV_KEY && v == 1 && (c == KEY_F19 || c == KEY_KPENTER) &&
                   attached != 1 && screen_on) {
            /* HID reports one KPENTER for a completed barrel double tap.
             * Hover is normal while using either gesture. */
            const char *path = c == KEY_F19 ? "/run/yupei-pen/tools" : "/run/yupei-pen/eraser";
            if (!put_text(path, "1")) perror(path);
            event("key %d down", c);
        }
    }
    return 0;
}

static void scan_inputs(void) {
    glob_t g = {0};
    glob("/dev/input/event*", GLOB_NOSORT, NULL, &g);
    for (size_t i = 0; i < g.gl_pathc; i++) {
        char *p = g.gl_pathv[i], s[256], path[PATH_MAX];
        struct input *in = inputs;
        while (in && !eq(in->path, p))
            in = in->next;
        if (in)
            continue;
        snprintf(path, sizeof path, "/sys/class/input%s/device/name", strrchr(p, '/'));
        if (!read_text(path, s, sizeof s))
            continue;
        bool tip = eq(s, "yupei-focus-pen");
        if (!tip && strncmp(s, NAME, strlen(NAME)))
            continue;
        int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (!tip && ioctl(fd, EVIOCGRAB, 1) < 0) {
            printf("%s: cannot grab: [Errno %d] %s\n", p, errno, strerror(errno));
            close(fd);
            continue;
        }
        in = calloc(1, sizeof *in);
        if (!in)
            fatal("calloc");
        replace(&in->path, p);
        in->tip = tip;
        in->next = inputs;
        inputs = in;
        sd_event_source *watch = NULL;
        check(sd_event_add_io(loop, &watch, fd, EPOLLIN | EPOLLERR | EPOLLHUP, input, in));
        if (!tip)
            event("input %s", p);
    }
    globfree(&g);
}

static int directory(IO) {
    char buf[16384];
    if (read(fd, buf, sizeof buf) > 0)
        scan_inputs();
    return 0;
}

static int tick(TIMER) {
    scan_inputs();
    repeat(source, 10000);
    return 0;
}

static int screen(TIMER) {
    glob_t g = {0};
    char s[128];
    if (!glob("/sys/class/drm/card*-DSI-*/dpms", GLOB_NOSORT, NULL, &g) &&
        read_text(g.gl_pathv[0], s, sizeof s)) {
        bool on = eq(s, "On");
        if (on != screen_on) {
            screen_on = on;
            if (ready)
                SEND(0x61, 1, on);
        }
    }
    globfree(&g);
    repeat(source, 1000);
    return 0;
}

static void frequency(void) {
    static const uint8_t freq[][6] = {{0x9b, 0x6f, 0xef, 0x43, 0x28, 0},
                                      {0xe9, 0x5b, 0xcd, 0x37, 0x3c, 0},
                                      {0x40, 0x9c, 0xdd, 0x2c, 0x3c, 0},
                                      {0x20, 0x4e, 0xf7, 0x21, 0x3c, 0}};
    uint8_t b[10] = {0x31, 8, touch_id, 3};
    memcpy(b + 4, freq[channel], 6);
    enqueue(b, sizeof b);
}

static void request(unsigned word) {
    printf("touch asks: %06x\n", word);
    uint8_t v = word, cmd = word >> 16;
    touch_id = word >> 8;
    if (cmd == 49) {
        channel = v < 4 ? v : 0;
        frequency();
    } else if (ready && cmd == 52)
        SEND(0x5b, 1, v != 0);
    else if (ready && cmd == 53)
        SEND(0x62, 1, v);
}

static int uevent(IO) {
    char buf[16385];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    if (n <= 0)
        return 0;
    buf[n] = 0;
    char *a = NULL, *b = NULL, *soc = "", *addr = "", *word = NULL;
    bool relevant = false;
    for (char *p = buf; p < buf + n;) {
        char *key = p;
        p += strlen(p) + 1;
        char *v = strchr(key, '=');
        if (!v)
            continue;
        *v++ = 0;
        if (eq(key, "MIPP_PEN_STATE"))
            word = v;
        if (!strncmp(key, "POWER_SUPPLY_PEN_", strlen("POWER_SUPPLY_PEN_")) ||
            !strncmp(key, "POWER_SUPPLY_REVERSE_PEN_", strlen("POWER_SUPPLY_REVERSE_PEN_")))
            relevant = true;
        if (eq(key, "POWER_SUPPLY_PEN_HALL3"))
            a = v;
        if (eq(key, "POWER_SUPPLY_PEN_HALL4"))
            b = v;
        if (eq(key, "POWER_SUPPLY_REVERSE_PEN_SOC"))
            soc = v;
        if (eq(key, "POWER_SUPPLY_PEN_MAC"))
            addr = v;
    }
    long number;
    if (word) {
        if (integer(word, &number))
            request(number);
        return 0;
    }
    if (!relevant)
        return 0;
    int old = attached, prev = level;
    char before[18];
    strcpy(before, mac);
    bool snapped = false;
    if (a && b) {
        attached = eq(a, "0") || eq(b, "0");
        snapped = attached && old != 1;
    }
    if (strspn(soc, "0123456789") == strlen(soc) && integer(soc, &number) && number > 0 &&
        number <= 100) {
        level = number;
        if (attached < 0)
            attached = 1;
    }
    if (strlen(addr) == 12 && strspn(addr, "0123456789abcdefABCDEF") == 12) {
        for (int i = 0, j = 0; i < 12; i++) {
            if (i && !(i % 2))
                mac[j++] = ':';
            mac[j++] = toupper((unsigned char)addr[i]);
        }
    }
    if (snapped) {
        sd_bus_emit_signal(bus, PATH, BUS, "Snapped", "i", level);
        event("snapped on, %d%%", level);
    }
    if (old != attached) {
        tries = 0;
        if (!attached)
            event("taken off");
        if (ready)
            SEND(0x51, 1, !attached);
        in_use();
    }
    if (old != attached || prev != level)
        changed("Attached", "Battery");
    if ((prev != level || !eq(before, mac)) && !save()) {
        sd_event_source_set_enabled(source, SD_EVENT_OFF);
        return 0;
    }
    if (attached == 1 && !connected)
        connect_pen();
    return 0;
}

// BlueZ calls share the connection used by the agent.
static sd_bus_message *method(const char *path, const char *iface, const char *name) {
    sd_bus_message *m = NULL;
    check(sd_bus_message_new_method_call(bus, &m, BLUE, path, iface, name));
    return m;
}

static int report(CALLBACK) {
    const char *err = bus_error(sd_bus_message_get_error(m));
    if (err)
        printf("%s: %s\n", (char *)data, err);
    return 0;
}

static void submit(sd_bus_message *m, int seconds, sd_bus_message_handler_t cb, void *arg) {
    check(sd_bus_call_async(bus, NULL, m, cb, arg, seconds * SEC));
    sd_bus_message_unref(m);
}

static void simple(const char *path, const char *iface, const char *name,
                   sd_bus_message_handler_t cb) {
    submit(method(path, iface, name), 30, cb ? cb : report, (void *)name);
}

static int ignore_reply(CALLBACK);

static void set_true(const char *path, const char *iface, const char *key) {
    sd_bus_message *m = method(path, PROPS, "Set");
    check(sd_bus_message_append(m, "ssv", iface, key, "b", 1));
    submit(m, 5, ignore_reply, NULL);
}

static char *hex(const uint8_t *b, size_t n) {
    char *s = calloc(n + 1, 3);
    if (!s)
        fatal("calloc");
    for (size_t i = 0; i < n; i++)
        sprintf(s + i * 3, "%02x%s", b[i], i + 1 < n ? " " : "");
    return s;
}

struct command {
    struct command *next;
    size_t n;
    uint8_t bytes[];
};
static struct command *head, *tail;
static bool writing;

static struct command *pop(void) {
    struct command *c = head;
    head = c->next;
    if (!head)
        tail = NULL;
    return c;
}

static int written(CALLBACK) {
    struct command *c = data;
    writing = false;
    const char *err = bus_error(sd_bus_message_get_error(m));
    if (err) {
        char *s = hex(c->bytes, c->n);
        event("write %s: %s", s, err);
        free(s);
    }
    free(c);
    pump();
    return 0;
}

static void pump(void) {
    if (writing || !head || !write_path)
        return;
    struct command *c = pop();
    writing = true;
    sd_bus_message *m = method(write_path, GATT, "WriteValue");
    check(sd_bus_message_append_array(m, 'y', c->bytes, c->n));
    check(sd_bus_message_append(m, "a{sv}", 0));
    submit(m, 5, written, c);
}

static void enqueue(const uint8_t *b, size_t n) {
    if (!write_path)
        return;
    struct command *c = calloc(1, sizeof *c + n);
    if (!c)
        fatal("calloc");
    memcpy(c->bytes, b, n);
    c->n = n;
    if (tail)
        tail->next = c;
    else
        head = c;
    tail = c;
    pump();
}

static int notified(CALLBACK) {
    const char *err = bus_error(sd_bus_message_get_error(m));
    if (err)
        event("notify: %s", err);
    else
        SEND(0x52, 0);
    return 0;
}

static void tx_parameter(void) {
    uint8_t b[] = {0x30,     0x1e, 0,    0,    0,    0,    0, 0,    3,
                   touch_id, 0xa0, 0x1e, 0x3e, 0x17, 0x1a, 4, 0x1a, step == 2 ? 1 : 3,
                   0,        0,    0x0d, 0x68, 0,    0,    5, 0x28, 0,
                   0,        0x0d, 0x68, 0xf4, 1};
    if (sscanf(local, "%2hhx:%2hhx:%2hhx:%2hhx:%2hhx:%2hhx", b + 2, b + 3, b + 4, b + 5, b + 6,
               b + 7) == 6)
        enqueue(b, sizeof b);
}

static void answer(const uint8_t *b, size_t n) {
    char *s = hex(b, n);
    printf("pen: %s\n", s);
    free(s);
    if (!n)
        return;
    if (n > 2 && (b[0] == 0x53 || b[0] == 0xd2)) {
        touch(29, b[2]);
        sleeping(b[2]);
    }
    if (ready) {
        if (b[0] == 0xb1)
            touch(22, 49);
        return;
    }
    switch (b[0]) {
    case 0xd2:
        SEND(0, 0);
        break;
    case 0x80:
    case 0x81:
    case 0x82:
    case 0x83:
        SEND(b[0] - 0x7f, 0);
        break;
    case 0x84:
        if (n < 3)
            break;
        if (b[2] == 255) {
            event("no pen id left, reconnecting");
            if (device)
                simple(device, DEVICE, "Disconnect", NULL);
        } else {
            touch_id = b[2];
            touch(22, (touch_id << 8) | (step == 1 ? 1 : 3));
            tx_parameter();
        }
        break;
    case 0xb0:
        frequency();
        break;
    case 0xb1:
        SEND(0x32, 3, touch_id, 0x28, 0);
        break;
    case 0xb2:
        if (step == 1) {
            step = 2;
            SEND(4, 0);
        } else {
            step = 1;
            uint32_t t = time(NULL);
            SEND(0x33, 4, t >> 24, t >> 16, t >> 8, t);
        }
        break;
    case 0xb3:
        SEND(0x51, 1, attached != 1);
        break;
    case 0xd1:
        ready = true;
        touch(37, 1);
        SEND(0x5f, 1, 1);
        SEND(0x5a, 1, 3);
        SEND(0x5c, 4, 1, 44, 1, 44);
        SEND(0x61, 1, screen_on);
        SEND(0x50, 1, 0);
        event("pen ready");
        break;
    }
}

// Strings and byte arrays borrow the reply's lifetime.
struct properties {
    const char *address, *name, *uuid;
    int powered, paired, trusted, connected, resolved;
    bool power_change, device_change, has_value;
    const void *bytes;
    size_t len;
};

static bool properties(sd_bus_message *m, struct properties *p) {
    if (sd_bus_message_enter_container(m, 'a', "{sv}") <= 0)
        return false;
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        const char *key;
        if (sd_bus_message_read(m, "s", &key) <= 0)
            return false;
        int r;
        if (eq(key, "Address"))
            r = sd_bus_message_read(m, "v", "s", &p->address);
        else if (eq(key, "Name"))
            r = sd_bus_message_read(m, "v", "s", &p->name);
        else if (eq(key, "UUID"))
            r = sd_bus_message_read(m, "v", "s", &p->uuid);
        else if (eq(key, "Powered")) {
            p->power_change = true;
            r = sd_bus_message_read(m, "v", "b", &p->powered);
        } else if (eq(key, "Paired")) {
            p->device_change = true;
            r = sd_bus_message_read(m, "v", "b", &p->paired);
        } else if (eq(key, "Connected")) {
            p->device_change = true;
            r = sd_bus_message_read(m, "v", "b", &p->connected);
        } else if (eq(key, "ServicesResolved")) {
            p->device_change = true;
            r = sd_bus_message_read(m, "v", "b", &p->resolved);
        } else if (eq(key, "Trusted"))
            r = sd_bus_message_read(m, "v", "b", &p->trusted);
        else if (eq(key, "Value") && sd_bus_message_enter_container(m, 'v', "ay") > 0) {
            p->has_value = true;
            if (sd_bus_message_read_array(m, 'y', &p->bytes, &p->len) < 0)
                return false;
            r = sd_bus_message_exit_container(m);
        } else
            r = sd_bus_message_skip(m, "v");
        if (r < 0 || sd_bus_message_exit_container(m) < 0)
            return false;
    }
    return sd_bus_message_exit_container(m) >= 0;
}

static bool child(const char *path) {
    return device && !strncmp(path, device, strlen(device)) && path[strlen(device)] == '/';
}

struct snapshot {
    bool linked, trusted;
    const char *writer, *notify;
};

static void objects(sd_bus_message *m, struct snapshot *snap, bool characteristics) {
    sd_bus_message_rewind(m, 1);
    if (sd_bus_message_enter_container(m, 'a', "{oa{sa{sv}}}") <= 0)
        return;
    while (sd_bus_message_enter_container(m, 'e', "oa{sa{sv}}") > 0) {
        const char *path;
        if (sd_bus_message_read(m, "o", &path) <= 0)
            return;
        if (characteristics && !child(path)) {
            if (sd_bus_message_skip(m, "a{sa{sv}}") < 0)
                return;
        } else {
            if (sd_bus_message_enter_container(m, 'a', "{sa{sv}}") <= 0)
                return;
            while (sd_bus_message_enter_container(m, 'e', "sa{sv}") > 0) {
                const char *iface;
                if (sd_bus_message_read(m, "s", &iface) <= 0)
                    return;
                struct properties p = {0};
                if (characteristics ? eq(iface, GATT) : (eq(iface, DEVICE) || eq(iface, ADAPTER))) {
                    if (!properties(m, &p))
                        return;
                    if (eq(iface, ADAPTER) && p.powered && p.address) {
                        replace(&adapter, path);
                        snprintf(local, sizeof local, "%s", p.address);
                    } else if (eq(iface, DEVICE) &&
                               ((p.address && eq(p.address, mac)) ||
                                (p.paired && p.name && !strncmp(p.name, NAME, strlen(NAME))))) {
                        replace(&device, path);
                        paired = p.paired;
                        snap->trusted = p.trusted;
                        snap->linked = p.connected && p.resolved;
                    } else if (p.uuid) {
                        if (eq(p.uuid, "0000fe11" SUFFIX))
                            snap->writer = path;
                        if (eq(p.uuid, "0000fe12" SUFFIX))
                            snap->notify = path;
                    }
                } else if (sd_bus_message_skip(m, "a{sv}") < 0)
                    return;
                if (sd_bus_message_exit_container(m) < 0)
                    return;
            }
            if (sd_bus_message_exit_container(m) < 0)
                return;
        }
        if (sd_bus_message_exit_container(m) < 0)
            return;
    }
}

static void refresh(void) {
    sd_bus_message *q = method("/", MANAGER, "GetManagedObjects"), *reply = NULL;
    check(sd_bus_message_set_auto_start(q, 0));
    int r = sd_bus_call(bus, q, 3 * SEC, NULL, &reply);
    sd_bus_message_unref(q);
    replace(&adapter, NULL);
    replace(&device, NULL);
    *local = 0;
    paired = false;
    struct snapshot snap = {0};
    if (r >= 0) {
        objects(reply, &snap, false);
        objects(reply, &snap, true);
    }
    bool up = snap.linked && paired && snap.writer && snap.notify;
    if (up != connected) {
        connected = up;
        while (head)
            free(pop());
        writing = ready = false;
        step = 1;
        replace(&write_path, up ? snap.writer : NULL);
        event("pen %s", up ? "connected" : "disconnected");
        changed("Connected", NULL);
        touch(20, up ? 24 : 8);
        sleeping(false);
        if (up) {
            if (!snap.trusted)
                set_true(device, DEVICE, "Trusted");
            simple(snap.notify, GATT, "StartNotify", notified);
        } else {
            channel = 0;
            touch(37, 0);
        }
    }
    sd_bus_message_unref(reply);
}

static int bluez(CALLBACK) {
    if (sd_bus_message_is_signal(m, PROPS, "PropertiesChanged")) {
        const char *iface;
        struct properties p = {0};
        if (sd_bus_message_read(m, "s", &iface) <= 0 || !properties(m, &p))
            return 0;
        if (eq(iface, GATT) && p.has_value) {
            if (child(sd_bus_message_get_path(m)))
                answer(p.bytes, p.len);
            return 0;
        }
        if (!(eq(iface, DEVICE) && p.device_change) && !(eq(iface, ADAPTER) && p.power_change))
            return 0;
    }
    refresh();
    return 0;
}

static int again(TIMER) {
    sd_event_source_unref(source);
    pairing = false;
    connect_pen();
    return 0;
}

static int removed(CALLBACK) {
    const char *err = bus_error(sd_bus_message_get_error(m));
    if (err)
        event("forget: %s", err);
    after(NULL, 2000, again, NULL);
    return 0;
}

static int renew(TIMER) {
    sd_event_source_unref(source);
    refresh();
    if (connected || pairing || !device || !paired || !adapter)
        return 0;
    event("old pairing refused, pairing again");
    pairing = true;
    sd_bus_message *m = method(adapter, ADAPTER, "RemoveDevice");
    check(sd_bus_message_append(m, "o", device));
    submit(m, 30, removed, NULL);
    return 0;
}

static void finish(const char *what, const char *err) {
    pairing = false;
    event("%s: %s", what, err ? err : "ok");
    refresh();
}

static int finished(CALLBACK) {
    const char *what = data;
    finish(what, bus_error(sd_bus_message_get_error(m)));
    if (eq(what, "connect") && attached == 1)
        after(NULL, 4000, renew, NULL);
    return 0;
}

static int pair(TIMER) {
    sd_event_source_unref(source);
    if (device)
        submit(method(device, DEVICE, "Pair"), 45, finished, "pair");
    else
        finish("pair", "pen not seen");
    return 0;
}

static int ignore_reply(CALLBACK) { return 0; }

static int look(TIMER) {
    static int left = 15;
    char *path = data;
    refresh();
    if (--left && !device) {
        repeat(source, 1000);
        return 0;
    }
    left = 15;
    sd_event_source_unref(source);
    simple(path, ADAPTER, "StopDiscovery", NULL);
    if (device) {
        replace(&pairing_device, device);
        set_true(path, ADAPTER, "Pairable");
        sd_bus_message *m = method("/org/bluez", BLUE ".AgentManager1", "RegisterAgent");
        check(sd_bus_message_append(m, "os", AGENT, "NoInputNoOutput"));
        submit(m, 30, ignore_reply, NULL);
        after(NULL, 300, pair, NULL);
    } else
        finish("scan", "pen not seen");
    free(path);
    return 0;
}

static void connect_pen(void) {
    refresh();
    if (connected || pairing || tries >= 4 || !adapter || !*mac)
        return;
    tries++;
    pairing = true;
    if (device && paired) {
        submit(method(device, DEVICE, "Connect"), 30, finished, "connect");
        return;
    }
    sd_bus_message *m = method(adapter, ADAPTER, "SetDiscoveryFilter");
    check(sd_bus_message_append(m, "a{sv}", 1, "Transport", "s", "le"));
    submit(m, 30, report, "SetDiscoveryFilter");
    simple(adapter, ADAPTER, "StartDiscovery", NULL);
    char *path = NULL;
    replace(&path, adapter);
    after(NULL, 1000, look, path);
}

static int ask(TIMER) {
    sd_event_source_unref(source);
    connect_pen();
    return 0;
}

static int connect_method(CALLBACK) {
    int r = sd_bus_reply_method_return(m, "");
    tries = 0;
    refresh();
    if (!adapter) {
        set_true("/org/bluez/hci0", ADAPTER, "Powered");
        after(NULL, 1500, ask, NULL);
    } else
        connect_pen();
    return r;
}

static int agent(CALLBACK) {
    const char *name = sd_bus_message_get_member(m), *path;
    if (eq(name, "Release") || eq(name, "Cancel") ||
        (sd_bus_message_read(m, "o", &path) > 0 && pairing_device && eq(path, pairing_device)))
        return sd_bus_reply_method_return(m, "");
    return sd_bus_reply_method_errorf(m, BLUE ".Error.Rejected", "not the pen");
}

static int value(sd_bus *b UNUSED, const char *path UNUSED, const char *iface UNUSED,
                 const char *key, sd_bus_message *reply, void *data UNUSED,
                 sd_bus_error *e UNUSED) {
    if (eq(key, "Battery"))
        return sd_bus_message_append(reply, "i", level);
    int v = eq(key, "Attached")    ? attached == 1
            : eq(key, "Connected") ? connected
            : eq(key, "AirMouse")  ? false
                                   : paired;
    return sd_bus_message_append(reply, "b", v);
}

#define PROP(k, t) SD_BUS_PROPERTY(k, t, value, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE)
#define METHOD(k, t, fn) SD_BUS_METHOD(k, t, "", fn, SD_BUS_VTABLE_UNPRIVILEGED)
static const sd_bus_vtable pen_table[] = {
    SD_BUS_VTABLE_START(0),
    PROP("Attached", "b"),
    PROP("Battery", "i"),
    PROP("Connected", "b"),
    PROP("AirMouse", "b"),
    PROP("Paired", "b"),
    METHOD("Connect", "", connect_method),
    SD_BUS_SIGNAL_WITH_NAMES("Snapped", "i", SD_BUS_PARAM(level), 0),
    SD_BUS_SIGNAL_WITH_NAMES("Hover", "b", SD_BUS_PARAM(near), 0),
    SD_BUS_SIGNAL_WITH_NAMES("Event", "s", SD_BUS_PARAM(what), 0),
    SD_BUS_VTABLE_END};
static const sd_bus_vtable agent_table[] = {SD_BUS_VTABLE_START(0),
                                            METHOD("Release", "", agent),
                                            METHOD("Cancel", "", agent),
                                            METHOD("RequestConfirmation", "ou", agent),
                                            METHOD("RequestAuthorization", "o", agent),
                                            METHOD("AuthorizeService", "os", agent),
                                            SD_BUS_VTABLE_END};

static int lost(CALLBACK) {
    fprintf(stderr, BUS ": name not available\n");
    exit(1);
}

static int quit(sd_event_source *s UNUSED, const struct signalfd_siginfo *info, void *data UNUSED) {
    return sd_event_exit(loop, info->ssi_signo == SIGINT ? 2 : 0);
}

static double start;

static int monitor(CALLBACK) {
    const char *s;
    if (sd_bus_message_read(m, "s", &s) > 0)
        printf("%8.3f  %s\n", now() - start, s);
    return 0;
}

static void watches(void) {
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 15), size = 1 << 20;
    struct sockaddr_nl addr = {.nl_family = AF_NETLINK, .nl_groups = 1};
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size) < 0 ||
        bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0)
        fatal("netlink");
    check(sd_event_add_io(loop, NULL, fd, EPOLLIN, uevent, NULL));
    refresh();
    scan_inputs();
    after(NULL, 1000, screen, NULL);
    int dir = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (dir < 0 || inotify_add_watch(dir, "/dev/input",
                                     IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                                         IN_ATTRIB | IN_MODIFY | IN_CLOSE_WRITE) < 0)
        fatal("/dev/input");
    check(sd_event_add_io(loop, NULL, dir, EPOLLIN, directory, NULL));
    after(NULL, 10000, tick, NULL);
}

int main(int argc, char **argv) {
    init_bus();
    watch_signal(SIGINT, quit, -100);
    for (int i = 0; i < argc; i++)
        if (eq(argv[i], "--monitor")) {
            start = now();
            check(sd_bus_match_signal(bus, NULL, NULL, PATH, BUS, "Event", monitor, NULL));
            puts("Snap the pen on, take it off, squeeze, double tap. Ctrl+C ends.");
            check(sd_event_loop(loop));
            return 0;
        }
    load_state();
    in_use();
    touch_init();
    check(sd_bus_add_object_vtable(bus, NULL, AGENT, BLUE ".Agent1", agent_table, NULL));
    check(sd_bus_add_object_vtable(bus, NULL, PATH, BUS, pen_table, NULL));
    check(sd_bus_add_match(bus, NULL,
                           "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop."
                           "DBus',member='NameLost',arg0='" BUS "'",
                           lost, NULL));
    if (sd_bus_request_name(bus, BUS, 0) < 0)
        lost(NULL, NULL, NULL);
    check(sd_bus_match_signal(bus, NULL, BLUE, NULL, PROPS, "PropertiesChanged", bluez, NULL));
    check(sd_bus_match_signal(bus, NULL, BLUE, NULL, MANAGER, "InterfacesAdded", bluez, NULL));
    check(sd_bus_match_signal(bus, NULL, BLUE, NULL, MANAGER, "InterfacesRemoved", bluez, NULL));
    watches();
    watch_signal(SIGTERM, quit, -100);
    int r = sd_event_loop(loop);
    check(r);
    if (r != 2) {
        if (connected)
            touch(20, 8);
    }
    return 0;
}
