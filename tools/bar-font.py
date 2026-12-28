#!/usr/bin/env python3
"""Turns the letters the viewer's bar uses into src/core/bar_font.blood, so the viewer needs no font library.
Usage: tools/bar-font.py Inter.ttf   (Inter, SIL Open Font License, third_party/Inter-OFL.txt; needs ImageMagick)"""
import re, subprocess, sys
EM = 96
text = "".join(re.findall(r'"([^"]*)"', open("src/core/bar.blood").read()))
want = sorted({c for c in text if 32 < ord(c) < 127} | set("ABCDEFGHIJKLMNOPQRSTUVWXYZ+."))
def run(*a): return subprocess.run(a, check=True, stdout=subprocess.PIPE).stdout
def width(t): return float(run("convert", "-font", sys.argv[1], "-pointsize", str(EM), "-density", "72", "-format", "%[fx:w]", f"label:{t}", "info:"))
rows = []
for c in want:
    esc = c.replace("\\", "\\\\").replace("%", "%%").replace("@", "\\@")
    # Every letter on the same baseline, at y = EM, x = EM/4.
    pbm = run("convert", "-size", f"{EM*2}x{EM*3//2}", "xc:white", "-font", sys.argv[1], "-pointsize", str(EM), "-density", "72", "-fill", "black",
              "-annotate", f"+{EM//4}+{EM}", esc, "-threshold", "50%", "-compress", "none", "pbm:-").split()
    w, h = int(pbm[1]), int(pbm[2]); bits = b"".join(pbm[3:]); px = [bits[y*w:(y+1)*w] for y in range(h)]
    ys = [y for y in range(h) if b"1" in px[y]]; xs = [x for x in range(w) if any(r[x:x+1] == b"1" for r in px)]
    x0, x1, y0, y1 = xs[0], xs[-1]+1, ys[0], ys[-1]+1; bw = (x1-x0+7)//8*8
    data = b"".join((r[x0:x1] + b"0"*bw)[:bw] for r in px[y0:y1])
    adv = round(width("n"+esc*8+"n") - width("nn")) / 8
    rows.append(f'    Glyph {{ code: {ord(c)}, left: {x0-EM//4}, top: {y0-EM}, w: {bw}, h: {y1-y0}, step: {round(adv)}, bits: "{int(data,2):0{len(data)//4}x}" }}')
open("src/core/bar_font.blood", "w").write(f"""/// Made by tools/bar-font.py from Inter (SIL Open Font License, third_party/Inter-OFL.txt). Don't edit.
namespace bloodvnc.core

/// One letter, one bit per dot. `left` and `top` are from the pen on the baseline.
priv struct Glyph {{ code: u8, left: i32, top: i32, w: i32, h: i32, step: i32, bits: str }}

/// Dots per em.
priv const EM: f32 = {EM}.0
priv const EM_SPACE: i32 = 27

priv fn glyphs() -> Vec<Glyph> {{ [
""" + "\n".join(rows) + "\n] }\n")
print(len(rows), "letters")
