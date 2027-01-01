// xtouch-mode: read/set Xiaomi touch driver modes (/dev/xiaomi-touch,
// touchfeature v2 COMMON_DATA_CMD). Layout and numbers from the BTF of the
// stock xiaomi_touch.ko (struct common_data, enum common_data_cmd/_mode).
//   xtouch-mode get MODE...        current values
//   xtouch-mode info MODE          cur/def/min/max
//   xtouch-mode set MODE VALUE
//   xtouch-mode thpget MODE / thpset MODE VALUE   (GET/SET_THP_IC_CUR_VALUE)
// Build: gcc -O2 -static -o xtouch-mode xtouch-mode.c
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct common_data {
	int8_t touch_id;
	int8_t cmd;
	uint16_t mode;
	uint16_t data_len;
	uint16_t pad;
	int32_t data_buf[256];
};
_Static_assert(sizeof(struct common_data) == 1032, "layout");
enum { SET_CUR_VALUE, GET_CUR_VALUE, GET_DEF_VALUE, GET_MIN_VALUE, GET_MAX_VALUE,
       GET_MODE_VALUE, RESET_MODE, SET_LONG_VALUE, SET_THP_IC_CUR_VALUE,
       GET_THP_IC_CUR_VALUE, SET_CMD_FOR_THP, SET_CMD_FOR_DRIVER };

static int fd;

static int call(int cmd, int mode, int *vals, int n)
{
	struct common_data d;
	memset(&d, 0, sizeof d);
	d.touch_id = 0;
	d.cmd = cmd;
	d.mode = mode;
	d.data_len = n;
	for (int i = 0; i < n; i++)
		d.data_buf[i] = vals[i];
	int r = ioctl(fd, _IOWR('T', 0, struct common_data), &d);
	if (r < 0) {
		perror("ioctl");
		return -1;
	}
	if (n == 0)
		return d.data_buf[0];
	return r;
}

int main(int argc, char **argv)
{
	if (argc < 3) { fprintf(stderr, "usage: see source\n"); return 2; }
	fd = open("/dev/xiaomi-touch", O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror("/dev/xiaomi-touch"); return 1; }
	ioctl(fd, _IO('T', 3), 0);   // SELECT_TOUCH_ID 0
	if (!strcmp(argv[1], "get")) {
		for (int i = 2; i < argc; i++)
			printf("%s=%d\n", argv[i], call(GET_CUR_VALUE, atoi(argv[i]), NULL, 0));
	} else if (!strcmp(argv[1], "info")) {
		int m = atoi(argv[2]);
		printf("mode %d cur=%d def=%d min=%d max=%d\n", m, call(GET_CUR_VALUE, m, NULL, 0),
		       call(GET_DEF_VALUE, m, NULL, 0), call(GET_MIN_VALUE, m, NULL, 0),
		       call(GET_MAX_VALUE, m, NULL, 0));
	} else if (!strcmp(argv[1], "set") && argc == 4) {
		int v = atoi(argv[3]);
		return call(SET_CUR_VALUE, atoi(argv[2]), &v, 1) < 0;
	} else if (!strcmp(argv[1], "thpget")) {
		for (int i = 2; i < argc; i++)
			printf("%s=%d\n", argv[i], call(GET_THP_IC_CUR_VALUE, atoi(argv[i]), NULL, 0));
	} else if (!strcmp(argv[1], "thpset") && argc == 4) {
		int v = atoi(argv[3]);
		return call(SET_THP_IC_CUR_VALUE, atoi(argv[2]), &v, 1) < 0;
	}
	return 0;
}
