// yupei-input-boost: minimum CPU clocks while somebody touches, types or moves
// a pointer, and for a second after it. Replaces /usr/lib/yupei/gpu-power
// (Python, ten polls a second also at rest, 3 % of a core): this one sleeps in
// poll() until there is input. The GPU's own governor does the rest.
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define HOLD_MS 1000
#define FDS 40
static const int policy[4] = { 0, 2, 5, 7 };
// Lighter on battery; nothing is capped, only the floors differ.
static const struct { const char *name; int khz[4], cores[4], sched; } profile[2] = {
	{ "battery", { 1132800, 1228800, 1228800, 1286400 }, { 0, 3, 0, 0 }, 0 },
	{ "charger", { 1401600, 1632000, 1632000, 1670400 }, { 0, 3, 2, 1 }, 1 },
};
static char cores0[4][16], min0[4][16];
static volatile sig_atomic_t quit;
static void on_term(int s) { (void)s; quit = 1; }
static long long ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000; }
static int get(const char *p, char *b, int n)
{
	int f = open(p, O_RDONLY | O_CLOEXEC); if (f < 0) return -1;
	int k = read(f, b, n - 1); close(f); if (k < 0) return -1;
	b[k] = 0; b[strcspn(b, "\n")] = 0; return k;
}
static void put(const char *p, const char *v) { int f = open(p, O_WRONLY | O_CLOEXEC); if (f >= 0) { if (write(f, v, strlen(v)) < 0) {} close(f); } }
static const char *path(const char *fmt, int n) { static char b[128]; snprintf(b, sizeof b, fmt, n); return b; }
#define MIN_FREQ "/sys/devices/system/cpu/cpufreq/policy%d/scaling_min_freq"
#define CORES "/sys/devices/system/cpu/cpu%d/core_ctl/min_cpus"

static void boost(int on)
{
	static int last = -1;
	char b[24];
	int p = get("/sys/class/power_supply/usb/online", b, sizeof b) > 0 ? b[0] == '1' : 1;
	if (get("/run/yupei/power-profile", b, sizeof b) > 0) p = !strcmp(b, "ac") ? 1 : !strcmp(b, "battery") ? 0 : p;
	if (p != last) {
		put("/proc/sys/walt/input_boost/sched_boost_on_input", profile[p].sched ? "1" : "0");
		// The kernel lifts the clocks itself on every input event, before we are awake. power-tuning leaves
		// the charger's clocks there: on battery each touch still raised all clusters to them.
		char f[96];
		const int *k = profile[p].khz;
		snprintf(f, sizeof f, "%d 0 %d 0 0 %d 0 %d", k[0], k[1], k[2], k[3]);
		put("/proc/sys/walt/input_boost/input_boost_freq", f);
		fprintf(stderr, "yupei-input-boost: on %s\n", profile[p].name); last = p;
	}
	for (int i = 0; i < 4; i++) {
		snprintf(b, sizeof b, "%d", profile[p].khz[i]);
		put(path(MIN_FREQ, policy[i]), on ? b : min0[i]);
		if (!cores0[i][0]) continue;
		snprintf(b, sizeof b, "%d", profile[p].cores[i]);
		put(path(CORES, policy[i]), on && profile[p].cores[i] ? b : cores0[i]);
	}
}

static struct pollfd fd[FDS];   // 0 socket, 1 inotify, then the devices
static int nfd;
static void scan(void)
{
	while (nfd > 2) close(fd[--nfd].fd);
	DIR *d = opendir("/dev/input"); struct dirent *e;
	while (d && (e = readdir(d)) && nfd < FDS) {
		if (strncmp(e->d_name, "event", 5)) continue;
		int f = openat(dirfd(d), e->d_name, O_RDONLY | O_NONBLOCK | O_CLOEXEC); if (f < 0) continue;
		unsigned long ev = 0; char name[80] = "";
		ioctl(f, EVIOCGBIT(0, sizeof ev), &ev); ioctl(f, EVIOCGNAME(sizeof name), name);
		// yupei-touchd reports its touches over the socket, ten a second at most
		if (!(ev & (1 << EV_KEY | 1 << EV_REL | 1 << EV_ABS)) || !strcmp(name, "yupei-thp-touch")) { close(f); continue; }
		// key repeats and sensors need not wake us: keys, movement and axes only
		fd[nfd++] = (struct pollfd){ .fd = f, .events = POLLIN };
	}
	if (d) closedir(d);
}

int main(void)
{
	struct sigaction sa = { .sa_handler = on_term }; sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);
	struct sockaddr_un a = { .sun_family = AF_UNIX }; static const char nm[] = "yupei-gpu-power";   // yupei-touchd sends here
	memcpy(a.sun_path + 1, nm, sizeof nm - 1);
	int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (bind(s, (void *)&a, offsetof(struct sockaddr_un, sun_path) + sizeof nm) < 0) { perror("socket"); return 1; }
	int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC); inotify_add_watch(in, "/dev/input", IN_CREATE | IN_DELETE | IN_ATTRIB);
	fd[0] = (struct pollfd){ .fd = s, .events = POLLIN }; fd[1] = (struct pollfd){ .fd = in, .events = POLLIN }; nfd = 2;
	for (int i = 0; i < 4; i++) {
		get(path(CORES, policy[i]), cores0[i], sizeof cores0[i]);
		get(path("/sys/devices/system/cpu/cpufreq/policy%d/cpuinfo_min_freq", policy[i]), min0[i], sizeof min0[i]);
	}
	scan(); boost(0);
	long long until = 0, plug = ms();
	int on = 0, late = 0;
	while (!quit) {
		long long t = ms();
		if (on && t >= until) { boost(0); on = 0; }
		// While boosted only the clock matters: events are thrown away every 200 ms.
		if (on) { struct timespec w = { 0, 200000000 }; nanosleep(&w, NULL); }
		int r = poll(fd, nfd, on ? 0 : late ? 300 : 60000), input = 0;
		if (r < 0) continue;
		t = ms();
		if (fd[0].revents) { char b[16]; while (recv(s, b, sizeof b, 0) > 0) input = 1; }
		for (int i = 2; i < nfd; i++) {
			if (!fd[i].revents) continue;
			struct input_event e[64]; int k, any = 0;
			while ((k = read(fd[i].fd, e, sizeof e)) > 0) any = 1;
			if (any) input = 1;
			if (fd[i].revents & (POLLERR | POLLHUP | POLLNVAL)) { fd[i].fd = -1; late = 1; }
		}
		if (fd[1].revents) { char b[4096]; while (read(in, b, sizeof b) > 0) {} late = 1; }
		else if (late && !input) { late = 0; scan(); }   // the new device's rights are set by now
		if (input) {
			char b[16];
			int hot = get("/run/yupei/thermal-level", b, sizeof b) > 0 && atoi(b) >= 2;   // case at 43 C: no floors
			until = t + HOLD_MS;
			if (!on && !hot) { boost(1); on = 1; }
			else if (on && hot) { boost(0); on = 0; }
		} else if (!on && t - plug >= 60000) { plug = t; boost(0); }   // charger plugged or unplugged
	}
	boost(0);
}
