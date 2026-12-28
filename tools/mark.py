#!/usr/bin/env python3
"""Turns the logo's SVG outline into triangles for the app window: mark.py drop-red.svg > src/ui/mark.blood"""
import re, sys
svg = open(sys.argv[1]).read()
x0, y0, w, _ = map(float, re.search(r'viewBox="([^"]+)"', svg)[1].split())
toks = re.findall(r'[MCLVHZ]|-?\d*\.?\d+', re.search(r' d="([^"]+)"', svg)[1])
pts, i, cmd = [], 0, ''
def num():
    global i
    i += 1
    return float(toks[i - 1])
while i < len(toks):
    if toks[i].isalpha(): cmd = toks[i]; i += 1
    if cmd == 'Z': continue
    if cmd in 'ML': pts.append((num(), num()))
    elif cmd == 'V': pts.append((pts[-1][0], num()))
    elif cmd == 'H': pts.append((num(), pts[-1][1]))
    elif cmd == 'C':
        a = pts[-1]; b, c, d = [(num(), num()) for _ in range(3)]
        n = 10
        for k in range(1, n + 1):
            t = k / n; u = 1 - t
            pts.append(tuple(u*u*u*a[j] + 3*u*u*t*b[j] + 3*u*t*t*c[j] + t*t*t*d[j] for j in (0, 1)))
if pts[0] == pts[-1]: pts.pop()
pts = [((x - x0) / w, (y - y0) / w) for x, y in pts]
cross = lambda a, b, c: (b[0]-a[0])*(c[1]-a[1]) - (b[1]-a[1])*(c[0]-a[0])
area = lambda p: sum(p[k-1][0]*p[k][1] - p[k][0]*p[k-1][1] for k in range(len(p))) / 2
if area(pts) < 0: pts.reverse()
left, tris = list(range(len(pts))), []
while len(left) > 3:
    best = None
    for k in range(len(left)):
        a, b, c = left[k-1], left[k], left[(k+1) % len(left)]
        A, B, C = pts[a], pts[b], pts[c]
        if cross(A, B, C) <= 1e-9: continue
        if any(cross(A,B,pts[q]) >= 0 and cross(B,C,pts[q]) >= 0 and cross(C,A,pts[q]) >= 0 for q in left if q not in (a, b, c)): continue
        if best is None or cross(A, B, C) > best[0]: best = (cross(A, B, C), k, (a, b, c))
    assert best, 'no ear'
    tris.append(best[2]); left.pop(best[1])
tris.append(tuple(left))
total = sum(cross(*(pts[q] for q in t)) / 2 for t in tris)
assert abs(total - area(pts)) < 1e-6 and len(tris) <= 128, (total, area(pts), len(tris))
inward = []
for k in range(len(pts)):
    a, b, c = pts[k-1], pts[k], pts[(k+1) % len(pts)]
    ns = []
    for p, q in ((a, b), (b, c)):
        dx, dy = q[0]-p[0], q[1]-p[1]; n = (dx*dx + dy*dy) ** .5
        ns.append((-dy/n, dx/n))
    mx, my = ns[0][0]+ns[1][0], ns[0][1]+ns[1][1]
    m = max(mx*mx + my*my, .5) / 2  # corners stop at a sane length
    inward.append((mx/m, my/m))
flat = lambda v: ', '.join(v)
print(f'''/// The logo, as triangles in a box one unit wide. Written by tools/mark.py; don't edit.
namespace bloodvnc.ui

priv const MARK_POINTS: [f32; {len(pts)*2}] = [{flat(f"{c:.5f}" for p in pts for c in p)}]
priv const MARK_INWARD: [f32; {len(pts)*2}] = [{flat(f"{c:.4f}" for p in inward for c in p)}]
priv const MARK_TRIANGLES: [u8; {len(tris)*3}] = [{flat(str(q) for t in tris for q in t)}]

/// Half a point inside the outline, so the smoothing line ends exactly on it.
priv fn mark_point(i: u64, size: f32) -> ui.canvas.Pt {{ ui.canvas.Pt.new(MARK_POINTS[i * 2] * size + MARK_INWARD[i * 2] * 0.5, MARK_POINTS[i * 2 + 1] * size + MARK_INWARD[i * 2 + 1] * 0.5) }}

priv fn mark(mut v: ui.View<bloodvnc.ui.Msg>, size: f32, ink: ui.Color) {{
    v.canvas_static("mark", ui.Size {{ w: size, h: size }}) {{ mut c =>
        for t in 0..{len(tris)}u64 {{ c.tri_solid(mark_point(MARK_TRIANGLES[t * 3].to_u64(), size), mark_point(MARK_TRIANGLES[t * 3 + 1].to_u64(), size), mark_point(MARK_TRIANGLES[t * 3 + 2].to_u64(), size), ink, 0) }}
        // Triangles have hard edges; a hairline around them smooths those.
        let line = ui.canvas.StrokeStyle {{ width: 1.0, ink, caps: ui.CAP_ROUND }}
        for i in 0..{len(pts)}u64 {{
            c.line(mark_point(i, size), mark_point((i + 1) % {len(pts)}, size), line)
        }}
    }}
    v.decorative()
}}''')
print(len(pts), len(tris), file=sys.stderr)
