// yba-encode: pack a boot animation for yupei-bootlog (.yba).
//
// Input (stdin), one line per frame in play order:
//   <part 0|1> <x> <y> <w> <h> <raw file>
// where the raw file holds w*h pixels as little-endian XRGB8888 (ffmpeg
// -pix_fmt bgr0). Part 0 plays once, part 1 loops. Every frame is drawn on a
// black screen at (x, y) of a W x H canvas.
//
// File (little-endian):
//   "YBA1" u16 W, H, fps, n_intro, n_loop, 0
//   n_intro + n_loop entries { u32 offset, u32 size, u16 x, y, w, h }
//   frame data: rows top to bottom, each a run of ops covering w pixels;
//   u16 op = type << 14 | n (n = 1..16383):
//     type 0: n x u32 literal pixels
//     type 1: u32 pixel, repeated n times
//     type 2: n x u8 gray levels (r = g = b)
//
// Build: cc -O2 -o yba-encode yba-encode.c
// Usage: yba-encode W H fps out.yba < frames.txt
//        yba-encode --video W H fps black out.yba [loop_from loop_to] < raw
//   --video: stdin is a stream of full W x H XRGB8888 frames (ffmpeg -f
//   rawvideo -pix_fmt bgr0). Without loop_from/loop_to all play once
//   (part 0); with them, frames before loop_from play once and frames
//   loop_from..loop_to-1 then repeat until the boot is done (later frames
//   are dropped). Pixels whose channels
//   are all <= black become pure black (H.264 noise would defeat the run
//   coding) and each frame is cropped to its non-black bounding box.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct ent { uint32_t off, size; uint16_t x, y, w, h; };

static uint8_t *buf;
static size_t len, cap;
static void put(const void *p, size_t n)
{
	if (len + n > cap) {
		cap = (len + n) * 2;
		buf = realloc(buf, cap);
		if (!buf) { perror("realloc"); exit(1); }
	}
	memcpy(buf + len, p, n);
	len += n;
}
static void put16(uint16_t v) { put(&v, 2); }

#define MAXN 16383
static int gray(uint32_t v)
{
	uint32_t b = v & 0xff;
	return ((v >> 8) & 0xff) == b && ((v >> 16) & 0xff) == b;
}

static void encode_row(const uint32_t *px, int w)
{
	int i = 0;
	while (i < w) {
		int r = 1;
		while (i + r < w && r < MAXN && (px[i + r] & 0xffffff) == (px[i] & 0xffffff))
			r++;
		if (r >= 4) {
			put16(1 << 14 | r);
			uint32_t v = px[i] & 0xffffff;
			put(&v, 4);
			i += r;
			continue;
		}
		// literals until the next run of 4 or more; gray ones as bytes
		int g = gray(px[i]), s = i, n = 0;
		while (i < w && n < MAXN && gray(px[i]) == g) {
			if (i + 3 < w && (px[i] & 0xffffff) == (px[i + 1] & 0xffffff) &&
			    (px[i] & 0xffffff) == (px[i + 2] & 0xffffff) &&
			    (px[i] & 0xffffff) == (px[i + 3] & 0xffffff))
				break;
			i++, n++;
		}
		put16((g ? 2 : 0) << 14 | n);
		for (int k = s; k < s + n; k++) {
			if (g) {
				uint8_t b = px[k] & 0xff;
				put(&b, 1);
			} else {
				uint32_t v = px[k] & 0xffffff;
				put(&v, 4);
			}
		}
	}
}

static int video(int W, int H, int fps, int black, const char *out, int loop_from, int loop_to)
{
	size_t np = (size_t)W * H;
	uint32_t *px = malloc(np * 4);
	struct ent *e = NULL;
	int n = 0;
	if (!px) { perror("malloc"); return 1; }
	while ((loop_to <= 0 || n < loop_to) && fread(px, 4, np, stdin) == np) {
		int x0 = W, y0 = H, x1 = -1, y1 = -1;
		for (int y = 0; y < H; y++)
			for (int x = 0; x < W; x++) {
				uint32_t v = px[(size_t)y * W + x];
				if ((v & 0xff) <= (uint32_t)black && ((v >> 8) & 0xff) <= (uint32_t)black &&
				    ((v >> 16) & 0xff) <= (uint32_t)black) {
					px[(size_t)y * W + x] = 0;
					continue;
				}
				if (x < x0) x0 = x;
				if (x > x1) x1 = x;
				if (y < y0) y0 = y;
				if (y > y1) y1 = y;
			}
		if (x1 < 0) { x0 = y0 = 0; x1 = y1 = 0; }   // all black: one pixel
		e = realloc(e, (n + 1) * sizeof *e);
		if (!e) { perror("realloc"); return 1; }
		e[n] = (struct ent){ (uint32_t)len, 0, x0, y0, x1 - x0 + 1, y1 - y0 + 1 };
		for (int r = y0; r <= y1; r++)
			encode_row(px + (size_t)r * W + x0, x1 - x0 + 1);
		e[n].size = len - e[n].off;
		n++;
	}
	if (!n) { fprintf(stderr, "no frames\n"); return 1; }
	FILE *o = fopen(out, "wb");
	if (!o) { perror(out); return 1; }
	int intro = n, loop = 0;
	if (loop_to > 0 && loop_from >= 0 && loop_from < n) {
		intro = loop_from;
		loop = n - loop_from;
	}
	uint16_t hdr[6] = { W, H, fps, intro, loop, 0 };
	uint32_t base = 4 + sizeof hdr + n * sizeof *e;
	for (int i = 0; i < n; i++)
		e[i].off += base;
	fwrite("YBA1", 1, 4, o);
	fwrite(hdr, sizeof hdr, 1, o);
	fwrite(e, sizeof *e, n, o);
	fwrite(buf, 1, len, o);
	if (fclose(o)) { perror(out); return 1; }
	fprintf(stderr, "%d frames (%d once, %d looping) -> %.1f MB\n", n, intro, loop, (base + len) / 1048576.0);
	return 0;
}

int main(int argc, char **argv)
{
	if ((argc == 7 || argc == 9) && !strcmp(argv[1], "--video"))
		return video(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), atoi(argv[5]), argv[6],
			     argc == 9 ? atoi(argv[7]) : -1, argc == 9 ? atoi(argv[8]) : -1);
	if (argc != 5) {
		fprintf(stderr, "usage: %s W H fps out.yba < frames.txt\n", argv[0]);
		return 1;
	}
	int W = atoi(argv[1]), H = atoi(argv[2]), fps = atoi(argv[3]);
	struct ent *e = NULL;
	int n = 0, nparts[2] = {0, 0};
	char path[4096];
	int part, x, y, w, h;
	size_t raw_total = 0;
	while (scanf("%d %d %d %d %d %4095s", &part, &x, &y, &w, &h, path) == 6) {
		if (part < 0 || part > 1 || x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > W || y + h > H) {
			fprintf(stderr, "bad frame %d: part %d %dx%d at %d,%d\n", n, part, w, h, x, y);
			return 1;
		}
		if (part == 0 && nparts[1]) {
			fprintf(stderr, "part 0 frames must come before part 1\n");
			return 1;
		}
		FILE *f = fopen(path, "rb");
		if (!f) { perror(path); return 1; }
		size_t np = (size_t)w * h;
		uint32_t *px = malloc(np * 4);
		if (fread(px, 4, np, f) != np) { fprintf(stderr, "%s: short read\n", path); return 1; }
		fclose(f);
		e = realloc(e, (n + 1) * sizeof *e);
		e[n] = (struct ent){ (uint32_t)len, 0, x, y, w, h };
		for (int r = 0; r < h; r++)
			encode_row(px + (size_t)r * w, w);
		e[n].size = len - e[n].off;
		raw_total += np * 4;
		free(px);
		nparts[part]++;
		n++;
	}
	FILE *o = fopen(argv[4], "wb");
	if (!o) { perror(argv[4]); return 1; }
	uint16_t hdr[6] = { W, H, fps, nparts[0], nparts[1], 0 };
	uint32_t base = 4 + sizeof hdr + n * sizeof *e;
	for (int i = 0; i < n; i++)
		e[i].off += base;
	fwrite("YBA1", 1, 4, o);
	fwrite(hdr, sizeof hdr, 1, o);
	fwrite(e, sizeof *e, n, o);
	fwrite(buf, 1, len, o);
	fclose(o);
	fprintf(stderr, "%d frames (%d intro, %d loop), %zu MB raw -> %.1f MB\n",
		n, nparts[0], nparts[1], raw_total >> 20, (base + len) / 1048576.0);
	return 0;
}
