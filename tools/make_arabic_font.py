#!/usr/bin/env python3
"""tools/make_arabic_font.py -- the Arabic letters the port adds to the game's fonts.

    python3 tools/make_arabic_font.py --only small --font "NotoSansArabic[wdth,wght].ttf" --weight 700
    python3 tools/make_arabic_font.py --only large --font "BalooBhaijaan2[wght].ttf" --weight 700
        (--proof out.png = lines put together from the result, to look at)

WHY A BAKED PICTURE: the game draws text from FONT PAGES (pictures of letters
plus a table: src/ui/font_letters.h), not from a font file. Its two fonts,
Titans_Small and Titans_Large, have no Arabic. This tool draws the letters
once, in the game's own style (solid letter + a soft outline around it), and
writes them to assets/fonts/arabic/:

    small.png / large.png   8-bit pictures: 0 nothing, 0x68 outline, 0xFE letter
                            (the two alpha values the game's own letters use,
                            with the smooth steps between them)
    small.txt / large.txt   one line per glyph: code x width right left
                            (its cell in the picture, its two bearings)

At run time src/ui/arabic_font.cpp puts them into the player's font.

CONNECTED LETTERS: an Arabic letter has up to four shapes (alone, at the
start, in the middle, at the end of a joined group). Unicode has a code for
each (U+FE70-FEFF, the "presentation forms"), and that is what the game gets:
to it they're ordinary letters side by side.

NO SEAMS: with an outline around every shape, each join would show a dark
line across the stroke. So a shape is drawn WITH the stroke that continues
into its neighbour (a tatweel, the plain connecting line, on each joined
side), outlined as one piece, and then CUT exactly at the letter's own edge.
Two neighbours' cells then meet in the middle of one continuous stroke.
For the same reason a letter's advance must be a WHOLE number of pixels: the
letter is placed so that both cuts fall between two pixels.

THE FONTS (picked 2026-12-25 from 12 tried in the game, findings/75): the
menus and longer texts (small) in Noto Sans Arabic, the headlines (large) in
Baloo Bhaijaan 2. Both from https://github.com/google/fonts, both under the SIL
Open Font License 1.1: they may be changed and shipped with a program, with
their copyright line and the licence text (assets/fonts/arabic/OFL-*.txt), and
what is made from them stays under the OFL. Nothing here comes from the game.

NOT EVERY FONT WORKS: letters are cut apart at their joins, so the joining
stroke must be level (Rakkas' slopes: its joins come out as steps).

VOWEL MARKS (harakat, 2026-12-25): a letter with its mark(s) is ONE more
picture, drawn together, so a mark always sits where the font puts it over (or
under) that very letter. Only the pairs the translations use are drawn
(marked_pairs reads languages/ar.po, languages/game/ar.po and, once there is
one, subtitles/ar.tsv): RUN THIS TOOL AGAIN after adding marks to a text. A pair
without a picture is drawn without its mark (src/language/arabic.cpp Shape).
Their codes are ours, U+F000-F6FF: 0xF000 + 0x80 x set + (the shape's code -
0xFE80), set = the place in MARK_SETS. A mark that doesn't fit the cell is moved
towards its letter (place_marks).

Needs Pillow with Raqm (the text shaping library).
"""
import argparse
import os
import re
import unicodedata
from concurrent.futures import ProcessPoolExecutor

from PIL import Image, ImageChops, ImageDraw, ImageFont, features

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
OUT = os.path.join(ROOT, "assets", "fonts", "arabic")
TATWEEL = "\u0640"
ZWJ = "\u200D"  # zero width joiner: "a letter follows here", without one
FILL, OUTLINE = 0xFE, 0x68
# The vowel marks, alone or on a shadda. THE ORDER IS PART OF THE CODES: the same
# list is in src/language/arabic.cpp (MarkSet).
FATHATAN, DAMMATAN, KASRATAN, FATHA, DAMMA, KASRA, SHADDA, SUKUN = (chr(c) for c in range(0x064B, 0x0653))
MARK_SETS = [FATHATAN, DAMMATAN, KASRATAN, FATHA, DAMMA, KASRA, SHADDA, SUKUN] + [
    SHADDA + m for m in (FATHATAN, DAMMATAN, KASRATAN, FATHA, DAMMA, KASRA)]
MARKED = 0xF000  # the first code of a letter with marks
# NUMBERS and the signs around them. Drawn here only as a MEASURE: how tall a digit
# is beside these letters and where it stands. On screen they're the game's own
# digits, scaled and placed to match (src/ui/font_letters.cpp FitNumber).
NUMBERS = "0123456789%/:.!()+-"
# ... and the x of "10x" and "1920 x 1080": a code of its own (arabic.h
# kNumberX), so the x of a Latin word stays the game's.
NUMBER_X = 0xF7E0
# THE EASTERN ARABIC DIGITS (2027-01-01, the Numerals setting), two sizes:
# U+0660-0669 beside these letters (the font's own size), and TALL ones for a number
# on its own (a counter, "60 FPS"), as high as the game's own digits and on their
# row, under codes of ours (arabic.h kTallDigit). The game's digits: FONTS `digit`
# = their height and the row under them, measured on the disc's font pages.
EASTERN = "\u0660\u0661\u0662\u0663\u0664\u0665\u0666\u0667\u0668\u0669"
TALL = 0xF7F0
UP = 8  # drawn this many times bigger, then shrunk = smooth edges

# The game's fonts (measured on the disc's font pages): the cell's height in
# rows and the outline's width. How big our letters are drawn and the row their
# baseline stands on follow from the font (fit): as big as the tallest letter
# and the deepest tail allow together. Latin stands on row 48 / 73; Arabic goes
# deeper below its line than Latin does, so it stands a little higher.
FONTS = {
    "small": dict(cell=59, outline=4, digit=(29, 48)),
    "large": dict(cell=89, outline=6, digit=(43, 72)),
}


def load(font, size, weight):
    """The font at a size; `weight` for a variable font (one file, all weights)."""
    f = ImageFont.truetype(font, size)
    if weight:
        axes = f.get_variation_axes()
        name = lambda a: a["name"].decode() if isinstance(a["name"], bytes) else a["name"]
        f.set_variation_by_axes([min(weight, a["maximum"]) if name(a).lower() == "weight" else a["default"] for a in axes])
    return f


def fit(font, weight, spec):
    """spec + the size and baseline at which every letter fits the cell."""
    f = load(font, 400, weight)
    boxes = [f.getbbox((TATWEEL if r else "") + t + (TATWEEL if l else ""), anchor="ls", direction="rtl", language="ar")
             for _, t, r, l in forms()]
    up = -min(b[1] for b in boxes) / 400
    down = max(b[3] for b in boxes) / 400
    size = int((spec["cell"] - 2 * spec["outline"]) / (up + down))
    return dict(spec, size=size, weight=weight, baseline=spec["outline"] + round(up * size))


def forms():
    """[(code, letter(s), joined on the right, joined on the left)] for every
    presentation form an ordinary text needs (no vowel marks: the game's
    alphabet is headline text, and marks would need stacking)."""
    out = []
    for code in range(0xFE80, 0xFEFD):
        d = unicodedata.decomposition(chr(code)).split()
        if not d:
            continue
        text = "".join(chr(int(c, 16)) for c in d[1:])
        kind = d[0]  # <isolated> <final> <initial> <medial>
        out.append((code, text, kind in ("<final>", "<medial>"), kind in ("<initial>", "<medial>")))
    out.append((ord(TATWEEL), TATWEEL, True, True))
    # Punctuation of its own: comma, semicolon, question mark.
    # (Numbers: NUMBERS.)
    for c in "\u060C\u061B\u061F":
        out.append((ord(c), c, False, False))
    return out


def with_marks(text, marks):
    """The letter(s) of one shape with its marks typed where they belong. Lam +
    alef is one shape with two letters: a tanween or a shadda is the lam's
    ("awwalan"), a plain vowel the alef's ("al-ula")."""
    if len(text) == 2 and (SHADDA in marks or marks in (FATHATAN, DAMMATAN, KASRATAN)):
        return text[0] + marks + text[1]
    return text + marks


def marked_pairs():
    """The (shape, mark set) pairs in the translations, as codes."""
    root = os.path.join(ROOT, "languages")
    used = set()
    for path in (os.path.join(root, "ar.po"), os.path.join(root, "game", "ar.po"), os.path.join(ROOT, "subtitles", "ar.tsv")):
        if not os.path.exists(path):
            continue
        for line in open(path, encoding="utf8"):
            if path.endswith(".po") and not line.startswith(("msgstr", '"')):
                continue
            used.update(ord(c) for c in shape(line) if MARKED <= ord(c) < MARKED + 0x80 * len(MARK_SETS))
    return sorted(used)


def place_marks(plain, marked, top, bottom):
    """The marks' ink = what `marked` has more than `plain`; moved up or down
    (whole) so that it stays between the rows top and bottom."""
    ink = ImageChops.subtract(marked, plain).point(lambda v: v if v > 24 else 0)
    box = ink.getbbox()
    if not box:
        return plain
    dy = max(0, top - box[1])
    dy = min(dy, max(0, bottom - box[3])) if dy else min(0, bottom - box[3])
    return ImageChops.lighter(plain, ImageChops.offset(ink, 0, dy) if dy else ink)


def draw(font, spec, text, right, left, marks=""):
    """One glyph -> (picture as tall as a cell, right bearing, left bearing)."""
    # (A bracket drawn right to left would come out turned round.)
    kw = dict(direction="ltr") if text in NUMBERS + "x" + EASTERN else dict(direction="rtl", language="ar")
    big = UP * spec["size"]
    f = load(font, big, spec["weight"])
    tail = TATWEEL * 2  # the stroke running on: long enough for the outline
    whole = (tail if right else "") + text + (tail if left else "")
    length = f.getlength(whole, **kw)
    # The letter's own width in this shape: the letter with a "zero width
    # joiner" on each joined side = the joined shape, nothing drawn beside it.
    # (Not "all minus the tails": fonts fit tatweels to their neighbours.)
    start = (ZWJ if right else "") + text
    adv = f.getlength(start + (ZWJ if left else ""), **kw)
    # Where the letter itself begins (its left edge) in the drawn line: past
    # the left tail = everything but the letter and what is right of it.
    x_left = length - f.getlength((tail if right else "") + text + ZWJ, **kw) if left else 0
    if text == TATWEEL:
        # The connecting line itself: a stretch from the middle of a long one
        # (some fonts melt several tatweels into one long line).
        whole = TATWEEL * 6
        length = f.getlength(whole, **kw)
        adv, x_left = length / 6, length / 2
    # The advance as a whole number of final pixels: the letter is squeezed or
    # stretched by less than half a pixel to get there.
    px = max(1, round(adv / UP))
    pad = 24  # final pixels free on each side
    k = px * UP / adv
    w = int(length * k / UP) + 2 * pad + 2
    m = 20  # rows free above and below the cell while drawing: shows what wouldn't fit
    cell = spec["cell"]
    h = cell + 2 * m
    img = Image.new("L", (int(length) + 4 * pad * UP, h * UP), 0)
    ox = 2 * pad * UP
    ImageDraw.Draw(img).text((ox, (m + spec["baseline"]) * UP), whole, font=f, fill=255, anchor="ls", **kw)
    if marks:
        img2 = Image.new("L", img.size, 0)
        line = (tail if right else "") + with_marks(text, marks) + (tail if left else "")
        ImageDraw.Draw(img2).text((ox, (m + spec["baseline"]) * UP), line, font=f, fill=255, anchor="ls", **kw)
        img = place_marks(img, img2, (m + spec["outline"]) * UP, (m + cell - spec["outline"]) * UP)
    # Sideways scale k around the letter's left edge, that edge on a pixel border.
    edge = pad + 2 + int(x_left * k / UP)
    img = img.transform((w * UP + 8 * UP, h * UP), Image.AFFINE,
                        (1 / k, 0, ox + x_left - edge * UP / k, 0, 1, 0), Image.BILINEAR)
    # The outline: everything within `outline` pixels (a round brush).
    r = spec["outline"] * UP
    grown = dilate(img, r)
    fill = img.resize((img.width // UP, h), Image.BOX)
    ink = grown.resize((img.width // UP, h), Image.BOX)
    # 0..0x68 outside, 0x68..0xFE from the outline to the letter.
    a = ink.point(lambda v: v * OUTLINE // 255)
    b = fill.point(lambda v: OUTLINE + v * (FILL - OUTLINE) // 255 if v else 0)
    out = ImageChops.lighter(a, b)
    box = out.getbbox()
    clip = box[1] < m or box[3] > m + cell
    # A JOINED side ends at the letter's edge... except for what isn't the
    # connecting stroke: a dot (or its outline) may reach past the edge, and
    # cut there it would show a flat side. Past the edge the stroke's own rows
    # are cleared (the neighbour draws them) and the rest stays.
    x0, x1 = box[0], box[2]
    flush_l = flush_r = False
    s0, s1 = m + spec["stroke"][0], m + spec["stroke"][1]
    if left:
        keep_letter(out, 0, edge - 1, edge, s0, s1)
        flush_l = not out.crop((0, 0, edge - 1, h)).getbbox()
        x0 = edge if flush_l else min(edge, out.crop((edge - pad // 2, 0, out.width, h)).getbbox()[0] + edge - pad // 2)
    if right:
        keep_letter(out, edge + px + 1, edge + px, out.width, s0, s1)
        flush_r = not out.crop((edge + px + 1, 0, out.width, h)).getbbox()
        x1 = edge + px if flush_r else max(edge + px, out.crop((0, 0, edge + px + pad // 2, h)).getbbox()[2])
    # Bearings: how far the picture stays inside (+) or reaches past (-) the
    # letter's own space on its right / left.
    return out.crop((x0, m, x1, m + cell)), edge + px - x1, x0 - edge, clip, px, ("r" if flush_r else "") + ("l" if flush_l else "")


def keep_letter(out, clear_from, x, clear_to, s0, s1):
    """The stroke's rows past a joined edge: cleared, but for ONE column of the
    letter's solid part, so the smoothing (bilinear) at the cut has something
    solid to lean on (the neighbour's solid stroke lies there anyway)."""
    one = x if clear_from else clear_to - 1
    column = out.crop((one, s0, one + 1, s1)).point(lambda v: v if v > 0xE0 else 0)
    if clear_from:
        out.paste(0, (x, s0, clear_to, s1))
    else:
        out.paste(0, (0, s0, clear_to, s1))
    out.paste(column, (one, s0))


def dilate(img, r):
    """Grown by a round brush of radius r (a distance test by offset copies
    around the circle: enough steps for a smooth edge)."""
    import math
    out = img.copy()
    for rr in (r, r * 0.6):
        for i in range(48):
            a = 2 * math.pi * i / 48
            out = ImageChops.lighter(out, ImageChops.offset(img, round(rr * math.cos(a)), round(rr * math.sin(a))))
    return out


def roomy(rb, lb, right, left, text, outline):
    """The two bearings with enough room beside the letter (2026-12-25, from a
    playtest: separate letters stood too close). The fonts space
    their letters without an outline; ours reaches `outline` pixels further on
    each side, so two neighbours' outlines lay over each other completely.
    A letter's side that doesn't join: its outline may reach a third of its
    width into the neighbour's, no more. A joined side must not move."""
    least = 0 if text in NUMBERS + "x" + EASTERN else -(outline // 3)  # (a number alone is drawn digit by digit: outlines just meet)
    return rb if right else max(rb, least), lb if left else max(lb, least)


def bake(font, name, spec, weight=0):
    spec = fit(font, weight, spec)
    glyphs = {}
    clipped = []
    # The connecting stroke's rows, outline included (a tatweel alone).
    spec = dict(spec, stroke=(0, 0))
    line = draw(font, spec, TATWEEL, True, True)[0].getbbox()
    spec["stroke"] = (line[1], line[3])
    todo = [(c, t, r, l, "") for c, t, r, l in forms()]
    todo += [(ord(c), c, False, False, "") for c in NUMBERS] + [(NUMBER_X, "x", False, False, "")]
    todo += [(ord(c), c, False, False, "") for c in EASTERN]
    # The tall ones: U+0661 (the plain upright stroke) as high as the game's 1.
    box = load(font, 400, weight).getbbox(EASTERN[1], anchor="ls", direction="ltr")
    tall = dict(spec, size=round(spec["digit"][0] * 400 / (box[3] - box[1])), baseline=spec["digit"][1])
    todo += [(TALL + i, c, False, False, "") for i, c in enumerate(EASTERN)]
    by_code = {c: (t, r, l) for c, t, r, l in forms()}
    for code in marked_pairs():
        marks, base = divmod(code - MARKED, 0x80)
        todo.append((code, *by_code[0xFE80 + base], MARK_SETS[marks]))
    with ProcessPoolExecutor(max_workers=4) as pool:
        made = pool.map(draw, *zip(*[(font, tall if TALL <= c < TALL + 10 else spec, t, r, l, k) for c, t, r, l, k in todo]), chunksize=8)
        for (code, text, right, left, _), (g, rb, lb, clip, px, flush) in zip(todo, made):
            # (px = the letter's space: what the bearings give, it gives.)
            wide_r, wide_l = roomy(rb, lb, right, left, text, spec["outline"])
            px += wide_r - rb + wide_l - lb
            rb, lb = wide_r, wide_l
            glyphs[code] = (g, rb, lb, px, flush)
            if clip:
                clipped.append(f"{code:04X}")
    total = sum(g.width for g, *_ in glyphs.values())
    sheet = Image.new("L", (total, spec["cell"]), 0)
    x = 0
    lines = ["# code  x  width  right-bearing  left-bearing  joined-sides-cut-flush (r l)   (tools/make_arabic_font.py)"]
    for code in sorted(glyphs):
        g, rb, lb, px, flush = glyphs[code]
        sheet.paste(g, (x, 0))
        lines.append(f"{code:04X} {x} {g.width} {rb} {lb} {flush or '-'}")
        x += g.width
    sheet.save(os.path.join(OUT, name + ".png"), optimize=True)
    open(os.path.join(OUT, name + ".txt"), "w").write("\n".join(lines) + "\n")
    print(f"{name}: size {spec['size']}, {len(glyphs)} glyphs, {total} pixels wide, touching the cell's edge: {clipped or 'none'}")
    return glyphs


def shape(text):
    """Letters -> presentation forms (the same rule as src/language/arabic.cpp)."""
    table = {}
    for code, base, r, l in forms():
        table[(base, r, l)] = code
    ligs = {("\u0644", a) for a in "\u0622\u0623\u0625\u0627"}
    items, marks = [], []
    for c in text:
        if "\u064B" <= c <= "\u0652":
            if items:
                marks[-1] += c
        elif items and (items[-1], c) in ligs:
            items[-1] += c
        else:
            items.append(c); marks.append("")
    can_left = lambda s: (s, False, True) in table or s == TATWEEL
    can_right = lambda s: (s, True, False) in table or s == TATWEEL
    out = ""
    for n, s in enumerate(items):
        r = n > 0 and can_left(items[n - 1]) and can_right(s)
        l = n + 1 < len(items) and can_left(s) and can_right(items[n + 1])
        code = table.get((s, r, l))
        k = marks[n]
        k = SHADDA + k.replace(SHADDA, "") if SHADDA in k else k  # (typed in either order)
        if code and k in MARK_SETS and 0xFE80 <= code:
            code = MARKED + 0x80 * MARK_SETS.index(k) + code - 0xFE80
        out += chr(code) if code else s
    return out


def proof(sets, font, path):
    """Lines put together from the baked cells, as the game will, on a menu-like blue."""
    lines = ["بداية جديدة", "تحميل التقدّم", "مُفعّل معطّل حُلّ مَلِك", "أولًا مجدّدًا شكرًا جارٍ ثانٍ", "هل أنت متأكّد؟ نعم، لا", "أنقذتَ وصوّب ودوِّخ لا يُروَّض", "جزيرة وومبا والمختبر المجاور لشجرة الأفاعي"]
    img = Image.new("RGB", (1500, 1200), (50, 80, 150))
    y = 10
    for name, glyphs in sets.items():
        for line in lines:
            x = 1480
            for ch in shape(line):
                g = glyphs.get(ord(ch))
                if not g:
                    x -= FONTS[name]["cell"] // 4
                    continue
                pic, rb, lb, px, _ = g
                left = x - px + lb
                fill = pic.point(lambda v: max(0, (v - OUTLINE)) * 255 // (FILL - OUTLINE))
                ink = pic.point(lambda v: min(255, v * 255 // OUTLINE))
                img.paste((15, 15, 25), (left, y), ink)
                img.paste((255, 255, 255), (left, y), fill)
                x -= px
            y += FONTS[name]["cell"] + 4
    img.save(path)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--font", default="/usr/share/fonts/noto/NotoSansArabic-Bold.ttf")
    p.add_argument("--weight", type=int, default=0, help="for a variable font: 400 regular, 700 bold, 900 black")
    p.add_argument("--out", default=OUT, help="another folder (trying fonts)")
    p.add_argument("--only", choices=list(FONTS), help="only this one of the game's two fonts")
    p.add_argument("--proof")
    a = p.parse_args()
    if not features.check("raqm"):
        raise SystemExit("Pillow needs Raqm for Arabic shaping")
    globals()["OUT"] = a.out
    os.makedirs(a.out, exist_ok=True)
    sets = {n: bake(a.font, n, s, a.weight) for n, s in FONTS.items() if a.only in (None, n)}
    if a.proof:
        proof(sets, a.font, a.proof)


if __name__ == "__main__":
    main()
