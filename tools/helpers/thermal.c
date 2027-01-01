#include "common.h"
#define ROOT "/sys/class/thermal/"
#define CHG "/sys/class/xm_power/charger/charger_thermal/wired_chg_curr"
#define BAT "/sys/class/power_supply/battery/temp"
#define LEVEL "/run/yupei/thermal-level"
static const int steps[] = {41, 43, 45, 47, 50};

static const struct {
    double fraction[4];
    int ua;
} policy[] = {{{0, 0, 0, 0}, 22000000},        {{0, 0, .25, 0}, 6000000},
              {{0, .40, .40, .25}, 4000000},   {{.55, .55, .55, .45}, 2500000},
              {{.70, .70, .70, .65}, 1500000}, {{.85, .85, .85, .80}, 500000}};

/* Charging only: 45 W warms the tablet long before the steps above begin at 41 °C. The warmest of battery, case and plug (which may be 8 °C warmer)
 * lowers the charging current early, and it comes back 2 °C lower. This can only lower what the table above allows; the kernel's own limits by
 * battery temperature and its cut-offs stay as they are. Without a battery reading: slow. */
static const struct {
    int from, ua;
} cool[] = {{-100, 8000000}, {37, 6000000}, {39, 4500000}, {41, 3000000}, {43, 2000000}, {45, 500000}};
#define COOL_N ((int)(sizeof cool / sizeof *cool))
#define PLUG_MORE 8

static int next_cool(int n, double t) {
    if (t == -INFINITY)
        return 4;
    if (n < 0)
        n = 0;
    while (n < COOL_N - 1 && t >= cool[n + 1].from)
        n++;
    while (n > 0 && t < cool[n].from - 2)
        n--;
    return n;
}

static volatile sig_atomic_t running = 1;

static void stop(int sig) {
    (void)sig;
    running = 0;
}

static struct {
    char path[PATH_MAX];
    long max;
} dev[4];

static void cooling(int i, const char *name) {
    glob_t g = {0};
    glob(ROOT "cooling_device*", GLOB_NOSORT, NULL, &g);
    for (size_t j = 0; j < g.gl_pathc; j++) {
        char *dir = g.gl_pathv[j], p[PATH_MAX], s[256];
        long mx;
        snprintf(p, sizeof p, "%s/type", dir);
        if (!read_text(p, s, sizeof s) || !eq(s, name))
            continue;
        snprintf(p, sizeof p, "%s/max_state", dir);
        if (!read_text(p, s, sizeof s) || !integer(s, &mx) || mx > INT_MAX)
            continue;
        snprintf(dev[i].path, PATH_MAX, "%s/cur_state", dir);
        dev[i].max = mx;
        break;
    }
    globfree(&g);
}

static glob_t zones, plugs;
static bool battery;

static void find_plugs(void) {
    glob(ROOT "thermal_zone*", 0, NULL, &plugs);
    for (size_t i = 0; i < plugs.gl_pathc; i++) {
        char p[PATH_MAX], s[256], *d = plugs.gl_pathv[i];
        snprintf(p, sizeof p, "%s/type", d);
        if (!read_text(p, s, sizeof s) || strncmp(s, "conn_therm", 10))
            d[0] = 0;
    }
}

static bool sensors(void) {
    glob(ROOT "thermal_zone*", 0, NULL, &zones);
    bool found = false;
    for (size_t i = 0; i < zones.gl_pathc; i++) {
        char p[PATH_MAX], s[256], *d = zones.gl_pathv[i];
        snprintf(p, sizeof p, "%s/type", d);
        if (read_text(p, s, sizeof s) && !strncmp(s, "quiet_therm", 11))
            found = true;
        else
            d[0] = 0;
    }
    battery = !found && !access(BAT, F_OK);
    return found || battery;
}

static double hottest(void) {
    double t = -INFINITY;
    for (size_t i = 0; i < (battery ? 1 : zones.gl_pathc); i++) {
        char p[PATH_MAX], s[128];
        long raw;
        if (battery)
            strcpy(p, BAT);
        else {
            if (!*zones.gl_pathv[i])
                continue;
            snprintf(p, sizeof p, "%s/temp", zones.gl_pathv[i]);
        }
        if (read_text(p, s, sizeof s) && integer(s, &raw)) {
            double c = raw / (battery ? 10. : 1000.);
            if (c > t)
                t = c;
        }
    }
    return t;
}

/* what the charging current goes by; -INFINITY: the battery cannot be read */
static double charge_heat(double skin) {
    char p[PATH_MAX], s[128];
    long raw;
    if (!read_text(BAT, s, sizeof s) || !integer(s, &raw) || raw < -400 || raw > 1000)
        return -INFINITY;
    double t = raw / 10.;
    if (skin > t)
        t = skin;
    for (size_t i = 0; i < plugs.gl_pathc; i++) {
        if (!*plugs.gl_pathv[i])
            continue;
        snprintf(p, sizeof p, "%s/temp", plugs.gl_pathv[i]);
        if (read_text(p, s, sizeof s) && integer(s, &raw) && raw / 1000. - PLUG_MORE > t)
            t = raw / 1000. - PLUG_MORE;
    }
    return t;
}

static int next_level(int level, double t) {
    int n = level < 0 ? 0 : level;
    if (t == -INFINITY) {
#ifdef ORIGINAL_SENSOR_LOSS
        return n;
#else
        // Without a valid reading, use the strongest existing policy.
        return 5;
#endif
    }
    while (n < 5 && t >= steps[n])
        n++;
    while (n > 0 && t < steps[n - 1] - 2)
        n--;
    return n;
}

static void charge(int ua) {
    if (!access(CHG, F_OK))
        put_num(CHG, ua);
    if (!access(CHG "2", F_OK))
        put_num(CHG "2", ua);
}

int main(void) {
    signal(SIGTERM, stop);
    signal(SIGINT, stop);
    setbuf(stdout, NULL);
    if (!access(ROOT "thermal_message/boot_complete", F_OK))
        put_num(ROOT "thermal_message/boot_complete", 2);
    bool found = sensors();
    if (!found) {
#ifdef ORIGINAL_SENSOR_LOSS
        puts("yupei-thermal: no case temperature sensor; nothing to do");
        while (running)
            pause_ms(3600000);
        return 0;
#else
        puts("yupei-thermal: no case temperature sensor; applying level 5");
#endif
    }
    const char *names[] = {"cpu-cluster1", "cpu-cluster2", "cpu-cluster3", "gpu"};
    bool missing = false;
    for (int i = 0; i < 4; i++) {
        cooling(i, names[i]);
        if (!dev[i].path[0]) {
            if (!missing)
                printf("yupei-thermal: cooling devices not found:");
            printf(" %s", names[i]);
            missing = true;
        }
    }
    if (missing)
        puts("");
    struct stat st;
    if (mkdir("/run/yupei", 0777) < 0 &&
        (errno != EEXIST || stat("/run/yupei", &st) || !S_ISDIR(st.st_mode)))
        fatal("/run/yupei");
    int level = -1, applied = -1, warm = 0;
    find_plugs();
    while (running) {
        double t = hottest();
        int n = next_level(level, t);
        if (n != level) {
            for (int i = 0; i < 4; i++)
                if (dev[i].max > 0)
                    put_num(dev[i].path, lrint(policy[n].fraction[i] * dev[i].max));
            put_num(LEVEL, n);
            if (t == -INFINITY && found && n == 5)
                puts("yupei-thermal: no valid case temperature; applying level 5");
            else if (level >= 0)
                printf("yupei-thermal: case %.1f °C, level %d -> %d\n", t, level, n);
            level = n;
        }
        char s[64];
        bool online = read_text("/sys/class/power_supply/usb/online", s, sizeof s) && eq(s, "1");
        int want = policy[online ? level : 0].ua;
        if (online) {
            double h = charge_heat(t);
            int c = next_cool(warm, h);
            if (c != warm)
                printf("yupei-thermal: charging at %.1f °C, step %d -> %d (%.1f A)\n", h, warm, c, cool[c].ua / 1e6);
            warm = c;
            if (cool[warm].ua < want)
                want = cool[warm].ua;
        } else
            warm = 0;
        if (want != applied) {
            charge(want);
            applied = want;
        }
        pause_ms(!found ? 3600000 : level || online ? 2000 : 10000);
        if (!found && running) {
            globfree(&zones);
            zones = (glob_t){0};
            found = sensors();
        }
    }
    for (int i = 0; i < 4; i++)
        if (dev[i].path[0])
            put_num(dev[i].path, 0);
    charge(policy[0].ua);
    put_num(LEVEL, 0);
    globfree(&zones);
}
