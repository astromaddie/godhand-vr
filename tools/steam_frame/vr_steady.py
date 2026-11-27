"""VR (docs/VR_ARCHITECTURE.md, round 15): summarise a run's world-steadiness trace (PS2X_VR_STEADY) and its log.

Usage: vr_steady.py <run dir>   (reads <run dir>/shots/steady.txt)
F lines: per field, the angle between each static point as the eye shows it and where it should be for the pose the
pair goes out with (mean, 95th, max over the field's points), whether the field was rebuilt with the camera in order
with the draws, and the head's turn rate. L lines: each eye frame and the field it showed. M lines: menu sprites
projected in the eyes. Per layer = each field's numbers counted once for every eye frame that showed it.
"""
import os
import re
import sys

d = sys.argv[1]
path = os.path.join(d, 'shots', 'steady.txt')
F, L, M = {}, [], []
nofit = {0: 0, 1: 0}
for line in open(path, errors='replace'):
    p = line.split()
    if not p:
        continue
    if p[0] == 'F' and len(p) > 3 and p[3] == 'fit':
        if len(p) != 24:
            continue  # cut short (the run's last line)
        kv = dict(zip(p[4::2], p[5::2]))
        f = int(p[1])
        err = p[p.index('err') + 1:p.index('err') + 4]
        F[f] = dict(t=float(p[2]), used=int(kv['used']), best=int(kv['best']), ordered=int(kv['ordered']), pts=int(kv['pts']),
                    mean=float(err[0]), p95=float(err[1]), mx=float(err[2]), rate=float(p[p.index('rate') + 1]))
    elif p[0] == 'F':
        pass
    elif p[0] == 'L' and len(p) == 8:
        L.append((float(p[1]), int(p[2]), int(p[3])))
    elif p[0] == 'M' and len(p) == 12:
        M.append(dict(f=int(p[1]), t=float(p[2]), n=int(p[4]), mean=float(p[6]), mx=float(p[7]), rate=float(p[9]), off=float(p[11])))
# The mode a field had, for the nofit count.
for line in open(path, errors='replace'):
    p = line.split()
    if len(p) > 3 and p[0] == 'F' and p[3] == 'nofit':
        nofit[0] += 1



def pct(v, q):
    v = sorted(v)
    return v[min(len(v) - 1, int(q * len(v)))] if v else float('nan')


def table(rows, title):
    print(title)
    print('| Camera | Head | Fields | Layers | Mean | 95th | Max | Frame offset 0 |')
    print('| --- | --- | --- | --- | --- | --- | --- | --- |')
    for r in rows:
        print('| %s | %s | %d | %d | %.3f | %.3f | %.3f | %s |' % r)


bins = [('still', 0, 5), ('turning', 5, 1e9), ('slow, 5-100 deg/s', 5, 100), ('fast, over 100 deg/s', 100, 1e9)]
shown = {}
for t, s, fresh in L:
    if s in F:
        shown[s] = shown.get(s, 0) + 1
rows = []
for mode, name in ((0, 'newest (before)'), (1, 'in order (after)')):
    for bname, lo, hi in bins:
        fs = [f for f, v in F.items() if v['ordered'] == mode and lo <= v['rate'] < hi]
        if not fs:
            continue
        # per layer: each field once per eye frame that showed it; its points' mean and max
        lm, lx = [], []
        for f in fs:
            k = shown.get(f, 0)
            lm += [F[f]['mean']] * k
            lx += [F[f]['mx']] * k
        exact = sum(1 for f in fs if F[f]['used'] == F[f]['best'])
        rows.append((name, bname, len(fs), len(lm), sum(lm) / max(1, len(lm)), pct(lm, 0.95), max(lx) if lx else float('nan'),
                     '%.0f%%' % (100.0 * exact / len(fs))))
table(rows, 'Per layer: degrees between a static point as shown and where it should be (fields rebuilt with each camera)')
print('fields measured %d, no fit %d, layers %d' % (len(F), nofit[0], len(L)))
# How far off the used camera was, in the ring's serials (0 = the right one).
for mode in (0, 1):
    off = {}
    for v in F.values():
        if v['ordered'] == mode and v['rate'] >= 5:
            k = v['used'] - v['best']
            off[k] = off.get(k, 0) + 1
    print('camera offset (used - real), %s, head turning: %s' % ('in order' if mode else 'newest', dict(sorted(off.items()))))
if M:
    if True:
        v = M
        print('menu sprites projected in the eyes: %d fields, worst corner mean %.2f deg, max %.2f deg; with the head %.0f..%.0f deg off the menu' % (
            len(v), sum(m['mean'] for m in v) / len(v), max(m['mx'] for m in v), min(m['off'] for m in v), max(m['off'] for m in v)))
        big = [m for m in v if abs(m['off']) > 20]
        if big:
            print('  head over 20 deg off: %d fields, mean %.2f, max %.2f' % (len(big), sum(m['mean'] for m in big) / len(big), max(m['mx'] for m in big)))
