"""PassView final mark (concept A · Fourche) — filled outlines built from circular arcs.

Construction (master 256 grid, before fit):
  - stroke width W, round caps
  - input line from x=40 to node (102,128)
  - each branch = S of two tangent circular arcs of radius r turning by theta, ending horizontal at (186, 128 -/+ spread)
  - node circle and terminal dots
"""
import math, os
from fontTools.ttLib import TTFont
from fontTools.pens.svgPathPen import SVGPathPen
from fontTools.pens.transformPen import TransformPen

VIOLET, DARK, WHITE = "#7C5CFF", "#0F1117", "#FFFFFF"


def mark_paths(W=22, spread=52, node_r=21, dot_r=20, x0=40, nx=102, ex=186, dot_dx=4, k=1.0, center=None, small=False):
    h = W / 2
    dx = ex - nx
    theta = 2 * math.atan(spread / dx)
    r = dx / (2 * math.sin(theta))
    # bbox (unscaled)
    xmin, xmax = x0 - h, ex + dot_dx + dot_r
    ymin, ymax = 128 - spread - dot_r, 128 + spread + dot_r
    cx0 = (xmin + xmax) / 2 if center is None else center
    T = lambda x, y: (128 + (x - cx0) * k, 128 + (y - 128) * k)
    f = lambda v: f"{v:.2f}".rstrip("0").rstrip(".")
    P = lambda x, y: " ".join(f(c) for c in T(x, y))
    R = lambda v: f(v * k)

    out = []
    # input line with round left cap
    out.append(f"M{P(nx, 128-h)} H{f(T(x0,0)[0])} A{R(h)} {R(h)} 0 0 0 {P(x0, 128+h)} H{f(T(nx,0)[0])} Z")
    s, c = math.sin(theta), math.cos(theta)
    for sign in (-1, 1):  # -1 = upper branch
        C1 = (nx, 128 + sign * r)
        u = (s, -sign * c)  # unit vector from C1 to P1 (pointing toward the curve)
        C2 = (C1[0] + 2 * r * u[0], C1[1] + 2 * r * u[1])
        ri, ro = r - h, r + h
        # top (outer-side of turn) edge for upper: inner radius on arc1, outer on arc2
        a1s = (nx, 128 + sign * h)                       # start, side facing the turn centre
        a1e = (C1[0] - ri * u[0] * -1, C1[1] + ri * u[1])  # C1 + ri*u
        a1e = (C1[0] + ri * u[0], C1[1] + ri * u[1])
        a2e = (ex, 128 + sign * spread + sign * h)
        b2s = (ex, 128 + sign * spread - sign * h)
        b1s = (C1[0] + ro * u[0], C1[1] + ro * u[1])
        b1e = (nx, 128 - sign * h)
        sw1 = 0 if sign < 0 else 1
        sw2 = 1 - sw1
        out.append(
            f"M{P(*a1s)} A{R(ri)} {R(ri)} 0 0 {sw1} {P(*a1e)} "
            f"A{R(ro)} {R(ro)} 0 0 {sw2} {P(*a2e)} "
            f"L{P(*b2s)} "
            f"A{R(ri)} {R(ri)} 0 0 {sw1} {P(*b1s)} "
            f"A{R(ro)} {R(ro)} 0 0 {sw2} {P(*b1e)} Z")
    circles = [(nx, 128, node_r), (ex + dot_dx, 128 - spread, dot_r), (ex + dot_dx, 128 + spread, dot_r)]
    for x, y, rr in circles:
        X, Y = T(x, y); RR = rr * k
        out.append(f"M{f(X-RR)} {f(Y)} A{f(RR)} {f(RR)} 0 1 0 {f(X+RR)} {f(Y)} A{f(RR)} {f(RR)} 0 1 0 {f(X-RR)} {f(Y)} Z")
    return out


def mark_body(fill, **kw):
    return "".join(f'<path d="{d}" fill="{fill}"/>' for d in mark_paths(**kw))


def svg(body, w=256, h=256, title="PassView"):
    return (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}">'
            f'<title>{title}</title>\n{body}\n</svg>\n')


MAIN = dict(W=22, spread=52, node_r=21, dot_r=20, k=1.16)
SMALL = dict(W=30, spread=60, node_r=26, dot_r=27, x0=46, nx=104, ex=178, dot_dx=6, k=1.0)


def wordmark(text="PassView", size=104, x0=0, baseline=0, tracking=-0.02):
    font = TTFont("/usr/share/fonts/opentype/inter/Inter-SemiBold.otf")
    gs = font.getGlyphSet(); cmap = font.getBestCmap(); upm = font["head"].unitsPerEm
    s = size / upm; out = []; x = 0
    for ch in text:
        g = cmap[ord(ch)]
        pen = SVGPathPen(gs)
        gs[g].draw(TransformPen(pen, (s, 0, 0, -s, x0 + x, baseline)))
        out.append(pen.getCommands())
        x += gs[g].width * s + tracking * size
    return "".join(out), x - tracking * size


def horizontal(sym_fill, text_fill, bg=None):
    size = 100
    cap = 0.727 * size
    d, width = wordmark(size=size, x0=262, baseline=128 + cap / 2)
    inner_w = 262 + width
    pad = 56 if bg else 0
    sym_left = 23 if not bg else 0   # symbol canvas has 23 px side bearing; keep tight when transparent
    total = round(inner_w + 2 * pad - (23 if not bg else -0)) if False else None
    # content spans x = 23 .. inner_w ; height 256 (marks occupy ~44..212)
    x_shift = pad - 23
    total = round(inner_w - 23 + 2 * pad)
    H = 256 if not bg else 256 + 2 * (pad - 40)
    y_shift = 0 if not bg else pad - 40
    bgr = f'<rect width="{total}" height="{H}" fill="{bg}"/>' if bg else ""
    return svg(bgr + f'<g transform="translate({x_shift} {y_shift})">' + mark_body(sym_fill, **MAIN)
               + f'<path d="{d}" fill="{text_fill}"/></g>', w=total, h=H)


def stacked(sym_fill, text_fill, bg=None):
    size = 84
    cap = 0.727 * size
    d0, width = wordmark(size=size)
    pad = 64 if bg else 8
    W = round(max(width, 210) + 2 * pad)
    tx = (W - width) / 2
    sym_top = pad - 40            # mark ink starts ~44 px into its 256 canvas
    baseline = sym_top + 212 + 40 + cap
    H = round(baseline + pad - 4)
    d, _ = wordmark(size=size, x0=tx, baseline=baseline)
    bgr = f'<rect width="{W}" height="{H}" fill="{bg}"/>' if bg else ""
    return svg(bgr + f'<g transform="translate({(W - 256) / 2:.2f} {sym_top})">' + mark_body(sym_fill, **MAIN) + "</g>"
               + f'<path d="{d}" fill="{text_fill}"/>', w=W, h=H)


def tile(sym_fill, bg, small=False, rx=56):
    body = mark_body(sym_fill, **(SMALL if small else MAIN))
    return svg(f'<rect width="256" height="256" rx="{rx}" fill="{bg}"/>'
               f'<g transform="translate(128 128) scale({0.9 if small else 0.84}) translate(-128 -128)">{body}</g>')


if __name__ == "__main__":
    os.makedirs("kit/symbole", exist_ok=True); os.makedirs("kit/horizontal", exist_ok=True)
    os.makedirs("kit/empile", exist_ok=True); os.makedirs("kit/icone-appli", exist_ok=True)
    w = lambda p, s: open(p, "w").write(s)
    w("passview-symbol-black.svg", svg(mark_body("#000000", **MAIN)))
    w("passview-symbol-small-black.svg", svg(mark_body("#000000", **SMALL)))
    w("kit/symbole/passview-symbole-violet.svg", svg(mark_body(VIOLET, **MAIN)))
    w("kit/symbole/passview-symbole-blanc.svg", svg(mark_body(WHITE, **MAIN)))
    w("kit/symbole/passview-symbole-noir.svg", svg(mark_body("#000000", **MAIN)))
    w("kit/symbole/passview-symbole-violet-sur-sombre.svg", svg(f'<rect width="256" height="256" fill="{DARK}"/>' + mark_body(VIOLET, **MAIN)))
    w("kit/symbole/passview-symbole-petite-taille-violet.svg", svg(mark_body(VIOLET, **SMALL)))
    w("kit/symbole/passview-symbole-petite-taille-blanc.svg", svg(mark_body(WHITE, **SMALL)))
    w("kit/horizontal/passview-horizontal-sur-sombre.svg", horizontal(VIOLET, WHITE, DARK))
    w("kit/horizontal/passview-horizontal-violet-blanc.svg", horizontal(VIOLET, WHITE))
    w("kit/horizontal/passview-horizontal-blanc.svg", horizontal(WHITE, WHITE))
    w("kit/horizontal/passview-horizontal-sur-clair.svg", horizontal(VIOLET, DARK))
    w("kit/horizontal/passview-horizontal-noir.svg", horizontal("#000000", "#000000"))
    w("kit/empile/passview-empile-sur-sombre.svg", stacked(VIOLET, WHITE, DARK))
    w("kit/empile/passview-empile-blanc.svg", stacked(WHITE, WHITE))
    w("kit/empile/passview-empile-sur-clair.svg", stacked(VIOLET, DARK))
    w("kit/icone-appli/passview-icone-sombre.svg", tile(VIOLET, DARK))
    w("kit/icone-appli/passview-icone-violet.svg", tile(WHITE, VIOLET))
    w("kit/icone-appli/passview-icone-sombre-petite.svg", tile(VIOLET, DARK, small=True))
    w("kit/icone-appli/passview-icone-violet-petite.svg", tile(WHITE, VIOLET, small=True))
    print("ok")
