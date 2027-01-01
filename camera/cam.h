/* Camera access for the Xiaomi Pad 8: drives Qualcomm's camera kernel driver (sensor, CSI PHY, IFE raw port) directly, without the closed
 * CamX. Frames are the sensor's raw 10 bit Bayer pictures in dma-bufs; isp.h turns them into colour on the GPU. */
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <signal.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>
#ifndef BIT
#define BIT(n) (1u << (n))
#endif
enum { CAMERA_SENSOR_I2C_TYPE_BYTE = 1, CAMERA_SENSOR_I2C_TYPE_WORD };       /* the kernel keeps these to itself */
#include <stddef.h>
#include <linux/dma-buf.h>
#include <linux/videodev2.h>
#include <media/cam_defs.h>
#include <media/cam_isp.h>
#include <media/cam_req_mgr.h>
#include <media/cam_sensor.h>
#include <media/cam_sync.h>
#include "regs.h"

#define CAM_BUFS 6
#define NREG(a) (int)(sizeof(a) / sizeof *(a))
struct cam_pw { unsigned short type, ms; unsigned val; };
struct cam_mod {
	const char *name;
	int phy, lanes, lane_assign, addr_word;
	unsigned id_reg, id, id_word;
	const struct reg *init, *mode, *on, *off;
	int ninit, nmode, non, noff, w, h, fll, llp;
	int64_t rate;                                   /* bits per second of one lane */
	struct cam_pw up[6], down[6];
};
static const struct reg back_on[] = { { 0x100, 1, 0 } }, back_off[] = { { 0x100, 0, 0 } };
/* the numbers (power steps with their waits, lanes, clocks) are from the sensor module files too; types: 0 clock 1 VANA 2 VDIG 3 VIO 8 reset 13 BOB */
static const struct cam_mod cam_mods[2] = {
	{ "back OV13B10", 3, 4, 0x3210, 1, 0x300b, 0x0d42, 1, back_init, back_full, back_on, back_off, NREG(back_init), NREG(back_full), 1, 1,
		4208, 3120, 3196, 1176, 1120000000, { { 13, 1, 3328000 }, { 1, 0, 2800000 }, { 2, 0, 1200000 }, { 3, 0, 1800000 }, { 0, 10, 19200000 }, { 8, 2, 1 } },
		{ { 0, 0, 0 }, { 8, 2, 0 }, { 3, 0, 0 }, { 2, 0, 0 }, { 1, 0, 0 }, { 13, 0, 0 } } },
	{ "front OV08D10", 4, 2, 0x10, 0, 0, 0x5608, 1, NULL, front_full, front_on, front_off, 0, NREG(front_full), NREG(front_on), NREG(front_off),
		3264, 2448, 2608, 460, 1440000000, { { 3, 1, 1 }, { 1, 0, 1 }, { 2, 5, 1 }, { 8, 1, 1 }, { 0, 8, 19200000 } },
		{ { 0, 2, 0 }, { 8, 2, 0 }, { 2, 0, 0 }, { 1, 0, 0 }, { 3, 0, 0 } } },
};

struct cam_mem { uint32_t h; int fd; size_t len; void *p; };
struct cam {
	const struct cam_mod *m;
	int idx, crm, sync, isp, phy, sen, act;             /* device nodes */
	int32_t mmu, cdm, ses, hsen, hisp, hphy, hact, link;
	struct cam_mem buf[CAM_BUFS], cmd;
	int32_t fence[CAM_BUFS];
	int64_t req, done;                              /* last request asked for, last one that came */
	int stride, streaming;
	struct cam_mem pool[64];
	int npool;
};

/* The lamps: white light next to the camera while it is in use, and the torch. A small process holds them: when the program closes the camera, ends
 * or crashes, the pipe closes and it puts them out. Bytes: 'i' the light on, '0'..'9' the torch from off to full. */
#define LED "/sys/class/leds/"
static int cam_lamp = -1;
static pid_t cam_lamp_pid;
static void lamp_put(const char *f, const char *v) { int d = open(f, O_WRONLY | O_CLOEXEC); if (d >= 0) { if (write(d, v, strlen(v)) < 0) {} close(d); } }
static void lamp_torch(int k)                                    /* 0..9: both diodes, 400 mA each at most */
{
	static const char *const ma[10] = { "0", "45", "90", "135", "180", "220", "265", "310", "355", "400" };
	if (!k) lamp_put(LED "led:switch_2/brightness", "0");
	lamp_put(LED "led:torch_0/brightness", ma[k]); lamp_put(LED "led:torch_1/brightness", ma[k]);
	if (k) { lamp_put(LED "led:switch_2/brightness", "0"); lamp_put(LED "led:switch_2/brightness", "1"); }
}
static void lamp_white(int on) { const char *v = on ? "255" : "0"; lamp_put(LED "red/brightness", v); lamp_put(LED "green/brightness", v); lamp_put(LED "blue/brightness", v); }
static void cam_lamp_open(void)                                  /* before the camera's devices are open: it must not keep them */
{
	int p[2];
	if (cam_lamp >= 0 || pipe2(p, O_CLOEXEC)) return;
	pid_t k = fork();
	if (k < 0) { close(p[0]); close(p[1]); return; }
	if (!k) {
		sigset_t all; char b;
		sigfillset(&all); sigprocmask(SIG_BLOCK, &all, NULL);
		dup2(p[0], 0);
		close_range(3, ~0u, 0);
		int w = 0, t = 0;
		while (read(0, &b, 1) == 1) { if (b == 'i') lamp_white(w = 1); else if (b >= '0' && b <= '9' && t != b - '0') lamp_torch(t = b - '0'); }
		if (w) lamp_white(0);
		if (t) lamp_torch(0);
		_exit(0);
	}
	close(p[0]);
	cam_lamp = p[1]; cam_lamp_pid = k;
}
static void cam_lamp_set(char b) { if (cam_lamp >= 0 && write(cam_lamp, &b, 1) < 0) {} }
static void cam_lamp_close(void)
{
	if (cam_lamp < 0) return;
	close(cam_lamp); cam_lamp = -1;
	waitpid(cam_lamp_pid, NULL, 0);
}

static int cam_ctl(int fd, int op, void *p, int size)
{
	struct cam_control c = { .op_code = op, .size = size ? size : 8, .handle_type = size ? CAM_HANDLE_USER_POINTER : CAM_HANDLE_MEM_HANDLE, .handle = (uint64_t)(uintptr_t)p };
	int r;
	while ((r = ioctl(fd, VIDIOC_CAM_CONTROL, &c)) < 0 && errno == EINTR) ;
	return r < 0 ? -errno : 0;
}
static int cam_sync(struct cam *c, unsigned id, void *p, int size)
{
	struct cam_private_ioctl_arg a = { .id = id, .size = size, .ioctl_ptr = (uint64_t)(uintptr_t)p };
	int r;
	while ((r = ioctl(c->sync, CAM_PRIVATE_IOCTL_CMD, &a)) < 0 && errno == EINTR) ;
	return r < 0 ? -errno : (int)a.result;
}
static int cam_node(const char *cls, const char *name, int nth)
{
	char p[80], n[64];
	for (int i = 0; i < 40; i++) {
		snprintf(p, sizeof p, "/sys/class/video4linux/%s%d/name", cls, i);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		n[0] = 0;
		if (fgets(n, sizeof n, f)) n[strcspn(n, "\n")] = 0;
		fclose(f);
		if (strcmp(n, name) || nth--) continue;
		snprintf(p, sizeof p, "/dev/%s%d", cls, i);
		return open(p, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	}
	return -1;
}
static int cam_alloc(struct cam *c, struct cam_mem *m, size_t len, int flags, int hw)
{
	struct cam_mem_mgr_alloc_cmd a = { .len = (len + 4095) & ~4095ul, .align = 4096, .flags = flags };
	if (hw) { a.mmu_hdls[0] = c->mmu; a.num_hdl = 1; }
	if (hw > 1 && c->cdm != c->mmu) a.mmu_hdls[a.num_hdl++] = c->cdm;
	int r = cam_ctl(c->crm, CAM_REQ_MGR_ALLOC_BUF, &a, sizeof a);
	if (r) { fprintf(stderr, "cam: alloc %zu: %s\n", len, strerror(-r)); return r; }
	m->h = a.out.buf_handle;
	m->fd = a.out.fd;
	m->len = a.len;
	m->p = mmap(NULL, m->len, PROT_READ | PROT_WRITE, MAP_SHARED, m->fd, 0);
	if (m->p == MAP_FAILED) { m->p = NULL; return -errno; }
	return 0;
}
static void cam_free(struct cam *c, struct cam_mem *m)
{
	if (!m->h) return;
	struct cam_mem_mgr_release_cmd r = { .buf_handle = m->h };
	if (m->p) munmap(m->p, m->len);
	if (m->fd > 0) close(m->fd);
	cam_ctl(c->crm, CAM_REQ_MGR_RELEASE_BUF, &r, sizeof r);
	memset(m, 0, sizeof *m);
}
/* Small buffers for packets and commands. The kernel copies them while it handles the call, so they go round. */
static struct cam_mem *cam_small(struct cam *c)
{
	static struct cam_mem none;
	struct cam_mem *m = &c->pool[c->npool++ % 64];
	if (!m->h && cam_alloc(c, m, 8192, CAM_MEM_FLAG_KMD_ACCESS | CAM_MEM_FLAG_UMD_ACCESS | CAM_MEM_FLAG_CMD_BUF_TYPE, 0)) return &none;
	if (m->p) memset(m->p, 0, m->len);
	return m;
}
static int cam_config(struct cam *c, int fd, int32_t dev, struct cam_mem *pkt)
{
	struct cam_config_dev_cmd d = { .session_handle = c->ses, .dev_handle = dev, .packet_handle = pkt->h };
	return cam_ctl(fd, CAM_CONFIG_DEV, &d, sizeof d);
}
static int cam_dev(struct cam *c, int fd, int op, int32_t dev)
{
	struct cam_start_stop_dev_cmd s = { .session_handle = c->ses, .dev_handle = dev };
	return cam_ctl(fd, op, &s, sizeof s);
}
static struct cam_packet *cam_pkt(struct cam_mem *m, int op, int64_t req, int ncmd)
{
	struct cam_packet *p = m->p;
	p->header.op_code = op;
	p->header.request_id = req;
	p->header.size = 4096;
	p->num_cmd_buf = ncmd;
	p->kmd_cmd_buf_index = -1;
	return p;
}
/* a register list as the driver wants it; returns its length */
static int cam_regs(char *o, const struct reg *r, int n, int addr, int data)
{
	char *q = o;
	for (int i = 0; i < n;) {
		struct cam_cmd_i2c_random_wr *w = (void *)q;
		int k = 0, us = 0;
		while (i < n && !us) {
			w->random_wr_payload_flex[k].reg_addr = r[i].a;
			w->random_wr_payload_flex[k++].reg_data = r[i].v;
			us = r[i++].us;
		}
		w->header.count = k;
		w->header.op_code = CAMERA_SENSOR_I2C_OP_RNDM_WR;
		w->header.cmd_type = CAMERA_SENSOR_CMD_TYPE_I2C_RNDM_WR;
		w->header.data_type = data;
		w->header.addr_type = addr;
		q += sizeof w->header + k * sizeof(struct i2c_random_wr_payload);
		if (us) {
			struct cam_cmd_unconditional_wait *t = (void *)q;
			t->cmd_type = CAMERA_SENSOR_CMD_TYPE_WAIT;
			t->op_code = CAMERA_SENSOR_WAIT_OP_HW_UCND;
			t->delay = us;
			q += sizeof *t;
		}
	}
	return q - o;
}
/* register writes; a wait splits the list into several commands */
static int cam_i2c(struct cam *c, int op, int64_t req, const struct reg *r, int n, int nop)
{
	struct cam_mem *pm = cam_small(c);
	if (!pm->p) return -ENOMEM;
	struct cam_packet *p = cam_pkt(pm, op, req, nop ? 0 : 1);
	if (!nop) {
		struct cam_mem *cm = cam_small(c);
		if (!cm->p) return -ENOMEM;
		struct cam_cmd_buf_desc *d = (void *)p->payload;
		int len = cam_regs(cm->p, r, n, c->m->addr_word ? CAMERA_SENSOR_I2C_TYPE_WORD : CAMERA_SENSOR_I2C_TYPE_BYTE, CAMERA_SENSOR_I2C_TYPE_BYTE);
		d->mem_handle = cm->h;
		d->length = len;
		d->size = cm->len;
		d->type = CAM_CMD_BUF_I2C;
	}
	return cam_config(c, c->sen, c->hsen, pm);
}

/* the power steps with their waits, up then down; returns the length */
static int cam_power(char *t, const struct cam_pw *up, int nu, const struct cam_pw *down, int nd)
{
	char *t0 = t;
	for (int k = 0; k < nu + nd; k++) {
		const struct cam_pw *w = k < nu ? &up[k] : &down[k - nu];
		if (k && k != nu && !w->type && !w->val && !w->ms) continue;
		struct cam_cmd_power *o = (void *)t;
		o->count = 1;
		o->cmd_type = k < nu ? CAMERA_SENSOR_CMD_TYPE_PWR_UP : CAMERA_SENSOR_CMD_TYPE_PWR_DOWN;
		o->power_settings[0].power_seq_type = w->type;
		o->power_settings[0].config_val_low = w->val;
		t += sizeof *o;
		struct cam_cmd_unconditional_wait *u = (void *)t;
		u->cmd_type = CAMERA_SENSOR_CMD_TYPE_WAIT;
		u->op_code = CAMERA_SENSOR_WAIT_OP_SW_UCND;
		u->delay = w->ms;
		t += sizeof *u;
	}
	return t - t0;
}
static int cam_probe(struct cam *c)
{
	const struct cam_mod *m = c->m;
	struct cam_mem *pm = cam_small(c), *a = cam_small(c), *b = cam_small(c);
	if (!pm->p || !a->p || !b->p) return -ENOMEM;
	struct cam_packet *p = cam_pkt(pm, CAM_SENSOR_PACKET_OPCODE_SENSOR_PROBE, 0, 2);
	struct cam_cmd_buf_desc *d = (void *)p->payload;
	struct cam_cmd_i2c_info *i = a->p;
	struct cam_cmd_probe *q = (void *)(i + 1);
	i->slave_addr = 0x20;
	i->i2c_freq_mode = 1;
	i->cmd_type = CAMERA_SENSOR_CMD_TYPE_I2C_INFO;
	q->cmd_type = CAMERA_SENSOR_CMD_TYPE_PROBE;
	q->data_type = CAMERA_SENSOR_I2C_TYPE_WORD;
	q->addr_type = m->addr_word ? CAMERA_SENSOR_I2C_TYPE_WORD : CAMERA_SENSOR_I2C_TYPE_BYTE;
	q->reg_addr = m->id_reg;
	q->expected_data = m->id;
	q->camera_id = c->idx;
	d[0] = (struct cam_cmd_buf_desc){ .mem_handle = a->h, .size = a->len, .length = sizeof *i + sizeof *q, .type = CAM_CMD_BUF_LEGACY };
	int len = cam_power(b->p, m->up, 6, m->down, 6);
	d[1] = (struct cam_cmd_buf_desc){ .mem_handle = b->h, .size = b->len, .length = len, .type = CAM_CMD_BUF_I2C };
	return cam_ctl(c->sen, CAM_SENSOR_PROBE_CMD, (void *)(uintptr_t)pm->h, 0);
}

/* The back camera's lens motor (CN3927V, 0 far .. 1023 near). Its packets of the kind "init" are carried out at once. */
static int cam_lens_send(struct cam *c, const struct reg *r, int n, int data, int first)
{
	static const struct cam_pw up[] = { { 13, 0, 3328000 }, { 4, 10, 1 }, { 3, 2, 1 } }, down[] = { { 3, 0, 0 }, { 4, 1, 0 }, { 13, 0, 0 } };
	struct cam_mem *pm = cam_small(c), *im = cam_small(c), *wm = cam_small(c), *rm = cam_small(c);
	if (!pm->p || !im->p || !wm->p || !rm->p) return -ENOMEM;
	struct cam_packet *p = cam_pkt(pm, CAM_ACTUATOR_PACKET_OPCODE_INIT, 0, first ? 3 : 1);
	struct cam_cmd_buf_desc *d = (void *)p->payload;
	if (first) {
		struct cam_cmd_i2c_info *i = im->p;
		i->slave_addr = 0x18; i->i2c_freq_mode = 1; i->cmd_type = CAMERA_SENSOR_CMD_TYPE_I2C_INFO;
		*d++ = (struct cam_cmd_buf_desc){ .mem_handle = im->h, .size = im->len, .length = sizeof *i, .type = CAM_CMD_BUF_LEGACY };
		*d++ = (struct cam_cmd_buf_desc){ .mem_handle = wm->h, .size = wm->len, .length = cam_power(wm->p, up, 3, down, 3), .type = CAM_CMD_BUF_I2C };
	}
	*d = (struct cam_cmd_buf_desc){ .mem_handle = rm->h, .size = rm->len, .length = cam_regs(rm->p, r, n, CAMERA_SENSOR_I2C_TYPE_BYTE, data), .type = CAM_CMD_BUF_I2C };
	return cam_config(c, c->act, c->hact, pm);
}
static int cam_lens(struct cam *c, int pos)
{
	struct reg r = { 3, pos < 0 ? 0 : pos > 1023 ? 1023 : pos, 0 };
	if (!c->hact) return -ENODEV;
	return cam_lens_send(c, &r, 1, CAMERA_SENSOR_I2C_TYPE_WORD, 0);
}
static int cam_lens_open(struct cam *c, struct cam_acquire_dev_cmd *a)
{
	static const struct reg r[] = { { 0xed, 0xab, 100 }, { 2, 1, 0 }, { 2, 0, 0 }, { 6, 132, 100 }, { 7, 1, 100 }, { 8, 85, 100 } };
	*a = (struct cam_acquire_dev_cmd){ .session_handle = c->ses, .handle_type = CAM_HANDLE_USER_POINTER };
	if (c->act < 0) return -ENODEV;
	int e = cam_ctl(c->act, CAM_ACQUIRE_DEV, a, sizeof(struct cam_sensor_acquire_dev));
	if (e) return e;
	c->hact = a->dev_handle;
	return cam_lens_send(c, r, 6, CAMERA_SENSOR_I2C_TYPE_BYTE, 1);
}

static int cam_blob(char **q, int type, const void *d, int n)
{
	*(uint32_t *)*q = type | n << 8;
	memcpy(*q + 4, d, n);
	*q += 4 + ((n + 3) & ~3);
	return n;
}
#define CAM_CMD_SLOT 16384
/* one request to the IFE; the first one (init) has no picture, only clocks and bandwidth */
static int cam_isp(struct cam *c, int64_t req, int i, int init)
{
	struct cam_mem *pm = cam_small(c), *bm = cam_small(c);
	if (!pm->p || !bm->p) return -ENOMEM;
	const struct cam_mod *m = c->m;
	struct cam_packet *p = cam_pkt(pm, 0xf000000 | (init ? 0 : 1), req, 3);
	struct cam_cmd_buf_desc *d = (void *)p->payload;
	/* the kernel writes the port's registers into this buffer */
	d[0] = (struct cam_cmd_buf_desc){ .mem_handle = c->cmd.h, .offset = CAM_CMD_SLOT * (init ? CAM_BUFS : i), .size = CAM_CMD_SLOT, .length = 0, .type = CAM_CMD_BUF_DIRECT, .meta_data = CAM_ISP_PACKET_META_COMMON };
	p->kmd_cmd_buf_index = 0;
	char *q = bm->p;
	struct cam_isp_resource_hfr_config hfr = { .num_ports = 1 };
	hfr.port_hfr_config[0].resource_type = CAM_ISP_IFE_OUT_RES_RDI_0;
	hfr.port_hfr_config[0].subsample_pattern = hfr.port_hfr_config[0].framedrop_pattern = 1;
	cam_blob(&q, CAM_ISP_GENERIC_BLOB_TYPE_HFR_CONFIG, &hfr, sizeof hfr);
	if (init) {
		int64_t bw = (int64_t)c->stride * m->h * 60;                    /* twice what 30 pictures per second need */
		struct cam_isp_clock_config ck = { .num_rdi = 1, .left_pix_hz = 400000000, .right_pix_hz = 400000000 };
		ck.rdi_hz[0] = 400000000;
		cam_blob(&q, CAM_ISP_GENERIC_BLOB_TYPE_CLOCK_CONFIG, &ck, sizeof ck);
		struct cam_isp_csid_clock_config cs = { .csid_clock = 400000000 };
		cam_blob(&q, CAM_ISP_GENERIC_BLOB_TYPE_CSID_CLOCK_CONFIG, &cs, sizeof cs);
		struct cam_isp_bw_config_v2 b = { .num_paths = 1 };
		b.axi_path[0] = (struct cam_axi_per_path_bw_vote){ .usage_data = CAM_ISP_USAGE_RDI, .transac_type = CAM_AXI_TRANSACTION_WRITE, .path_data_type = CAM_AXI_PATH_DATA_IFE_RDI0,
			.camnoc_bw = bw, .mnoc_ab_bw = bw, .mnoc_ib_bw = bw, .ddr_ab_bw = bw, .ddr_ib_bw = bw };
		cam_blob(&q, CAM_ISP_GENERIC_BLOB_TYPE_BW_CONFIG_V2, &b, sizeof b);
	}
	d[1] = (struct cam_cmd_buf_desc){ .mem_handle = bm->h, .size = bm->len, .length = q - (char *)bm->p, .type = CAM_CMD_BUF_GENERIC, .meta_data = CAM_ISP_PACKET_META_GENERIC_BLOB_COMMON };
	/* the decoder's output format is ours to set on this chip: packed, ten bits, for raw port 0 (register 0x510 of the CSID) */
	uint32_t *w = (uint32_t *)((char *)c->cmd.p + CAM_CMD_SLOT * (CAM_BUFS + 1));
	w[0] = 3u << 24 | 1; w[1] = 0x510; w[2] = 1u << 15;
	d[2] = (struct cam_cmd_buf_desc){ .mem_handle = c->cmd.h, .offset = CAM_CMD_SLOT * (CAM_BUFS + 1), .size = CAM_CMD_SLOT, .length = 12, .type = CAM_CMD_BUF_DIRECT, .meta_data = CAM_ISP_PACKET_META_CSID_COMMON };
	p->io_configs_offset = p->patch_offset = 3 * sizeof *d;
	if (!init) {
		struct cam_buf_io_cfg *o = (void *)((char *)p->payload + p->io_configs_offset);
		p->num_io_configs = 1;
		p->patch_offset += sizeof *o;
		o->mem_handle[0] = c->buf[i].h;
		o->planes[0] = (struct cam_plane_cfg){ .width = m->w, .height = m->h, .plane_stride = c->stride, .slice_height = m->h };
		o->format = CAM_FORMAT_MIPI_RAW_10;
		o->bpp = 10;
		o->resource_type = CAM_ISP_IFE_OUT_RES_RDI_0;
		o->fence = c->fence[i];
		o->direction = CAM_BUF_OUTPUT;
		o->subsample_pattern = o->framedrop_pattern = 1;
	}
	return cam_config(c, c->isp, c->hisp, pm);
}
static int cam_phy(struct cam *c)
{
	struct cam_mem *pm = cam_small(c), *bm = cam_small(c);
	if (!pm->p || !bm->p) return -ENOMEM;
	struct cam_packet *p = cam_pkt(pm, 0, 0, 1);
	struct cam_csiphy_info *f = bm->p;
	f->lane_assign = c->m->lane_assign;
	f->lane_cnt = c->m->lanes;
	f->data_rate = c->m->rate;                      /* settle time 0: the kernel works it out from the rate */
	*(struct cam_cmd_buf_desc *)p->payload = (struct cam_cmd_buf_desc){ .mem_handle = bm->h, .size = bm->len, .length = sizeof *f, .type = CAM_CMD_BUF_GENERIC, .meta_data = CAM_CSIPHY_PACKET_META_LANE_INFO };
	return cam_config(c, c->phy, c->hphy, pm);
}
/* ask for picture `req` into its buffer; r: exposure and gain registers for it */
static int cam_queue(struct cam *c, const struct reg *r, int n)
{
	int64_t req = ++c->req;
	int i = req % CAM_BUFS, e;
	struct cam_sync_info s = { .name = "yupei-cam" };
	if (c->fence[i]) { struct cam_sync_info x = { .sync_obj = c->fence[i] }; cam_sync(c, CAM_SYNC_DESTROY, &x, sizeof x); c->fence[i] = 0; }
	if ((e = cam_sync(c, CAM_SYNC_CREATE, &s, sizeof s))) return e;
	c->fence[i] = s.sync_obj;
	struct cam_req_mgr_sched_request q = { .session_hdl = c->ses, .link_hdl = c->link, .req_id = req };
	if ((e = cam_ctl(c->crm, CAM_REQ_MGR_SCHED_REQ, &q, sizeof q))) return e;
	if ((e = cam_isp(c, req, i, 0))) return e;
	return cam_i2c(c, n ? CAM_SENSOR_PACKET_OPCODE_SENSOR_UPDATE : CAM_SENSOR_PACKET_OPCODE_SENSOR_NOP, req, r, n, !n);
}
/* wait for the next picture; returns its buffer, or an error */
static int cam_wait(struct cam *c, int ms)
{
	int64_t req = c->done + 1;
	int i = req % CAM_BUFS;
	struct cam_sync_wait w = { .sync_obj = c->fence[i], .timeout_ms = ms };
	int e = cam_sync(c, CAM_SYNC_WAIT, &w, sizeof w);
	if (e) return e < 0 ? e : -e;
	c->done = req;
	return i;
}
static void cam_cache(struct cam_mem *m, int begin)            /* before and after the CPU reads a picture */
{
	struct dma_buf_sync s = { .flags = (begin ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) | DMA_BUF_SYNC_READ };
	ioctl(m->fd, DMA_BUF_IOCTL_SYNC, &s);
}

/* The kernel driver keeps the ISP's capture unit when a program dies while it opens the camera; the next program then gets a unit that does not
 * work, the one after that a full ISP, and the tablet resets. So a small process keeps the devices open too, and knows the handles through shared
 * memory (the kernel writes them there itself): when the program is gone without cam_close, it puts everything back in order. */
struct cam_keep {
	struct cam_req_mgr_session_info ses;
	struct cam_req_mgr_link_info link;
	struct cam_acquire_dev_cmd sen, act, isp, phy;
	int streaming, closed;
};
static struct cam_keep *cam_kp;
static int cam_guard = -1;
static pid_t cam_guard_pid;
static void cam_undo(struct cam *c)
{
	if (c->streaming) {
		struct cam_req_mgr_flush_info f = { .session_hdl = c->ses, .link_hdl = c->link, .flush_type = CAM_REQ_MGR_FLUSH_TYPE_ALL };
		cam_ctl(c->crm, CAM_REQ_MGR_FLUSH_REQ, &f, sizeof f);
		cam_dev(c, c->isp, CAM_STOP_DEV, c->hisp);      /* before the sensor: a cut-off last picture counts as an error */
		cam_dev(c, c->sen, CAM_STOP_DEV, c->hsen);
		cam_dev(c, c->phy, CAM_STOP_DEV, c->hphy);
	}
	if (c->link) {
		struct cam_req_mgr_link_control l = { .ops = CAM_REQ_MGR_LINK_DEACTIVATE, .session_hdl = c->ses, .num_links = 1, .link_hdls = { c->link } };
		struct cam_req_mgr_unlink_info u = { .session_hdl = c->ses, .link_hdl = c->link };
		cam_ctl(c->crm, CAM_REQ_MGR_LINK_CONTROL, &l, sizeof l);
		cam_ctl(c->crm, CAM_REQ_MGR_UNLINK, &u, sizeof u);
	}
	if (c->hisp) {
		struct cam_release_hw_cmd_v1 h = { .struct_version = 1, .session_handle = c->ses, .dev_handle = c->hisp };
		cam_ctl(c->isp, CAM_RELEASE_HW, &h, sizeof h);
		cam_dev(c, c->isp, CAM_RELEASE_DEV, c->hisp);
	}
	if (c->hphy) cam_dev(c, c->phy, CAM_RELEASE_DEV, c->hphy);
	if (c->hsen) cam_dev(c, c->sen, CAM_RELEASE_DEV, c->hsen);
	if (c->hact) cam_dev(c, c->act, CAM_RELEASE_DEV, c->hact);
}
static void cam_end(struct cam *c)
{
	if (!c->ses) return;
	struct cam_req_mgr_session_info s = { .session_hdl = c->ses };
	cam_ctl(c->crm, CAM_REQ_MGR_DESTROY_SESSION, &s, sizeof s);
}
static void cam_guard_open(struct cam *c)               /* once the devices are open */
{
	int p[2];
	if (!cam_kp) {
		void *m = mmap(NULL, sizeof *cam_kp, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
		if (m == MAP_FAILED) return;
		cam_kp = m;
	}
	memset(cam_kp, 0, sizeof *cam_kp);
	if (pipe2(p, O_CLOEXEC)) return;
	pid_t k = fork();
	if (k < 0) { close(p[0]); close(p[1]); return; }
	if (!k) {
		sigset_t all; char b;
		sigfillset(&all); sigprocmask(SIG_BLOCK, &all, NULL);
		prctl(PR_SET_NAME, "camera-guard");
		int *f[] = { &c->crm, &c->sync, &c->isp, &c->phy, &c->sen, &c->act };
		dup2(p[0], 0);
		for (int i = 0; i < 6; i++) if (*f[i] > 0) *f[i] = fcntl(*f[i], F_DUPFD, 900);
		close_range(3, 899, 0);
		while (read(0, &b, 1) > 0) ;
		struct cam_keep *q = cam_kp;
		if (!q->closed) {
			c->ses = q->ses.session_hdl; c->link = q->link.link_hdl; c->streaming = q->streaming;
			c->hsen = q->sen.dev_handle; c->hact = q->act.dev_handle; c->hisp = q->isp.dev_handle; c->hphy = q->phy.dev_handle;
			cam_undo(c);
			cam_end(c);
		}
		_exit(0);
	}
	close(p[0]);
	cam_guard = p[1]; cam_guard_pid = k;
}
static void cam_guard_close(void)                       /* waits: the devices are free for the next program after it */
{
	if (cam_guard < 0) return;
	cam_kp->closed = 1;
	close(cam_guard); cam_guard = -1;
	waitpid(cam_guard_pid, NULL, 0);
}

static void cam_close(struct cam *c)
{
	cam_undo(c);
	for (int i = 0; i < CAM_BUFS; i++) {
		if (c->fence[i]) { struct cam_sync_info x = { .sync_obj = c->fence[i] }; cam_sync(c, CAM_SYNC_DESTROY, &x, sizeof x); }
		cam_free(c, &c->buf[i]);
	}
	cam_free(c, &c->cmd);
	for (int i = 0; i < 64; i++) cam_free(c, &c->pool[i]);
	cam_end(c);
	if (c->crm > 0) cam_guard_close();
	if (c->crm > 0) cam_lamp_close();               /* while the camera is still ours: the next program lights it again */
	int *f[] = { &c->sen, &c->phy, &c->isp, &c->act, &c->sync, &c->crm };
	for (int i = 0; i < 6; i++) { if (*f[i] > 0) close(*f[i]); *f[i] = -1; }
	memset(c, 0, sizeof *c);
}

static struct reg cam_r0[24]; static int cam_n0;    /* exposure for the first picture (isp_prime) */
#define CAM_TRY(what, x) do { int e_ = (x); if (e_) { fprintf(stderr, "cam: %s: %s\n", what, strerror(-e_)); cam_close(c); return e_; } } while (0)
/* open camera idx (0 back, 1 front); probe_only: just see whether the sensor answers */
static int cam_open(struct cam *c, int idx, int probe_only)
{
	memset(c, 0, sizeof *c);
	c->m = &cam_mods[idx];
	c->idx = idx;
	const struct cam_mod *m = c->m;
	if (!probe_only) cam_lamp_open();
	c->crm = open("/dev/video0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	c->sync = open("/dev/video1", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	c->isp = cam_node("v4l-subdev", "cam-isp", 0);
	c->phy = cam_node("v4l-subdev", (char [32]){ 'c','a','m','-','c','s','i','p','h','y','-','d','r','i','v','e','r', (char)('0' + m->phy) }, 0);
	for (int i = 0; i < 4; i++) {                   /* the nodes come in any order: ask for the slot */
		struct cam_sensor_query_cap sc = { 0 };
		int f = cam_node("v4l-subdev", "cam-sensor-driver", i);
		if (f < 0) break;
		int e_ = cam_ctl(f, CAM_QUERY_CAP, &sc, sizeof sc);         /* this driver writes its answer right here */
		if (getenv("CAM_DEBUG")) fprintf(stderr, "cam: node %d: %d, slot %u, wanted %d\n", i, e_, sc.slot_info, idx);
		if (!e_ && (int)sc.slot_info == idx) { c->sen = f; break; }
		close(f);
	}
	if (c->crm < 0) { int e_ = errno; cam_lamp_close(); cam_close(c); return -e_; }
	CAM_TRY("device nodes", c->crm < 0 || c->sync < 0 || c->isp < 0 || c->phy < 0 || c->sen <= 0 ? -ENODEV : 0);
	struct cam_isp_query_cap_cmd cap = { 0 };
	struct cam_query_cap_cmd qc = { .size = sizeof cap, .handle_type = CAM_HANDLE_USER_POINTER, .caps_handle = (uint64_t)(uintptr_t)&cap };
	CAM_TRY("ISP query", cam_ctl(c->isp, CAM_QUERY_CAP, &qc, sizeof qc));
	c->mmu = cap.device_iommu.non_secure;
	c->cdm = cap.cdm_iommu.non_secure;
	int e = cam_probe(c);
	if (e && e != -EALREADY) CAM_TRY("sensor probe", e);
	if (probe_only) { cam_close(c); return 0; }
	if (idx == 0) c->act = cam_node("v4l-subdev", "cam-actuator-driver", 0);
	cam_guard_open(c);
	static struct cam_keep alone;
	struct cam_keep *K = cam_kp ? cam_kp : &alone;
	memset(K, 0, sizeof *K);
	CAM_TRY("session", cam_ctl(c->crm, CAM_REQ_MGR_CREATE_SESSION, &K->ses, sizeof K->ses));
	c->ses = K->ses.session_hdl;
	K->sen = (struct cam_acquire_dev_cmd){ .session_handle = c->ses, .handle_type = CAM_HANDLE_USER_POINTER };
	CAM_TRY("sensor acquire", cam_ctl(c->sen, CAM_ACQUIRE_DEV, &K->sen, sizeof K->sen));
	c->hsen = K->sen.dev_handle;

	if (idx == 0) {                                 /* without its motor the lens stays far away: still a picture */
		int e_ = cam_lens_open(c, &K->act);
		if (e_) { fprintf(stderr, "cam: lens motor: %s\n", strerror(-e_)); c->hact = K->act.dev_handle = 0; }
	}

	/* the ISP: one raw port of a lite IFE */
	c->stride = ((m->w * 5 / 4) + 63) & ~63;          /* the GPU wants rows of whole 64 bytes */
	K->isp = (struct cam_acquire_dev_cmd){ .session_handle = c->ses, .handle_type = CAM_HANDLE_USER_POINTER, .num_resources = CAM_API_COMPAT_CONSTANT };
	CAM_TRY("ISP acquire", cam_ctl(c->isp, CAM_ACQUIRE_DEV, &K->isp, sizeof K->isp));
	c->hisp = K->isp.dev_handle;
	struct { struct cam_isp_acquire_hw_info h; struct cam_isp_in_port_info_v2 in; } r;
	memset(&r, 0, sizeof r);
	r.h.common_info_version = 0x2000;
	r.h.common_info_size = offsetof(struct cam_isp_acquire_hw_info, data);
	r.h.num_inputs = 1;
	r.h.input_info_version = 0x20000;
	r.h.input_info_size = sizeof r.in;
	r.h.input_info_offset = sizeof r.h - offsetof(struct cam_isp_acquire_hw_info, data);
	struct cam_isp_in_port_info_v2 *in = &r.in;
	in->res_type = CAM_ISP_IFE_IN_RES_PHY_0 + m->phy;
	in->lane_type = CAM_ISP_LANE_TYPE_DPHY;
	in->lane_num = m->lanes;
	in->lane_cfg = m->lane_assign;
	in->dt[0] = 0x2b;
	in->num_valid_vc_dt = 1;
	in->format = CAM_FORMAT_MIPI_RAW_10;
	in->test_pattern = CAM_ISP_PATTERN_BAYER_BGBGBG;
	in->left_stop = m->w - 1;
	in->left_width = m->w;
	in->line_stop = m->h - 1;
	in->height = m->h;
	in->num_out_res = 1;
	in->feature_flag = CAM_ISP_CAN_USE_LITE_MODE;
	in->data[0] = (struct cam_isp_out_port_info_v2){ .res_type = CAM_ISP_IFE_OUT_RES_RDI_0, .format = CAM_FORMAT_MIPI_RAW_10, .width = m->w, .height = m->h };
	struct cam_acquire_hw_cmd_v2 hw = { .struct_version = CAM_ACQUIRE_HW_STRUCT_VERSION_2, .session_handle = c->ses, .dev_handle = c->hisp, .handle_type = CAM_HANDLE_USER_POINTER,
		.data_size = sizeof r, .resource_hdl = (uint64_t)(uintptr_t)&r };
	CAM_TRY("ISP hardware", cam_ctl(c->isp, CAM_ACQUIRE_HW, &hw, sizeof hw));

	struct cam_csiphy_acquire_dev_info pi = { 0 };
	K->phy = (struct cam_acquire_dev_cmd){ .session_handle = c->ses, .handle_type = CAM_HANDLE_USER_POINTER, .num_resources = 1, .resource_hdl = (uint64_t)(uintptr_t)&pi };
	CAM_TRY("PHY acquire", cam_ctl(c->phy, CAM_ACQUIRE_DEV, &K->phy, sizeof K->phy));
	c->hphy = K->phy.dev_handle;
	CAM_TRY("PHY setup", cam_phy(c));

	CAM_TRY("command buffer", cam_alloc(c, &c->cmd, CAM_CMD_SLOT * (CAM_BUFS + 2), CAM_MEM_FLAG_HW_READ_WRITE | CAM_MEM_FLAG_KMD_ACCESS | CAM_MEM_FLAG_UMD_ACCESS | CAM_MEM_FLAG_CMD_BUF_TYPE, 2));
	for (int i = 0; i < CAM_BUFS; i++) CAM_TRY("picture buffer", cam_alloc(c, &c->buf[i], (size_t)c->stride * m->h + 4096, CAM_MEM_FLAG_HW_READ_WRITE | CAM_MEM_FLAG_UMD_ACCESS | CAM_MEM_FLAG_CACHE, 1));
	if (m->ninit) CAM_TRY("sensor start values", cam_i2c(c, CAM_SENSOR_PACKET_OPCODE_SENSOR_INITIAL_CONFIG, 0, m->init, m->ninit, 0));
	CAM_TRY("sensor mode", cam_i2c(c, CAM_SENSOR_PACKET_OPCODE_SENSOR_CONFIG, 0, m->mode, m->nmode, 0));
	CAM_TRY("sensor on", cam_i2c(c, CAM_SENSOR_PACKET_OPCODE_SENSOR_STREAMON, 0, m->on, m->non, 0));
	CAM_TRY("sensor off", cam_i2c(c, CAM_SENSOR_PACKET_OPCODE_SENSOR_STREAMOFF, 0, m->off, m->noff, 0));

	K->link = (struct cam_req_mgr_link_info){ .session_hdl = c->ses, .num_devices = 2, .dev_hdls = { c->hisp, c->hsen } };
	CAM_TRY("link", cam_ctl(c->crm, CAM_REQ_MGR_LINK, &K->link, sizeof K->link));
	c->link = K->link.link_hdl;
	CAM_TRY("ISP setup", cam_isp(c, 0, 0, 1));
	struct cam_req_mgr_link_control lc = { .ops = CAM_REQ_MGR_LINK_ACTIVATE, .session_hdl = c->ses, .num_links = 1, .link_hdls = { c->link } };
	CAM_TRY("link start", cam_ctl(c->crm, CAM_REQ_MGR_LINK_CONTROL, &lc, sizeof lc));
	c->streaming = K->streaming = 1;
	CAM_TRY("PHY start", cam_dev(c, c->phy, CAM_START_DEV, c->hphy));
	CAM_TRY("ISP start", cam_dev(c, c->isp, CAM_START_DEV, c->hisp));
	for (int i = 0; i < CAM_BUFS - 1; i++) CAM_TRY("first requests", cam_queue(c, cam_r0, i ? 0 : cam_n0));
	CAM_TRY("sensor start", cam_dev(c, c->sen, CAM_START_DEV, c->hsen));
	cam_lamp_set('i');
	return 0;
}
