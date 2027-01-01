/* From the sensor's raw picture to colour, on the GPU, with the numbers of Xiaomi's tuning (tune.h).
 *   now    every 2 x 2 cell becomes one pixel: black level, lens shading
 *   small  the same without most of the noise: with the pictures before where nothing moved, with the pixels around where something did
 *   stats  its average over 32 x 32 pixels, read one picture later: exposure and white balance work with it
 *   show   white balance, colour matrix, tone curve, sharpening; at the size and place the program wants
 *   photo  the full picture, in the dark several of them added: each colour worked out at every pixel (Malvar, He, Cutler), then the same colours */
#pragma once
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <math.h>
#include "cam.h"
#include "tune.h"

#define ISP_FOURCC_R8 0x20203852
struct isp_look { float gain, wb[3], cc[9], sat; };                /* what the pictures are shown with now */
struct isp {
	struct cam *c;
	EGLDisplay dpy;
	int w, h, sw, sh, mw, mh, lev, bggr;
	GLuint raw[CAM_BUFS], small[2], fsmall[2], now, fnow, full[2], ffull[2], out, fout, ls, ga, vao, pbo[2];
	EGLImageKHR img[CAM_BUFS];
	GLuint p_small, p_merge, p_show, p_full, p_demo;
	int cur, have, n, last;                                     /* last: the buffer merged before */
	GLuint frd, pbp; GLsync pho;                                     /* a photo on its way to the memory */
	double pexp[2];
	/* exposure and white balance */
	double exp[CAM_BUFS];                                       /* ms x gain each picture was taken with */
	double e, want, dg, lux, cct, wr, wb, mean;                 /* e: exposure asked for; dg: gain made here; wr, wb: red and blue against green */
	double evc;                                                 /* the user's exposure correction, stops */
	int grainy;                                                 /* the live picture: every picture as it is, the old one only where nothing moved */
	double max_ms;                                              /* longest exposure, above 33 the pictures come slower */
	int fc, fn; float fw[3]; unsigned char *ref;                 /* a photo: which of full[] is the newest, how many pictures, their white, the first one small */
	int settled;
	/* focus of the back camera */
	GLuint p_sharp, sharp, fsharp, pbs[2];
	int lens, af, af_n, af_at, af_wait, af_ok, af_still, spos[2], ns;
	double shv, af_best, af_ref, af_v[40], af_mean;
	int af_p[40];
	float afx, afy;                                             /* where it looks, 0..1 */
	float fmr;                                                  /* > 0: a face is there, this wide; the exposure is for it, not for the room */
	struct isp_look l;
	float lx, ly;                                               /* what the shading and tone textures were made for */
};

static const char *isp_vs = "#version 320 es\nout vec2 t; void main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1); t = p; gl_Position = vec4(p * 2. - 1., 0, 1); }\n";
#define ISP_HEAD "#version 320 es\nprecision highp float; precision highp int; precision highp sampler2D;\n"
/* one raw value 0..1 at pixel p; four pixels are five bytes, the last one has the low two bits of each */
#define ISP_RAW "uniform sampler2D raw; uniform float bl;\n" \
	"float px(ivec2 p) { int b = p.x / 4 * 5; int k = p.x & 3; float hi = texelFetch(raw, ivec2(b + k, p.y), 0).r * 255.; int lo = int(texelFetch(raw, ivec2(b + 4, p.y), 0).r * 255. + .5);\n" \
	" return (hi * 4. + float(lo >> 2 * k & 3)) / 1023.; }\n" \
	"float lin(float v) { return max(v - bl, -.02) / (1. - bl); }\n"
static const char *isp_f_small = ISP_HEAD ISP_RAW
	"uniform sampler2D ls; uniform int bggr; in vec2 t; out vec4 o;\n"
	"void main() { ivec2 q = ivec2(gl_FragCoord.xy); ivec2 p = q * 2;\n"
	" float a = px(p), b = px(p + ivec2(1, 0)), c = px(p + ivec2(0, 1)), d = px(p + ivec2(1, 1));\n"
	" vec3 s = texture(ls, t * vec2(16. / 17., 12. / 13.) + vec2(.5 / 17., .5 / 13.)).rgb;\n"
	" vec3 v = vec3(lin(bggr == 1 ? d : a), (lin(b) + lin(c)) * .5, lin(bggr == 1 ? a : d)) * s;\n"
	" float m = max(max(a, d), max(b, c));\n"
	" o = vec4(v, m); }\n";
/* The new picture and the ones before. Where nothing moved (the mean of 16 pixels is the same within the noise) most of it is the old picture; where something
 * did, pixels like this one nearby are averaged instead. scale: the old picture at the new one's exposure. */
static const char *isp_f_merge = ISP_HEAD
	"uniform sampler2D now, old; uniform float noise, keep, scale; uniform int grainy; out vec4 o;\n"
	"vec3 m4(sampler2D s, vec2 u, vec2 d) { return (texture(s, u + d * vec2(1.5, .5)).rgb + texture(s, u + d * vec2(-.5, 1.5)).rgb + texture(s, u + d * vec2(-1.5, -.5)).rgb + texture(s, u + d * vec2(.5, -1.5)).rgb) * .25; }\n"
	"void main() { ivec2 q = ivec2(gl_FragCoord.xy); vec2 d = 1. / vec2(textureSize(now, 0)), u = gl_FragCoord.xy * d; vec4 n = texelFetch(now, q, 0);\n"
	" if (grainy == 1) { vec3 v = n.rgb; if (keep > 0.) { vec3 w = texelFetch(old, q, 0).rgb * scale, e = abs(v - w); float x = (e.r + 2. * e.g + e.b) / (4. * noise * sqrt(max(v.g, 0.) + .004) + 1e-5); v = mix(v, w, keep * (1. - smoothstep(1., 3., x))); } o = vec4(v, n.a); return; }\n"
	" ivec2 z = textureSize(now, 0) - 1; vec3 n0 = texelFetch(now, min(q + ivec2(1, 0), z), 0).rgb, n1 = texelFetch(now, max(q - ivec2(1, 0), ivec2(0)), 0).rgb, n2 = texelFetch(now, min(q + ivec2(0, 1), z), 0).rgb, n3 = texelFetch(now, max(q - ivec2(0, 1), ivec2(0)), 0).rgb;\n"
	" vec3 hi = max(max(n0, n1), max(n2, n3)), lo = min(min(n0, n1), min(n2, n3)); n.rgb = clamp(n.rgb, lo - .1 * hi - .001, hi * 1.1 + .001);     \n"
	" vec3 a = m4(now, u, d); float sd = noise * sqrt(max(a.g, 0.) + .004), w = 0.; vec3 p = n.rgb;\n"
	" if (keep > 0.) { p = texelFetch(old, q, 0).rgb * scale; vec3 e = abs(a - m4(old, u, d) * scale), f = abs(n.rgb - p);\n"
	"  w = (1. - smoothstep(2., 5., dot(e, vec3(.25, .5, .25)) / (sd * .3 + .004 * a.g + 2e-4))) * (1. - smoothstep(4., 7., dot(f, vec3(.25, .5, .25)) / (sd + .02 * a.g))); }\n"
	" vec3 v = n.rgb;\n"
	" if (w < .95) { vec3 k = v; float m = 1., r = 1. / (3. * sd + 1e-5), g0 = dot(mix(v, a, .5), vec3(.25, .5, .25));\n"
	"  for (int i = 0; i < 12; i++) { float an = float(i) * 2.399963, l = .75 + .22 * float(i); vec3 x = texture(now, u + d * l * vec2(cos(an), sin(an))).rgb; float z = (dot(x, vec3(.25, .5, .25)) - g0) * r; float h = exp(-z * z) * exp(-l * l * .1); k += x * h; m += h; }\n"
	"  v = mix(k / m, v, w); }\n"
	" o = vec4(mix(v, p, keep * w), n.a); }\n";
#define ISP_LOOK "uniform vec3 wb; uniform mat3 cc; uniform float gain, sat; uniform sampler2D ga;\n" \
	"float tone(float v) { return texture(ga, vec2(v * (256. / 257.) + .5 / 257., .5)).r; }\n" \
	"vec3 look(vec3 v) { v *= wb;\n" \
	/* where a channel is full its colour is unknown: go to white */ \
	" float top = min(min(wb.r, wb.g), wb.b); float f = smoothstep(.8 * top, top, max(max(v.r / wb.r, v.g / wb.g), v.b / wb.b) * top); float l0 = max(v.r, max(v.g, v.b)); v = mix(v, vec3(l0), f);\n" \
	" v = cc * v * gain; float y = dot(v, vec3(.299, .587, .114)); v = mix(vec3(y), v, sat);\n" \
	/* above 0.8 the brightness is bent instead of cut, so bright colours keep their hue */ \
	" float hi = max(v.r, max(v.g, v.b)); if (hi > .8) { float k = .8 + .2 * (1. - exp(-(hi - .8) / .2)); v *= k / hi; }\n" \
	" v = clamp(v, 0., 1.); return vec3(tone(v.r), tone(v.g), tone(v.b)); }\n"
static const char *isp_f_show = ISP_HEAD ISP_LOOK
	"uniform sampler2D s; uniform vec4 crop; uniform float sharp, dim, grain; uniform sampler2D lut; uniform float lutk; in vec2 t; out vec4 o;\n"
	"vec3 at(vec2 u) { return texture(s, u).rgb; }\n"
	"void main() { vec2 u = crop.xy + vec2(t.x, 1. - t.y) * crop.zw; vec2 d = 1. / vec2(textureSize(s, 0));\n"
	" vec3 c = at(u);\n"
	" { vec3 b = (at(u + d * vec2(1, 0)) + at(u - d * vec2(1, 0)) + at(u + d * vec2(0, 1)) + at(u - d * vec2(0, 1))) * .25;\n"
	"  float y = dot(c, vec3(.25, .5, .25)), e = y - dot(b, vec3(.25, .5, .25)), t = grain * sqrt(max(y, 0.) + .004) * .5; e = sign(e) * max(abs(e) - t, 0.);\n"
	/* colour specks: colour from a wider mean where the brightness there is alike */
	"  vec3 h = vec3(0.); float n = 1e-4; if (grain > .008) { for (int i = 0; i < 6; i++) { float an = float(i) * 1.0472 + .3; vec3 x = textureLod(s, u + d * 5. * vec2(cos(an), sin(an)), 2.).rgb; float q = dot(x, vec3(.25, .5, .25)), z = (q - y) / (.12 * y + 3. * t + 1e-4), w = exp(-z * z); h += (x - q) * w; n += w; }\n"
	"   vec3 k = c - y; c = y + mix(k, h / n, smoothstep(.008, .02, grain) * min(n, 1.) * .85); }\n"
	"  c = max(c + sharp * e, 0.); }\n"
	" c = look(c);\n"
	" if (lutk > 0.) { vec3 k = c * 63.; float b0 = floor(k.b), b1 = min(b0 + 1., 63.); vec2 g = (k.rg + .5) / 512.;\n"
	"  vec3 x = texture(lut, g + vec2(mod(b0, 8.), floor(b0 / 8.)) / 8.).rgb, y = texture(lut, g + vec2(mod(b1, 8.), floor(b1 / 8.)) / 8.).rgb; c = mix(c, mix(x, y, k.b - b0), lutk); }\n"
	" o = vec4(c * dim, 1); }\n";
/* one raw picture as light at every pixel, already white balanced; and added to those before it: at the place it moved to, where it shows the same. r light, g how many */
static const char *isp_f_full = ISP_HEAD ISP_RAW
	"uniform sampler2D ls, sum; uniform vec3 wb; uniform int bggr; uniform vec2 size; uniform ivec2 move; uniform int add; uniform float noise; out vec2 o; ivec2 z;\n"
	"float val(ivec2 p) { p = abs(p); p = z - 1 - abs(z - 1 - p); return lin(px(p)); }\n"
	"void main() { z = ivec2(size); ivec2 p = ivec2(gl_FragCoord.xy); vec3 s = texture(ls, gl_FragCoord.xy / size * vec2(16. / 17., 12. / 13.) + vec2(.5 / 17., .5 / 13.)).rgb * wb;\n"
	" int k = (p.x & 1) + (p.y & 1); if (bggr == 1) k = 2 - k; float g = k == 1 ? s.g : k == 0 ? s.r : s.b; ivec2 q = p + move; float v = val(q) * g;\n"
	/* a pixel far from all four of its colour around it is a broken one */
	" vec4 b = vec4(val(q + ivec2(2, 0)), val(q - ivec2(2, 0)), val(q + ivec2(0, 2)), val(q - ivec2(0, 2))) * g; float hi = max(max(b.x, b.y), max(b.z, b.w)), lo = min(min(b.x, b.y), min(b.z, b.w)), t = .12 * (hi + .01); v = clamp(v, lo - t, hi + t);\n"
	" if (add == 0) { o = vec2(v, 1); return; }\n"
	" vec2 a = texelFetch(sum, p, 0).rg; ivec2 m = z - 1; float e = 0., y = 0.;\n"
	" for (int i = 0; i < 4; i++) { ivec2 d = ivec2(i & 1, i >> 1) * 4 - 2; float x = texelFetch(sum, clamp(p + d, ivec2(p.x & 1, p.y & 1), m), 0).r; e += val(q + d) * g - x; y += x; }\n"
	" e = (e + 2. * (v - a.r)) / 6.; y = (y + 2. * a.r) / 6.; float sd = noise * g * sqrt(max(y / g, 0.) + .004) * 1.4 * .55; float w = 1. - smoothstep(1.5, 3.5, abs(e) / (sd + .006 * y + 1e-4));\n"
	" if (any(lessThan(q, ivec2(0))) || any(greaterThan(q, m))) w = 0.;\n"
	" o = vec2((a.r * a.g + v * w) / (a.g + w), a.g + w); }\n";
static const char *isp_f_demo = ISP_HEAD ISP_LOOK
	"uniform sampler2D m; uniform int bggr; uniform float sharp, noise; uniform sampler2D s; uniform vec3 wbs; uniform sampler2D lut; uniform float lutk; uniform vec4 part; out vec4 o; ivec2 z;\n"
	"float f(ivec2 p) { p = abs(p); p = z - 1 - abs(z - 1 - p); return texelFetch(m, p, 0).r; }\n"
	"vec3 rgb(ivec2 p) { float c = f(p); float n = f(p + ivec2(0, -1)), e = f(p + ivec2(1, 0)), w = f(p + ivec2(-1, 0)), u = f(p + ivec2(0, 1));\n"
	" float n2 = f(p + ivec2(0, -2)), e2 = f(p + ivec2(2, 0)), w2 = f(p + ivec2(-2, 0)), u2 = f(p + ivec2(0, 2));\n"
	" float d = f(p + ivec2(1, 1)) + f(p + ivec2(-1, 1)) + f(p + ivec2(1, -1)) + f(p + ivec2(-1, -1)); float far = n2 + e2 + w2 + u2;\n"
	" int k = (p.x & 1) + (p.y & 1); if (k != 1) { float g = (4. * c + 2. * (n + e + w + u) - far) / 8., x = (6. * c + 2. * d - 1.5 * far) / 8.; bool red = (k == 0) != (bggr == 1); return red ? vec3(c, g, x) : vec3(x, g, c); }\n"
	" float h = (5. * c + 4. * (e + w) - d - e2 - w2 + .5 * (n2 + u2)) / 8., v = (5. * c + 4. * (n + u) - d - n2 - u2 + .5 * (e2 + w2)) / 8.;\n"
	" bool redrow = ((p.y & 1) == 0) != (bggr == 1); return redrow ? vec3(h, c, v) : vec3(v, c, h); }\n"
	"void main() { z = textureSize(m, 0); ivec2 p = ivec2(gl_FragCoord.xy + part.xy); vec2 u = (vec2(p) + .5) / vec2(z);\n"
	" vec3 c = rgb(p); float y = dot(c, vec3(.25, .5, .25));\n"
	/* colour comes from the small picture, which is several pictures blended: colour noise is what looks bad; fine detail stays */
	" vec3 b = texture(s, u).rgb * wbs; float yb = dot(b, vec3(.25, .5, .25)); vec2 d = 1. / vec2(z);\n"
	" float near = 1. - smoothstep(.06, .2, abs(y - yb) / (y + yb + .02)); vec3 dif = c - y; vec3 difb = b - yb; float same = near * smoothstep(0., 1., noise * 40.); dif = mix(dif, difb, clamp(same, 0., 1.));\n"
	/* what noise is left after n pictures */
	" float e = y - yb; float t = noise / sqrt(max(texelFetch(m, p, 0).g, 1.)) * sqrt(max(y, 0.) + .004) * 1.5; float se = sign(e) * max(abs(e) - t, 0.); y = yb + mix(e, se * (1. + sharp), clamp(near + .3, 0., 1.));\n"
	" c = look(max(vec3(y) + dif, 0.));\n"
	" if (lutk > 0.) { vec3 k = c * 63.; float b0 = floor(k.b), b1 = min(b0 + 1., 63.); vec2 g = (k.rg + .5) / 512.;\n"
	"  vec3 x = texture(lut, g + vec2(mod(b0, 8.), floor(b0 / 8.)) / 8.).rgb, w = texture(lut, g + vec2(mod(b1, 8.), floor(b1 / 8.)) / 8.).rgb; c = mix(c, mix(x, w, k.b - b0), lutk); }\n"
	" o = vec4(c, 1); }\n";

/* sharpness: how much neighbouring pixels differ, in 16 x 12 fields of the part that is looked at */
static const char *isp_f_sharp = ISP_HEAD
	"uniform sampler2D s; uniform vec4 part; out float o;\n"
	"void main() { vec2 z = vec2(textureSize(s, 0)); vec2 f = part.zw * z / vec2(16, 12); ivec2 a = ivec2(part.xy * z + floor(gl_FragCoord.xy) * f); ivec2 n = ivec2(f); float e = 0., m = 0.;\n"
	" for (int y = 0; y < n.y; y += 2) for (int x = 0; x < n.x; x++) { ivec2 p = a + ivec2(x, y); float g = texelFetch(s, p, 0).g, h = texelFetch(s, p + ivec2(2, 0), 0).g, v = texelFetch(s, p + ivec2(0, 2), 0).g; float i = g - h, j = g - v; e += i * i + j * j; m += g; }\n"
	" float c = float(n.x * ((n.y + 1) / 2)); m /= c; o = e / c / (m * m + 1e-4); }\n";

static GLuint isp_progv(const char *vs, const char *f)            /* compiled once for the program's life; one GL context */
{
	static struct { const char *f; GLuint p; } kept[16];
	int at = 0;
	while (at < 16 && kept[at].f && kept[at].f != f) at++;
	if (at < 16 && kept[at].f) return kept[at].p;
	GLuint p = glCreateProgram();
	const char *src[2] = { vs, f };
	for (int i = 0; i < 2; i++) {
		GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
		GLint ok = 0;
		glShaderSource(s, 1, &src[i], NULL);
		glCompileShader(s);
		glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
		if (!ok) { char l[2000]; glGetShaderInfoLog(s, sizeof l, NULL, l); fprintf(stderr, "isp shader: %s\n", l); }
		glAttachShader(p, s);
		glDeleteShader(s);
	}
	glLinkProgram(p);
	if (at < 16) { kept[at].f = f; kept[at].p = p; }
	return p;
}
static GLuint isp_prog(const char *f) { return isp_progv(isp_vs, f); }
static GLuint isp_tex(int w, int h, GLenum f, int levels, GLenum filter)
{
	GLuint t;
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	glTexStorage2D(GL_TEXTURE_2D, levels, f, w, h);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, levels > 1 ? GL_LINEAR_MIPMAP_LINEAR : filter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	return t;
}
static GLuint isp_fbo(GLuint t)
{
	GLuint f;
	glGenFramebuffers(1, &f);
	glBindFramebuffer(GL_FRAMEBUFFER, f);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
	return f;
}
static void isp_bind(GLuint p, const char *name, int unit, GLuint t)
{
	glActiveTexture(GL_TEXTURE0 + unit);
	glBindTexture(GL_TEXTURE_2D, t);
	glUniform1i(glGetUniformLocation(p, name), unit);
}
#define ISP_U(p, n) glGetUniformLocation(p, n)

/* where a tuning zone lo..hi ends and the next one begins the numbers are blended: weight of zone i for v */
static double isp_zone(double v, double lo, double hi, double phi, double nlo)
{
	if (v >= lo && v <= hi) return 1;
	if (v < lo) return phi < 0 ? 1 : v <= phi ? 0 : (v - phi) / (lo - phi);
	return nlo < 0 ? 1 : v >= nlo ? 0 : (nlo - v) / (nlo - hi);
}
/* weight of the entry with these zones among all n; zones sorted, entries of one brightness together */
#define ISP_WEIGH(T, arr, n, i, lux, cct) ({ double pl = -1, nl = -1, pk = -1, nk = -1; \
	for (int j_ = 0; j_ < (n); j_++) { const T *z = &(arr)[j_]; const T *a_ = &(arr)[i]; \
		if (z->lux1 < a_->lux0 && z->lux1 > pl) pl = z->lux1; if (z->lux0 > a_->lux1 && (nl < 0 || z->lux0 < nl)) nl = z->lux0; \
		if (z->lux0 == a_->lux0) { if (z->k1 < a_->k0 && z->k1 > pk) pk = z->k1; if (z->k0 > a_->k1 && (nk < 0 || z->k0 < nk)) nk = z->k0; } } \
	isp_zone(lux, (arr)[i].lux0, (arr)[i].lux1, pl, nl) * isp_zone(cct, (arr)[i].k0, (arr)[i].k1, pk, nk); })

static void isp_tune(struct isp *s)
{
	const struct tune *t = &tunes[s->c->idx];
	double w = 0, m[9] = { 0 };
	for (int i = 0; i < t->ncc; i++) {
		double k = ISP_WEIGH(struct tn_cc, t->cc, t->ncc, i, s->lux, s->cct);
		if (k <= 0) continue;
		w += k;
		for (int j = 0; j < 9; j++) m[j] += k * t->cc[i].m[j];
	}
	for (int j = 0; j < 9; j++) s->l.cc[j] = w > 0 ? m[j] / w : j % 4 == 0;
	if (fabs(s->lx - s->lux) < 3 && fabs(s->ly - s->cct) < 100 && s->lx) return;
	s->lx = s->lux; s->ly = s->cct;
	static float ls[13 * 17 * 3], ga[257];
	memset(ls, 0, sizeof ls);
	w = 0;
	for (int i = 0; i < t->nls; i++) {
		double k = ISP_WEIGH(struct tn_ls, t->ls, t->nls, i, s->lux, s->cct);
		if (k <= 0) continue;
		w += k;
		for (int j = 0; j < 221; j++) for (int c = 0; c < 3; c++) ls[3 * j + c] += k * t->ls[i].v[c][j] / 4096;
	}
	for (int j = 0; j < 663; j++) ls[j] = w > 0 ? ls[j] / w : 1;
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, s->ls);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 17, 13, GL_RGB, GL_FLOAT, ls);
	memset(ga, 0, sizeof ga);
	w = 0;
	for (int i = 0; i < t->nga; i++) {
		double k = isp_zone(s->lux, t->ga[i].lux0, t->ga[i].lux1, i ? t->ga[i - 1].lux1 : -1, i + 1 < t->nga ? t->ga[i + 1].lux0 : -1);
		w += k;
		for (int j = 0; j < 257; j++) ga[j] += k * t->ga[i].v[j] / 1023;
	}
	for (int j = 0; j < 257; j++) ga[j] /= w > 0 ? w : 1;
	glBindTexture(GL_TEXTURE_2D, s->ga);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 257, 1, GL_RED, GL_FLOAT, ga);
}

#ifndef ISP_BLANK
#define ISP_BLANK 2                             /* the front sensor counts its pause in half lines */
#endif
static double isp_first;                       /* what isp_prime asked for */
static double isp_seen[2];                       /* the exposure each camera had last: it starts with that */
static int isp_open(struct isp *s, struct cam *c, EGLDisplay dpy)
{
	double kwr = s->wr, kwb = s->wb, kcct = s->cct, km = s->max_ms;
	memset(s, 0, sizeof *s);
	s->c = c; s->dpy = dpy;
	s->w = c->m->w; s->h = c->m->h;
	s->sw = s->w / 2; s->sh = s->h / 2;
	s->bggr = c->idx == 0;
	PFNEGLCREATEIMAGEKHRPROC mk = (void *)eglGetProcAddress("eglCreateImageKHR");
	PFNGLEGLIMAGETARGETTEXTURE2DOESPROC tt = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");
	for (int i = 0; i < CAM_BUFS; i++) {
		EGLint a[] = { EGL_WIDTH, c->stride, EGL_HEIGHT, s->h, EGL_LINUX_DRM_FOURCC_EXT, ISP_FOURCC_R8, EGL_DMA_BUF_PLANE0_FD_EXT, c->buf[i].fd,
			EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0, EGL_DMA_BUF_PLANE0_PITCH_EXT, c->stride, EGL_NONE };
		s->img[i] = mk(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a);
		if (!s->img[i]) { fprintf(stderr, "isp: the picture buffers cannot be used by the GPU (%x)\n", eglGetError()); return -1; }
		glGenTextures(1, &s->raw[i]);
		glBindTexture(GL_TEXTURE_2D, s->raw[i]);
		tt(GL_TEXTURE_2D, s->img[i]);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	}
	for (int i = 0; i < 2; i++) { s->small[i] = isp_tex(s->sw, s->sh, GL_RGBA16F, 6, GL_LINEAR); s->fsmall[i] = isp_fbo(s->small[i]); }
	s->mw = s->sw >> 5; s->mh = s->sh >> 5; s->lev = 5;
	s->ls = isp_tex(17, 13, GL_RGB16F, 1, GL_LINEAR);
	s->ga = isp_tex(257, 1, GL_R16F, 1, GL_LINEAR);
	glGenBuffers(2, s->pbo);
	for (int i = 0; i < 2; i++) { glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbo[i]); glBufferData(GL_PIXEL_PACK_BUFFER, s->mw * s->mh * 16, NULL, GL_STREAM_READ); }
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	glGenVertexArrays(1, &s->vao);
	s->p_small = isp_prog(isp_f_small);
	s->now = isp_tex(s->sw, s->sh, GL_RGBA16F, 1, GL_LINEAR); s->fnow = isp_fbo(s->now);
	s->p_merge = isp_prog(isp_f_merge);
	s->p_show = isp_prog(isp_f_show);
	s->p_sharp = isp_prog(isp_f_sharp);
	s->sharp = isp_tex(16, 12, GL_R32F, 1, GL_NEAREST); s->fsharp = isp_fbo(s->sharp);
	glGenBuffers(2, s->pbs);
	for (int i = 0; i < 2; i++) { glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbs[i]); glBufferData(GL_PIXEL_PACK_BUFFER, 16 * 12 * 16, NULL, GL_STREAM_READ); }
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	s->afx = s->afy = .5; s->spos[0] = s->spos[1] = -1;
	s->e = isp_seen[c->idx] > 0 ? isp_seen[c->idx] : 20; s->dg = 1; s->lux = 250 + log(s->e / 10) / log(1.03);
	s->wr = kwr > 0 ? kwr : .56; s->wb = kwb > 0 ? kwb : .52; s->cct = kcct > 0 ? kcct : 4600;
	s->max_ms = km > 0 ? km : 33;
	for (int i = 0; i < CAM_BUFS; i++) s->exp[i] = i > 1 && cam_n0 ? isp_first : 0;
	s->l.sat = 1;
	return glGetError() ? -1 : 0;
}
static void isp_close(struct isp *s)
{
	PFNEGLDESTROYIMAGEKHRPROC rm = (void *)eglGetProcAddress("eglDestroyImageKHR");
	glDeleteTextures(CAM_BUFS, s->raw);
	for (int i = 0; i < CAM_BUFS; i++) if (s->img[i]) rm(s->dpy, s->img[i]);
	GLuint t[] = { s->small[0], s->small[1], s->full[0], s->full[1], s->now, s->out, s->ls, s->ga }, f[] = { s->fsmall[0], s->fsmall[1], s->ffull[0], s->ffull[1], s->fnow, s->fout };
	if (s->settled > 4) isp_seen[s->c->idx] = s->e;
	glDeleteTextures(8, t);
	glDeleteFramebuffers(6, f);
	free(s->ref);
	glDeleteBuffers(2, s->pbo);
	glDeleteVertexArrays(1, &s->vao);
	if (s->frd) glDeleteFramebuffers(1, &s->frd);
	if (s->pbp) glDeleteBuffers(1, &s->pbp);
	if (s->pho) glDeleteSync(s->pho);
	glDeleteTextures(1, &s->sharp); glDeleteFramebuffers(1, &s->fsharp); glDeleteBuffers(2, s->pbs);
	double r = s->wr, b = s->wb, k = s->cct, x = s->max_ms;
	memset(s, 0, sizeof *s);
	s->wr = r; s->wb = b; s->cct = k; s->max_ms = x;                            /* the next camera starts with the light we know */
}

/* ---------------------------------------------------------------- white balance
 * What a grey thing looks like (red/green, blue/green) in the lights the tuning names; the first five along daylight and lamps, the others tubes. */
static const struct { double r, b, k; } isp_day[] = { { .4432, .7375, 7500 }, { .477, .6903, 6500 }, { .534, .5775, 5000 }, { .8463, .3695, 2850 }, { 1.0531, .3129, 2300 }, { 1.409, .224, 1850 } },
	isp_tube[] = { { .534, .5775, 5000 }, { .5354, .4501, 4100 }, { .5623, .4504, 3900 }, { .6105, .4648, 3000 }, { .8463, .3695, 2850 } };
static double isp_near(double r, double b, double *qr, double *qb, double *k)      /* distance (logarithmic) to the nearest light, and that light */
{
	double best = 1e9, x = log(r), y = log(b);
	for (int s = 0; s < 2; s++) for (int i = 0; i + 1 < (s ? 5 : 6); i++) {
		double x0 = log(s ? isp_tube[i].r : isp_day[i].r), y0 = log(s ? isp_tube[i].b : isp_day[i].b), k0 = 1 / (s ? isp_tube[i].k : isp_day[i].k);
		double x1 = log(s ? isp_tube[i + 1].r : isp_day[i + 1].r), y1 = log(s ? isp_tube[i + 1].b : isp_day[i + 1].b), k1 = 1 / (s ? isp_tube[i + 1].k : isp_day[i + 1].k);
		double u = ((x - x0) * (x1 - x0) + (y - y0) * (y1 - y0)) / ((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0));
		u = u < 0 ? 0 : u > 1 ? 1 : u;
		double px = x0 + u * (x1 - x0), py = y0 + u * (y1 - y0), d = hypot(x - px, y - py);
		if (d < best) { best = d; *qr = exp(px); *qb = exp(py); *k = 1 / (k0 + u * (k1 - k0)); }
	}
	return best;
}
static void isp_measure(struct isp *s, const float *v, double e0)
{
	int n = s->mw * s->mh;
	double sy = 0, sw = 0, gr = 0, gb = 0, gw = 0, ar = 0, ag = 0, ab = 0;
	int clip = 0;
	for (int i = 0; i < n; i++) {
		const float *p = v + 4 * i;
		double fx = (i % s->mw + .5) / s->mw - s->afx, fy = (i / s->mw + .5) / s->mh - s->afy, w = s->fmr > 0 ? .03 + exp(-(fx * fx + fy * fy) / (.18 * s->fmr * s->fmr)) : .3 + exp(-(fx * fx + fy * fy) / .12);
		double y = .25 * p[0] / s->wr + .5 * p[1] + .25 * p[2] / s->wb;
		if (p[3] > .97) clip++;
		sy += w * (y > 1 ? 1 : y); sw += w;
		if (p[3] > .9 || p[1] < .004 * (s->dg > 1 ? 1 : 2)) continue;
		ar += p[0]; ag += p[1]; ab += p[2];
		double q, u, k, d = isp_near(p[0] / p[1], p[2] / p[1], &q, &u, &k), g = exp(-d * d / (2 * .07 * .07)) * sqrt(p[1]);
		gr += g * log(p[0] / p[1]); gb += g * log(p[2] / p[1]); gw += g;
	}
	s->mean = sy / sw;
	/* white balance: the average of what may be grey, drawn to the nearest light; with little of it, the light nearest to the average of all */
	double r = 0, b = 0, q, u, k;
	if (gw > .01 * n * .1) { r = exp(gr / gw); b = exp(gb / gw); }
	else if (ag > 0) { r = ar / ag; b = ab / ag; }
	if (r > 0 && b > 0) {
		isp_near(r, b, &q, &u, &k);
		double tr = exp(.85 * log(r) + .15 * log(q)), tb = exp(.85 * log(b) + .15 * log(u)), a = s->settled < 6 ? .6 : .08;
		if (gw <= .001 * n) { tr = q; tb = u; }
		s->wr = exp((1 - a) * log(s->wr) + a * log(tr)); s->wb = exp((1 - a) * log(s->wb) + a * log(tb));
		s->cct = 1 / ((1 - a) / s->cct + a / k);
	}
	/* exposure: the picture's average to 0.2 of full, less when much of it is burnt out */
	double burnt = (double)clip / n, goal = .2 * exp2(s->evc) * (1 - fmin(.45, burnt * 1.6));
	if (e0 <= 0 || s->mean <= 1e-5) return;
	double want = e0 * goal / s->mean, top = s->max_ms * 15.5 * 4, low = .05;
	want = want > top ? top : want < low ? low : want;
	double d = log(want / s->e);
	if (s->settled < 8 || fabs(d) > .06) s->e *= exp(d * (s->settled < 8 ? .85 : .25));
	s->lux += (250 + log(s->e / 10) / log(1.03) - s->lux) * (s->settled < 8 ? 1 : .2);
	s->settled++;
}
/* exposure s->e as sensor registers; keeps to whole half waves of the 50 Hz mains when that is possible. Returns their number. */
static int isp_regs(struct isp *s, struct reg *r, double *real)
{
	const struct cam_mod *m = s->c->m;
	double line = 1000. / 30 / m->fll, ms = s->e, g = 1, top = fmin(s->max_ms, s->e > 150 ? 50 : s->e > 100 ? 40 : 33);       /* dark: fewer pictures with more light each */
	if (ms > 10) { double k = floor(fmin(ms, top) / 10 + 1e-6); ms = k * 10; g = s->e / ms; }
	if (g > 15.5 && top < 34) { ms = top - 16 * line; g = s->e / ms; }
	if (g > 15.5) g = 15.5;
	if (g < 1) g = 1;
	int n = 0, lines = lround(ms / line);
	if (lines < 4) lines = 4;
	int rows = m->fll;                                                      /* how long a picture is */
	if (lines > rows - 16) { if (top > 34) rows = lines + 16; else lines = rows - 16; }
	if (s->c->idx == 0) {
		int a = lround(g * 128);
		r[n++] = (struct reg){ 0x3208, 0x01, 0 };                       /* all of them count from the same picture on */
		r[n++] = (struct reg){ 0x380e, rows >> 8, 0 }; r[n++] = (struct reg){ 0x380f, rows & 255, 0 };
		r[n++] = (struct reg){ 0x3500, lines >> 16 & 255, 0 }; r[n++] = (struct reg){ 0x3501, lines >> 8 & 255, 0 }; r[n++] = (struct reg){ 0x3502, lines & 255, 0 };
		r[n++] = (struct reg){ 0x3508, a >> 8, 0 }; r[n++] = (struct reg){ 0x3509, a & 255, 0 };
		r[n++] = (struct reg){ 0x3208, 0x11, 0 }; r[n++] = (struct reg){ 0x3208, 0xa1, 0 };
		*real = lines * line * a / 128;
	} else {
		int a = lround(g * 16), x = lines * 2;
		r[n++] = (struct reg){ 0xfd, 1, 0 }; r[n++] = (struct reg){ 2, x >> 16 & 255, 0 }; r[n++] = (struct reg){ 3, x >> 8 & 255, 0 }; r[n++] = (struct reg){ 4, x & 255, 0 };
		int more = 0xd0 + (rows - m->fll) * ISP_BLANK;
		r[n++] = (struct reg){ 5, more >> 8 & 255, 0 }; r[n++] = (struct reg){ 6, more & 255, 0 };
		r[n++] = (struct reg){ 0x24, a, 0 }; r[n++] = (struct reg){ 1, 1, 0 };
		*real = lines * line * a / 16;
	}
	s->dg = s->e / *real;
	return n;
}
/* before cam_open: the camera's first pictures are taken with the exposure it had last */
static void isp_prime(int idx, double max_ms)
{
	static struct isp t; static struct cam c;
	memset(&t, 0, sizeof t);
	c.m = &cam_mods[idx]; c.idx = idx; t.c = &c; t.max_ms = max_ms;
	t.e = isp_seen[idx] > 0 ? isp_seen[idx] : 20;
	cam_n0 = isp_regs(&t, cam_r0, &isp_first);
}
/* ask for the next picture with the exposure wanted now */
static int isp_next(struct isp *s)
{
	struct reg r[24];
	double real;
	int n = isp_regs(s, r, &real);
	s->exp[(s->c->req + 1) % CAM_BUFS] = real;
	return cam_queue(s->c, r, n);
}

static void isp_look(struct isp *s)
{
	s->l.wb[0] = 1 / s->wr; s->l.wb[1] = 1; s->l.wb[2] = 1 / s->wb;
	isp_tune(s);
}
static void isp_look_u(struct isp *s, GLuint p, const float *wb)
{
	glUniform3fv(ISP_U(p, "wb"), 1, wb);
	glUniformMatrix3fv(ISP_U(p, "cc"), 1, GL_TRUE, s->l.cc);
	double g = s->dg < 1 ? 1 : s->dg > 4.5 ? 4.5 : s->dg;
	glUniform1f(ISP_U(p, "gain"), g);
	glUniform1f(ISP_U(p, "sat"), s->l.sat);
	isp_bind(p, "ga", 3, s->ga);
}
static double isp_noise(struct isp *s, int buf)      /* how much noise the picture has, against the square root of its brightness */
{
	double line = s->exp[buf] > 0 ? s->exp[buf] : s->e, g = line / fmin(s->max_ms, line > 150 ? 50 : line > 100 ? 40 : 33);
	return (s->c->idx ? .009 : .0063) * sqrt(g < 1 ? 1 : g);
}
static void isp_sharp(struct isp *s, int k)
{
	GLuint p = s->p_sharp;
	s->shv = -1;
	if (s->n >= 1) {
		glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbs[!k]);
		const float *v = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, 16 * 12 * 16, GL_MAP_READ_BIT);
		if (v) { double a = 0; for (int i = 0; i < 192; i++) a += v[4 * i]; s->shv = a / 192; glUnmapBuffer(GL_PIXEL_PACK_BUFFER); }
	}
	glBindFramebuffer(GL_FRAMEBUFFER, s->fsharp);
	glViewport(0, 0, 16, 12);
	glUseProgram(p);
	isp_bind(p, "s", 0, s->small[s->cur]);
	float w = .3, x = s->afx - w / 2, y = s->afy - w / 2;
	x = x < 0 ? 0 : x > 1 - w ? 1 - w : x; y = y < 0 ? 0 : y > 1 - w ? 1 - w : y;
	glUniform4f(ISP_U(p, "part"), x, y, w, w);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbs[k]);
	glReadPixels(0, 0, 16, 12, GL_RGBA, GL_FLOAT, NULL);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
}
/* ---------------------------------------------------------------- autofocus: the sharpest place of the lens
 * The lens goes from far to near in steps of 50, two pictures each; a sharpness value belongs to where the lens was three pictures ago.
 * When it has clearly passed the best place it looks around that in steps of 16 and stays at the top of a parabola through the best three. */
#define AF_FAR 100
#define AF_NEAR 700
static void isp_af_go(struct isp *s) { if (s->c->hact) { s->af = 1; s->af_n = 0; s->af_wait = 0; s->af_at = AF_FAR; } }
static void isp_af_point(struct isp *s, float x, float y) { s->afx = x; s->afy = y; isp_af_go(s); }
static double isp_af_top(struct isp *s, int *top)
{
	int b = 0;
	for (int i = 1; i < s->af_n; i++) if (s->af_v[i] > s->af_v[b]) b = i;
	*top = b;
	double x = s->af_p[b];
	if (b > 0 && b < s->af_n - 1 && s->af_v[b - 1] > 0 && s->af_v[b + 1] > 0) {
		double l = log(s->af_v[b - 1]), m = log(s->af_v[b]), r = log(s->af_v[b + 1]), d = l - 2 * m + r;
		if (d < -1e-6) x += .5 * (l - r) / d * (s->af_p[b + 1] - s->af_p[b]);
	}
	return x;
}
static void isp_af(struct isp *s)
{
	if (!s->c->hact || s->shv < 0) return;
	if (!s->af) {
		if (s->settled < 9) return;
		if (!s->af_ok) { isp_af_go(s); return; }
		/* something else is in front of the camera now, and it stands still again */
		double d = fabs(log(s->shv / s->af_ref)), e = fabs(log(s->e / s->af_mean)), q = fabs(log(s->shv / (s->af_best > 0 ? s->af_best : 1)));
		s->af_best = s->shv;
		if (d < .45 && e < .35) { s->af_wait = s->af_still = 0; return; }
		s->af_wait++;
		s->af_still = q < .06 ? s->af_still + 1 : 0;
		if (s->af_wait > 12 && s->af_still > 5) isp_af_go(s);
		return;
	}
	int step = s->af == 1 ? 50 : 16, w = s->af_wait++;
	if (s->af == 3) { if (w >= 5) { s->af = 0; s->af_ok = 1; s->af_ref = s->af_best = s->shv; s->af_mean = s->e; s->af_wait = s->af_still = 0; } return; }
	if (w >= 4 && !(w & 1) && s->af_n < 40) { s->af_p[s->af_n] = s->af_at + (w / 2 - 2) * step; s->af_v[s->af_n++] = s->shv; }        /* where it was sent at w - 4, seen from w - 2 on */
	int top, last = s->af_at + (w / 2 - 2) * step, end = s->af == 1 ? last >= AF_NEAR : s->af_n >= 6;
	if (!(w & 1) && s->af_n > 3) {
		double x = isp_af_top(s, &top);
		if (s->af == 1 && s->af_n - 1 - top >= 2 && s->af_v[s->af_n - 1] < .8 * s->af_v[top]) end = 1;
		if (end && s->af == 1) { s->af = 2; s->af_n = 0; s->af_wait = 0; s->af_at = lround(x) - 40; cam_lens(s->c, s->lens = s->af_at - 30); return; }
		if (end) { cam_lens(s->c, s->lens = lround(x)); s->af = 3; s->af_wait = 0; return; }
	}
	if (!(w & 1)) cam_lens(s->c, s->lens = s->af_at + w / 2 * step);
}
/* the picture in buffer buf: small colour picture, measured */
static void isp_frame(struct isp *s, int buf)
{
	GLuint p = s->p_small;
	isp_look(s);
	glDisable(GL_BLEND); glDisable(GL_SCISSOR_TEST);
	glBindVertexArray(s->vao);
	glBindFramebuffer(GL_FRAMEBUFFER, s->fnow);
	glViewport(0, 0, s->sw, s->sh);
	glUseProgram(p);
	isp_bind(p, "raw", 0, s->raw[buf]);
	isp_bind(p, "ls", 1, s->ls);
	glUniform1f(ISP_U(p, "bl"), 64. / 1023);
	glUniform1i(ISP_U(p, "bggr"), s->bggr);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	double a = s->exp[buf], b = s->have ? s->exp[s->last] : 0, n = isp_noise(s, buf), k0 = a > 0 && b > 0 ? a / b : 1;
	p = s->p_merge;
	glBindFramebuffer(GL_FRAMEBUFFER, s->fsmall[!s->cur]);
	glUseProgram(p);
	isp_bind(p, "now", 0, s->now);
	isp_bind(p, "old", 1, s->small[s->cur]);
	glUniform1f(ISP_U(p, "noise"), n);
	glUniform1f(ISP_U(p, "scale"), k0);
	glUniform1f(ISP_U(p, "keep"), s->have && k0 > .5 && k0 < 2 ? s->grainy ? .75 : n > .01 ? .9 : .8 : 0);
	glUniform1i(ISP_U(p, "grainy"), s->grainy);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	s->last = buf;
	s->cur = !s->cur;
	s->have = 1;
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, s->small[s->cur]);
	glGenerateMipmap(GL_TEXTURE_2D);
	/* the numbers of the picture before are ready by now */
	int k = s->n & 1;
	if (s->n >= 1) {
		glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbo[!k]);
		const float *v = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, s->mw * s->mh * 16, GL_MAP_READ_BIT);
		if (v) { isp_measure(s, v, s->pexp[!k]); glUnmapBuffer(GL_PIXEL_PACK_BUFFER); }
	}
	if (!s->frd) glGenFramebuffers(1, &s->frd);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, s->frd);
	glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->small[s->cur], s->lev);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbo[k]);
	glReadPixels(0, 0, s->mw, s->mh, GL_RGBA, GL_FLOAT, NULL);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	s->pexp[k] = s->exp[buf];
	if (s->c->hact) { isp_sharp(s, k); isp_af(s); }
	s->n++;
}
struct isp_view { float x, y, w, h; int mirror; float dim; GLuint lut; float lutk; };      /* the part of the picture, 0..1 */
/* the newest picture into the bound framebuffer at vx vy vw vh (from the bottom left) */
static void isp_show(struct isp *s, const struct isp_view *v, int vx, int vy, int vw, int vh)
{
	GLuint p = s->p_show;
	if (!s->have) return;
	glBindVertexArray(s->vao);
	glViewport(vx, vy, vw, vh);
	glUseProgram(p);
	isp_bind(p, "s", 0, s->small[s->cur]);
	isp_bind(p, "lut", 4, v->lut);
	glUniform1f(ISP_U(p, "lutk"), v->lut ? v->lutk : 0);
	isp_look_u(s, p, s->l.wb);
	glUniform4f(ISP_U(p, "crop"), v->mirror ? v->x + v->w : v->x, v->y, v->mirror ? -v->w : v->w, v->h);
	double n = isp_noise(s, s->last);
	glUniform1f(ISP_U(p, "sharp"), 1.2 / (1 + n * (s->grainy ? 60 : 40)));
	glUniform1f(ISP_U(p, "grain"), s->grainy ? 0 : n);
	glUniform1f(ISP_U(p, "dim"), v->dim);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
/* ---------------------------------------------------------------- photos: isp_photo_base with the first picture, isp_photo_add with the next ones, isp_photo_begin
 * The hand moves meanwhile: the middle of the small picture says by how much (whole cells of 2 x 2, so the colours stay in place). */
#define AL_W 512
#define AL_H 384
static unsigned char *isp_peek(struct isp *s)                /* the middle of the newest small picture, brightness as the square root */
{
	static _Float16 px[AL_W * AL_H * 4];
	unsigned char *o = malloc(AL_W * AL_H);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, s->fnow);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	glPixelStorei(GL_PACK_ALIGNMENT, 4);
	glReadPixels((s->sw - AL_W) / 2, (s->sh - AL_H) / 2, AL_W, AL_H, GL_RGBA, GL_HALF_FLOAT, px);
	for (int i = 0; o && i < AL_W * AL_H; i++) { float v = px[4 * i + 1]; v = v < 0 ? 0 : v > 1 ? 1 : v; o[i] = 255 * sqrtf(v) + .5f; }
	return o;
}
static long isp_sad(const unsigned char *a, const unsigned char *b, int dx, int dy, int st, int m)      /* how different b moved by dx dy is */
{
	long e = 0;
	for (int y = m; y < AL_H - m; y += st) {
		const unsigned char *p = a + y * AL_W, *q = b + (y + dy) * AL_W + dx;
		unsigned r = 0;
		for (int x = m; x < AL_W - m; x++) r += p[x] > q[x] ? p[x] - q[x] : q[x] - p[x];
		e += r;
	}
	return e;
}
static void isp_moved(const unsigned char *a, const unsigned char *b, int *mx, int *my)
{
	int bx = 0, by = 0;
	long best = isp_sad(a, b, 0, 0, 8, 40);
	for (int step = 8; step; step >>= 1) {                /* wide first, then finer round the best */
		int cx = bx, cy = by, n = step == 8 ? 4 : 1;
		for (int y = -n; y <= n; y++) for (int x = -n; x <= n; x++) {
			int dx = cx + x * step, dy = cy + y * step;
			if (abs(dx) > 40 || abs(dy) > 40 || (!x && !y)) continue;
			long e = isp_sad(a, b, dx, dy, 8, 40);
			if (e < best) { best = e; bx = dx; by = dy; }
		}
	}
	*mx = bx; *my = by;
}
static void isp_full(struct isp *s, int buf, int mx, int my)
{
	GLuint p = s->p_full;
	glDisable(GL_BLEND); glDisable(GL_SCISSOR_TEST);
	glBindVertexArray(s->vao);
	glBindFramebuffer(GL_FRAMEBUFFER, s->ffull[!s->fc]);
	glViewport(0, 0, s->w, s->h);
	glUseProgram(p);
	isp_bind(p, "raw", 0, s->raw[buf]);
	isp_bind(p, "ls", 1, s->ls);
	isp_bind(p, "sum", 2, s->full[s->fc]);
	glUniform1f(ISP_U(p, "bl"), 64. / 1023);
	glUniform1i(ISP_U(p, "bggr"), s->bggr);
	glUniform2f(ISP_U(p, "size"), s->w, s->h);
	glUniform3fv(ISP_U(p, "wb"), 1, s->fw);
	glUniform2i(ISP_U(p, "move"), 2 * mx, 2 * my);
	glUniform1i(ISP_U(p, "add"), s->fn > 0);
	glUniform1f(ISP_U(p, "noise"), isp_noise(s, buf));
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	s->fc = !s->fc; s->fn++;
}
static double isp_base_exp;
static int isp_photo_base(struct isp *s, int buf)            /* returns how many more pictures are good to have: the darker the more */
{
	if (!s->full[0]) {
		for (int i = 0; i < 2; i++) { s->full[i] = isp_tex(s->w, s->h, GL_RG16F, 1, GL_NEAREST); s->ffull[i] = isp_fbo(s->full[i]); }
		s->out = isp_tex(s->w, s->h, GL_RGBA8, 1, GL_NEAREST); s->fout = isp_fbo(s->out);
		s->p_full = isp_prog(isp_f_full);
		s->p_demo = isp_prog(isp_f_demo);
	}
	double n = isp_noise(s, buf);
	int more = n < .0065 ? 0 : n < .009 ? 2 : n < .014 ? 4 : 6;
	s->fn = 0;
	memcpy(s->fw, s->l.wb, sizeof s->fw);
	free(s->ref); s->ref = more ? isp_peek(s) : NULL;
	isp_base_exp = s->exp[buf];
	isp_full(s, buf, 0, 0);
	return more;
}
static void isp_photo_add(struct isp *s, int buf)            /* after isp_frame with the same buffer */
{
	int mx = 0, my = 0;
	if (!s->ref || fabs(s->exp[buf] / (isp_base_exp > 0 ? isp_base_exp : 1) - 1) > .03) return;
	unsigned char *o = isp_peek(s);
	if (o) isp_moved(s->ref, o, &mx, &my);
	free(o);
	isp_full(s, buf, mx, my);
	if (getenv("CAM_DEBUG")) fprintf(stderr, "isp: picture %d moved %d %d\n", s->fn, mx, my);
}
/* the sum as RGBA rows from the top, on its way to the memory, *w x *h. v: which part, mirrored or not. */
static void isp_photo_begin(struct isp *s, const struct isp_view *v, int *w, int *h)
{
	int x0 = lround(v->x * s->w), y0 = lround(v->y * s->h);
	*w = (int)lround(v->w * s->w) & ~1; *h = (int)lround(v->h * s->h) & ~1;
	glDisable(GL_BLEND); glDisable(GL_SCISSOR_TEST);
	glBindVertexArray(s->vao);
	glBindFramebuffer(GL_FRAMEBUFFER, s->fout);
	glViewport(0, 0, *w, *h);
	GLuint p = s->p_demo;
	glUseProgram(p);
	isp_bind(p, "m", 0, s->full[s->fc]);
	isp_bind(p, "s", 1, s->small[s->cur]);
	isp_bind(p, "lut", 4, v->lut);
	glUniform1f(ISP_U(p, "lutk"), v->lut ? v->lutk : 0);
	glUniform1i(ISP_U(p, "bggr"), s->bggr);
	glUniform3fv(ISP_U(p, "wbs"), 1, s->fw);
	glUniform4f(ISP_U(p, "part"), x0 & ~1, y0 & ~1, 0, 0);
	double n = isp_noise(s, s->last);
	glUniform1f(ISP_U(p, "noise"), n);
	glUniform1f(ISP_U(p, "sharp"), 1.0 / (1 + n * 80 / sqrt(s->fn)));
	static const float one[3] = { 1, 1, 1 };
	isp_look_u(s, p, one);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	if (!s->pbp) { glGenBuffers(1, &s->pbp); glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbp); glBufferData(GL_PIXEL_PACK_BUFFER, (size_t)s->w * s->h * 4, NULL, GL_STREAM_READ); }
	glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbp);
	glPixelStorei(GL_PACK_ALIGNMENT, 4);
	glReadPixels(0, 0, *w, *h, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	if (s->pho) glDeleteSync(s->pho);
	s->pho = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	glFlush();
	s->fn = 0;
}
/* the photo of isp_photo_begin, malloc'ed; NULL while the GPU is still at it (wait: until it is done) */
static unsigned char *isp_photo_end(struct isp *s, int w, int h, int mirror, int wait)
{
	if (!s->pho) return NULL;
	GLenum e = glClientWaitSync(s->pho, 0, wait ? 2000000000ull : 0);
	if (e == GL_TIMEOUT_EXPIRED) return NULL;
	glDeleteSync(s->pho); s->pho = 0;
	size_t n = (size_t)w * h * 4;
	unsigned char *o = malloc(n);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, s->pbp);
	const void *m = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, n, GL_MAP_READ_BIT);
	if (o && m) memcpy(o, m, n);
	if (m) glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	if (!m) { free(o); return NULL; }
	if (o && mirror) for (int y = 0; y < h; y++) {
		uint32_t *r = (uint32_t *)o + (size_t)y * w;
		for (int a = 0, b = w - 1; a < b; a++, b--) { uint32_t t = r[a]; r[a] = r[b]; r[b] = t; }
	}
	return o;
}
static unsigned char *isp_photo(struct isp *s, int buf, const struct isp_view *v, int *w, int *h)
{
	isp_photo_base(s, buf);
	isp_photo_begin(s, v, w, h);
	return isp_photo_end(s, *w, *h, v->mirror, 1);
}
