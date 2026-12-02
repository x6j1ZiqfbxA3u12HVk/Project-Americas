"""Numbers for screenshots instead of looking at them (user, 2026-12-02: a picture costs too many
tokens): per picture its size, mean R G B (0-255), colourfulness (Hasler and Suesstrunk's M: under
~15 grey, ~30-60 a normal game picture), the share of near-grey pixels (channels within 12 of each
other), of dark ones (all channels under 16) and of bright ones (any over 230).

usage: python -I scripts\\picture-stats.py <file.bmp|png> [more ...]   (globs are expanded)
"""
import glob
import sys

from PIL import Image


def stats(path):
    im = Image.open(path).convert("RGB")
    im.thumbnail((640, 640))  # enough for averages, quick
    px = list(im.getdata())
    n = len(px) or 1
    sr = sg = sb = 0
    grey = dark = bright = 0
    rg_s = rg_q = yb_s = yb_q = 0.0
    for r, g, b in px:
        sr += r
        sg += g
        sb += b
        if max(r, g, b) - min(r, g, b) <= 12:
            grey += 1
        if max(r, g, b) < 16:
            dark += 1
        if max(r, g, b) > 230:
            bright += 1
        rg = r - g
        yb = (r + g) / 2 - b
        rg_s += rg
        rg_q += rg * rg
        yb_s += yb
        yb_q += yb * yb
    m_rg, m_yb = rg_s / n, yb_s / n
    v_rg, v_yb = max(rg_q / n - m_rg * m_rg, 0), max(yb_q / n - m_yb * m_yb, 0)
    colourful = (v_rg + v_yb) ** 0.5 + 0.3 * (m_rg * m_rg + m_yb * m_yb) ** 0.5
    w, h = Image.open(path).size
    return "%s %dx%d: mean %.1f %.1f %.1f, colourfulness %.1f, grey %.0f%%, dark %.0f%%, bright %.0f%%" % (
        path, w, h, sr / n, sg / n, sb / n, colourful, 100 * grey / n, 100 * dark / n, 100 * bright / n)


def main():
    files = []
    for a in sys.argv[1:]:
        files += sorted(glob.glob(a)) or [a]
    if not files:
        sys.exit(__doc__)
    for f in files:
        try:
            print(stats(f))
        except OSError as e:
            print(f, "not readable:", e)


if __name__ == "__main__":
    main()
