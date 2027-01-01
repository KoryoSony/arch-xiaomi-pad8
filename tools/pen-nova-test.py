#!/usr/bin/env python3
"""pen-nova.h against the original code. usage: pen-nova-test.py libtouchreport_alg.so [strokes]
Needs unicorn and a C compiler. The library comes from /odm/lib64 of the tablet's own HyperOS and is not part of this repository."""
import struct, sys, os, random, math, subprocess, tempfile
from unicorn import *; from unicorn.arm64_const import *
d = open(sys.argv[1], 'rb').read(); strokes = int(sys.argv[2]) if len(sys.argv) > 2 else 40
B = 0x10000000; H = 0x40000000; ST = 0x50000000; END = 0x60000000
phoff, shoff = struct.unpack_from('<QQ', d, 0x20); pn = struct.unpack_from('<H', d, 0x38)[0]; sn = struct.unpack_from('<H', d, 0x3c)[0]
u = Uc(UC_ARCH_ARM64, UC_MODE_ARM); u.mem_map(B, 0x400000); u.mem_map(H, 0x200000); u.mem_map(ST, 0x100000); u.mem_map(END, 0x1000)
for i in range(pn):
    t, f, o, v, _, fs, ms, al = struct.unpack_from('<IIQQQQQQ', d, phoff + 56 * i)
    if t == 1: u.mem_write(B + v, d[o:o + fs])
S = [struct.unpack_from('<IIQQQQIIQQ', d, shoff + 64 * i) for i in range(sn)]
sym = {}; dyn = []
for s in S:
    if s[1] == 11:
        for i in range(s[5] // 24):
            nm, _, _, shn, val, sz = struct.unpack_from('<IBBHQQ', d, s[4] + 24 * i)
            a = S[s[6]][4] + nm; n = d[a:d.index(b'\0', a)].decode(); dyn.append((n, val))
            if val: sym[n] = val
for s in S:
    if s[1] == 4:
        for i in range(s[5] // 24):
            o, info, add = struct.unpack_from('<QQq', d, s[4] + 24 * i); q = info >> 32
            u.mem_write(B + o, struct.pack('<Q', B + (dyn[q][1] + add if q and dyn[q][1] else add if not q else 0x3ff000)))
u.reg_write(UC_ARM64_REG_CPACR_EL1, 3 << 20); u.reg_write(UC_ARM64_REG_TPIDR_EL0, H + 0x1f0000)
def call(f, *a):
    for i, v in enumerate(a): u.reg_write(UC_ARM64_REG_X0 + i, v)
    u.reg_write(UC_ARM64_REG_SP, ST + 0xf0000); u.reg_write(UC_ARM64_REG_LR, END); u.emu_start(B + sym[f], END)
    return u.reg_read(UC_ARM64_REG_W0)
T, C, P = (B + sym[n] for n in ('stylus_total_data', 'stylus_coor_data', 'stylus_point'))
call('get_tp_param'); prm = u.reg_read(UC_ARM64_REG_X0)
w = lambda a, *v: u.mem_write(a, struct.pack('<%di' % len(v), *v)); r = lambda a: struct.unpack('<i', u.mem_read(a, 4))[0]
w(H + 0x10, 60, 40); w(H + 0x18, 60000, 40000, 60000, 40000); w(H + 0x2c, 10); u.mem_write(H + 0x40, struct.pack('<Q', prm))
for o, v in ((0x621, 12), (0x622, 40), (0x623, 60), (0x624, 8), (0x6bd, 6), (0x6d3, 1), (0x7d4, 0)): u.mem_write(prm + o, bytes([v]))
w(prm + 0x629, 200); w(prm + 0x645, 8, 8, 8, 8); w(prm + 0x6b5, 1, 30)
w(prm + 0x79c, 0, 1500, 3000, 4500, 6000, 7000); w(prm + 0x7b4, 0, 28, 51, 67, 81, 87)
w(T + 0xe890, *[100 * i + 50 for i in range(40)]); w(T + 0xe980, *[100 * i + 50 for i in range(60)]); w(C + 0x68, 100, 100)
def original(f, hover, first):
    if first: u.mem_write(C, bytes(0x68)); w(P + 0x10, 0, 0)
    w(P + 0x10, 3 if hover else 2 if r(P + 0x14) in (1, 2) else 1)
    w(prm + 0x635, *((14, 14) if hover else (6, 6)))
    u.mem_write(T + 8, bytes([0, 0, 1, 1]))
    for o, k in ((0x3850, 0), (0x10, 480), (0xa8d0, 960), (0x7090, 1440)): w(T + o, *f[k:k + 480])
    call('reshape_stylus_tip_data', H); call('stylus_data_reduce', T + 0xe5c0, 40, 3, 0); call('stylus_data_reduce', T + 0xe4d0, 60, 3, 0)
    for n in ('reshape_stylus_ring_data', 'stylus_reduce_noise', 'stylus_edge_judge', 'stylus_coor_cal', 'coor_diff_cal', 'calibrate_coordinate_tilt', 'calculate_tilt'): call(n, H)
    out = [r(C), r(C + 4), r(C + 0x4c)] + [r(C + 0x10), r(C + 0x14), r(C + 0x60), r(C + 0x64)] * (r(C + 0x4c) == 1)
    call('stylus_sts_bak', H); return out
def frame(x, y, dx, dy, amp, ramp, rnd):
    f = []
    def strip(c, n, g, coarse, across, a, wid):
        def v(i, k): return int(a * math.exp(-((i + .5 - c) / wid) ** 2) * math.exp(-((k + .5 - coarse / 5) / .6) ** 2) + rnd.gauss(0, 6))
        return [v(i, k) for i in range(n) for k in range(g)] if across else [v(i, k) for k in range(g) for i in range(n)]
    # strip 1's groups cover 5 rows, strip 0's cover 5 columns
    return strip(y, 40, 12, x, 1, amp, 1.1) + strip(x, 60, 8, y, 0, amp, 1.1) + strip(y + dy, 40, 12, x + dx, 1, ramp, 1.5) + strip(x + dx, 60, 8, y + dy, 0, ramp, 1.5)
rnd = random.Random(8); fr = []
for s in range(strokes):
    x, y = rnd.uniform(.1, 59.9), rnd.uniform(.1, 39.9); vx, vy = rnd.uniform(-.4, .4), rnd.uniform(-.4, .4)
    a, m = rnd.uniform(0, 6.28), rnd.uniform(0, .85); ramp = rnd.choice((900, 500, 500, 90)); hov = rnd.randint(0, 8)
    for i in range(20):
        fr.append((frame(min(59.99, max(0, x + vx * i)), min(39.99, max(0, y + vy * i)), m * math.cos(a), m * math.sin(a), 1000 if i >= hov else 400, ramp, rnd), i < hov, i == 0))
tmp = tempfile.mkdtemp(); here = os.path.dirname(os.path.abspath(__file__))
open(tmp + '/t.c', 'w').write('''#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "pen-nova.h"
int main(void) { static int16_t f[1922]; struct nova s = {0}; while (fread(f, 2, 1922, stdin) == 1922) { if (f[1]) s = (struct nova){0}; nova_frame(&s, f + 2, f[0]);
printf("%d %d %d", s.x, s.y, s.ring); if (s.ring) printf(" %d %d %d %d", s.dx, s.dy, s.tilt_x, s.tilt_y); puts(""); } }''')
subprocess.check_call(['cc', '-O2', '-fsanitize=address,undefined', '-I', here, '-o', tmp + '/t', tmp + '/t.c', '-lm'])
mine = subprocess.run([tmp + '/t'], input=b''.join(struct.pack('<1922h', h, s, *f) for f, h, s in fr), capture_output=True); print(mine.stderr.decode()[:800], end='')
bad = 0; worst = 0
for k, (l, (f, h, s)) in enumerate(zip(mine.stdout.decode().splitlines(), fr)):
    o = original(f, h, s); m = list(map(int, l.split())); worst = max([worst] + [abs(a - b) for a, b in zip(o[:2], m[:2])])
    if o != m:
        bad += 1
        if bad < 12: print(k, 'hover' * h, 'first' * s, 'original', o, 'port', m)
print(f'{len(fr)} frames, {bad} differ, largest position difference {worst / 1000 * 53.4:.2f} px')
