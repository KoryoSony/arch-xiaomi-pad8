"""tune.h from Xiaomi's tuning files: python3 -I gentune.py OUT DIR (DIR holds wide.bin, front.bin and tun.py next to this file)"""
import sys, struct, os
OUT, DIR = sys.argv[1], sys.argv[2]
HERE = os.path.dirname(os.path.abspath(__file__))
SRC = open(HERE + '/tun.py').read().split("if __name__")[0]
F = lambda d: struct.unpack('<%df' % (len(d) // 4), d[:len(d) // 4 * 4])
W = lambda d: struct.unpack('<%dI' % (len(d) // 4), d[:len(d) // 4 * 4])
def go(m):
    g = {}; sys.argv = ['x', DIR + '/%s.bin' % m, '^$']; exec(SRC, g)
    bl = lambda k: g['blob'](k - 1)
    def sy(name):
        for i in range(g['sym'][1] // 0x3c):
            h = g['b'][g['sym'][0] + 0x3c * i:][:0x3c]
            if h[4:36].split(b'\0')[0] == name:
                t = struct.unpack('<6I', h[36:]); return W(g['b'][g['dat'][0] + t[3]:][:t[4]])
    def leaves(n, k, path=()):
        d = bl(k); assert len(d) == 24 * n
        for j in range(n):
            e = d[24 * j:24 * j + 24]; lo, hi = F(e[:8]); w = W(e[8:])
            if w[0] == 0: yield path + ((lo, hi),), bl(w[3])
            else: yield from leaves(w[0], w[1], path + ((lo, hi),))
    def tree(name):
        w = sy(name)
        j = [j for j in range(len(w) - 1) if 0 < w[j] < 20 and 20 < w[j + 1] < g['ref'][1] // 16 and len(bl(w[j + 1])) == 24 * w[j]][-1]
        return list(leaves(w[j], w[j + 1]))
    return tree(b'cc14_ipe_v2'), tree(b'gamma152_ipe_v2'), tree(b'lsc502_ofe_v2')
def N(x):
    s = '%g' % round(x, 4)
    return s + ('f' if '.' in s or 'e' in s else '.f')
o = ["/* Colour tuning of the two cameras, taken from Xiaomi's tuning files (com.qti.tuned.yupei_*.bin); made by gentune.py. */",
     "struct tn_cc { float lux0, lux1, k0, k1, m[9]; };",
     "struct tn_ga { float lux0, lux1; unsigned short v[257]; };",
     "struct tn_ls { float lux0, lux1, k0, k1; unsigned short v[3][221]; };   /* gain of red, green, blue x 4096 on 17 x 13 points */",
     "struct tune { int ncc, nga, nls; const struct tn_cc *cc; const struct tn_ga *ga; const struct tn_ls *ls; };"]
for m in ('wide', 'front'):
    cc, ga, ls = go(m)
    c = [(p, F(d[:36])) for p, d in cc if p[0] == cc[0][0][0] and p[1][1] > 1]
    G = [(p, F(d)[:257]) for p, d in ga if p[1] == ga[0][0][1] and p[0] == ga[0][0][0]]
    o.append('static const struct tn_cc tn_cc_%s[] = {' % m)
    for p, v in c: o.append('\t{ %s, { %s } },' % (', '.join(N(x) for x in p[-2] + p[-1]), ', '.join(N(x) for x in v)))
    o.append('};\nstatic const struct tn_ga tn_ga_%s[] = {' % m)
    for p, v in G: o.append('\t{ %s, { %s } },' % (', '.join(N(x) for x in p[-2]), ','.join('%d' % x for x in v)))
    o.append('};\nstatic const struct tn_ls tn_ls_%s[] = {' % m)
    for p, d in ls:
        v = F(d); ch = [v[:221], [(a + b) / 2 for a, b in zip(v[221:442], v[442:663])], v[663:884]]
        o.append('\t{ %s, { %s } },' % (', '.join(N(x) for x in p[-2] + p[-1]), ', '.join('{ ' + ','.join('%d' % min(65535, round(x * 4096)) for x in k) + ' }' for k in ch)))
        print(m, 'shading', p[-2:], 'corner / middle r g b', [(round(k[0], 2), round(k[110], 2)) for k in ch])
    o.append('};')
    print(m, len(c), 'matrices', len(G), 'gammas', [p[-2] for p, _ in G], len(ls), 'meshes; first', c[0])
o.append('static const struct tune tunes[2] = {')
for m in ('wide', 'front'): o.append('\t{ ' + ', '.join('sizeof tn_%s_%s / sizeof *tn_%s_%s' % (x, m, x, m) for x in ('cc', 'ga', 'ls')) + ', ' + ', '.join('tn_%s_%s' % (x, m) for x in ('cc', 'ga', 'ls')) + ' },')
o.append('};')
open(OUT, 'w').write('\n'.join(o) + '\n')
