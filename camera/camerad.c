/* yupei-camerad: both cameras as ordinary V4L2 cameras for every other program (browsers, calls, OBS; PipeWire and the camera portal see them too).
 * The kernel module v4l2loopback gives /dev/video50 "Front Camera" and /dev/video51 "Back Camera"; it says when a program begins to stream, and only
 * then a child of this process opens the real camera (cam.h's driver and picture processing) and writes 1080p30 YUYV into the device. The camera
 * can be used by one program at a time: while one has it, the others get a black picture and theirs as soon as it is free. */
#define _GNU_SOURCE
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/prctl.h>
#include <time.h>
#include "isp.h"

#define FW 1920
#define FH 1080
#define EV_USE (V4L2_EVENT_PRIVATE_START + 0x08E00000 + 1)        /* v4l2loopback: programs streaming from it now */
static const char *const dev[2] = { "/dev/video51", "/dev/video50" };       /* 0 back, 1 front, as cam_open */
static volatile sig_atomic_t stop;
static void on_term(int s) { stop = 1; }
static double ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

static void black(int fd)
{
	unsigned char *p = malloc(FW * FH * 2);
	if (!p) return;
	for (int i = 0; i < FW * FH; i++) { p[2 * i] = 16; p[2 * i + 1] = 128; }
	if (write(fd, p, FW * FH * 2) < 0) {}
	free(p);
}
static int dev_open(int i)
{
	int fd = open(dev[i], O_RDWR | O_CLOEXEC);
	if (fd < 0) return -1;
	struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT };
	f.fmt.pix = (struct v4l2_pix_format){ .width = FW, .height = FH, .pixelformat = V4L2_PIX_FMT_YUYV, .field = V4L2_FIELD_NONE, .bytesperline = FW * 2, .sizeimage = FW * FH * 2, .colorspace = V4L2_COLORSPACE_SRGB };
	struct v4l2_streamparm r = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT };
	r.parm.output.timeperframe = (struct v4l2_fract){ 1, 30 };
	struct v4l2_event_subscription e = { .type = EV_USE, .flags = V4L2_EVENT_SUB_FL_SEND_INITIAL };
	if (ioctl(fd, VIDIOC_S_FMT, &f)) { perror("format"); close(fd); return -1; }
	ioctl(fd, VIDIOC_S_PARM, &r);
	black(fd);                                      /* from now on it counts as a camera */
	if (ioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &e)) { perror("events"); close(fd); return -1; }
	return fd;
}

static const char *pack_fs = ISP_HEAD "uniform sampler2D s; out vec4 o;\n"
	"vec3 yuv(vec3 c) { return vec3(16. / 255. + dot(c, vec3(.299, .587, .114)) * 219. / 255., 128. / 255. + dot(c, vec3(-.1687, -.3313, .5)) * 224. / 255., 128. / 255. + dot(c, vec3(.5, -.4187, -.0813)) * 224. / 255.); }\n"
	"void main() { ivec2 z = textureSize(s, 0), p = ivec2(gl_FragCoord.xy); p.y = z.y - 1 - p.y; vec3 a = yuv(texelFetch(s, ivec2(p.x * 2, p.y), 0).rgb), b = yuv(texelFetch(s, ivec2(p.x * 2 + 1, p.y), 0).rgb); o = vec4(a.x, (a.y + b.y) * .5, b.x, (a.z + b.z) * .5); }\n";
static int feed(int idx, int fd)
{
	static struct cam c; static struct isp s;
	EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	EGLint a[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE }, ca[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE }, nc = 0;
	EGLConfig cf;
	eglInitialize(d, NULL, NULL); eglBindAPI(EGL_OPENGL_ES_API);
	eglChooseConfig(d, a, &cf, 1, &nc);
	EGLContext x = eglCreateContext(d, cf, EGL_NO_CONTEXT, ca);
	if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, x)) { fprintf(stderr, "camerad: no GL\n"); return 1; }
	GLuint rgb = isp_tex(FW, FH, GL_RGBA8, 1, GL_NEAREST), frgb = isp_fbo(rgb), yuv = isp_tex(FW / 2, FH, GL_RGBA8, 1, GL_NEAREST), fyuv = isp_fbo(yuv), p = isp_prog(pack_fs), pb[2];
	glGenBuffers(2, pb);
	for (int i = 0; i < 2; i++) { glBindBuffer(GL_PIXEL_PACK_BUFFER, pb[i]); glBufferData(GL_PIXEL_PACK_BUFFER, FW * FH * 2, NULL, GL_STREAM_READ); }
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	unsigned char *line = malloc(FW * FH * 2);
	int open_ = 0, n = 0, said = 0, fits = 0;
	double last = 0;
	s.max_ms = 33;
	while (!stop && line) {
		if (!open_) {
			isp_prime(idx, 33);
			int e = cam_open(&c, idx, 0);
			if (e) {                                  /* another program has it */
				if (!said++) fprintf(stderr, "camerad: camera %d: %s, waiting\n", idx, strerror(-e));
				black(fd); usleep(200000);
				continue;
			}
			if (isp_open(&s, &c, d)) { isp_close(&s); cam_close(&c); return 1; }
			open_ = 1; n = fits = 0; last = ms();
		}
		int b = cam_wait(&c, 200);
		if (b < 0) { if (ms() - last > 2000) { isp_close(&s); cam_close(&c); open_ = 0; } continue; }
		last = ms();
		isp_frame(&s, b);
		if (!fits) fits = s.n > 15 || (s.n > 2 && s.settled > 1 && s.exp[b] > 0 && fabs(log(s.exp[b] * fmax(1, s.dg) / s.e)) < .2);
		if (!fits) { if (isp_next(&s)) { isp_close(&s); cam_close(&c); open_ = 0; } continue; }       /* the first pictures are too dark or too bright */
		struct isp_view v = { 0, .125, 1, .75, 0, 1 };
		glBindFramebuffer(GL_FRAMEBUFFER, frgb);
		isp_show(&s, &v, 0, 0, FW, FH);
		glBindFramebuffer(GL_FRAMEBUFFER, fyuv);
		glViewport(0, 0, FW / 2, FH);
		glUseProgram(p);
		isp_bind(p, "s", 0, rgb);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		glPixelStorei(GL_PACK_ALIGNMENT, 4);
		glBindBuffer(GL_PIXEL_PACK_BUFFER, pb[n & 1]);
		glReadPixels(0, 0, FW / 2, FH, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glFlush();
		if (n++ > 2) {                                    /* the one before: done by now, nothing waits */
			glBindBuffer(GL_PIXEL_PACK_BUFFER, pb[n & 1]);
			const void *m = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, FW * FH * 2, GL_MAP_READ_BIT);
			if (m) { memcpy(line, m, FW * FH * 2); glUnmapBuffer(GL_PIXEL_PACK_BUFFER); if (write(fd, line, FW * FH * 2) < 0 && errno != EAGAIN) stop = 1; }
		}
		glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
		if (isp_next(&s)) { isp_close(&s); cam_close(&c); open_ = 0; }
	}
	if (open_) { isp_close(&s); cam_close(&c); }
	return 0;
}

int main(int argc, char **argv)
{
	setvbuf(stderr, NULL, _IOLBF, 0);
	struct sigaction sa = { .sa_handler = on_term };
	sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);
	if (argc > 3 && !strcmp(argv[1], "--feed")) { prctl(PR_SET_PDEATHSIG, SIGTERM); return feed(atoi(argv[2]), atoi(argv[3])); }
	int fd[2], use[2] = { 0, 0 }, on = -1;
	pid_t kid = 0;
	double off = 0;
	/* at boot this starts before the desktop gives the user the devices; a user who never gets them: 77, no restart */
	for (int i = 0; i < 2; i++) for (int k = 0; (fd[i] = dev_open(i)) < 0 && errno == EACCES && k < 60 && !stop; k++) sleep(1);
	for (int i = 0; i < 2; i++) if (fd[i] < 0) { fprintf(stderr, "camerad: %s: %s\n", dev[i], strerror(errno)); return errno == EACCES ? 77 : 1; }
	while (!stop) {
		struct pollfd p[2] = { { fd[0], POLLPRI, 0 }, { fd[1], POLLPRI, 0 } };
		poll(p, 2, kid ? 250 : -1);
		for (int i = 0; i < 2; i++) {
			struct v4l2_event e;
			while (p[i].revents & POLLPRI && !ioctl(fd[i], VIDIOC_DQEVENT, &e)) { if (e.type == EV_USE) { memcpy(&use[i], &e.u, 4); fprintf(stderr, "camerad: %s camera %s\n", i ? "front" : "back", use[i] ? "wanted" : "not wanted"); } if (!e.pending) break; }
		}
		if (kid && waitpid(kid, NULL, WNOHANG) == kid) { kid = 0; black(fd[on]); if (use[on]) usleep(500000); on = -1; }
		int want = on >= 0 && use[on] ? on : use[1] ? 1 : use[0] ? 0 : -1;
		if (kid && want != on) {                          /* a second of patience: programs stop and start again when they set up */
			if (want < 0 && !off) off = ms();
			if (want >= 0 || ms() - off > 1000) { kill(kid, SIGTERM); waitpid(kid, NULL, 0); kid = 0; black(fd[on]); on = -1; off = 0; }
		} else off = 0;
		if (!kid && want >= 0) {
			kid = fork();
			if (!kid) {
				char a[8], b[12];
				fcntl(fd[want], F_SETFD, 0);
				snprintf(a, sizeof a, "%d", want); snprintf(b, sizeof b, "%d", fd[want]);
				execl("/proc/self/exe", "yupei-camerad", "--feed", a, b, (char *)NULL);
				_exit(127);
			}
			if (kid < 0) kid = 0; else on = want;
		}
	}
	if (kid) { kill(kid, SIGTERM); waitpid(kid, NULL, 0); }
	return 0;
}
