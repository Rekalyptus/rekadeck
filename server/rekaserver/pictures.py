"""Picture cards, for devices that show them (firmware 0.4.0 on). The mock's pictures are drawn in code, so all this does
is put them where the protocol wants them: the picture in its own file (shared by every card that shows it), the words
in the frame, a bigger version to look closer, and boxes over the labels of a diagram. PROTOCOL.md has the format.

The real backend starts from photos and scans; how it turns those into dots or greys is not part of the protocol."""
import math
import zlib

from PIL import Image, ImageDraw, ImageFilter

from . import fsrs, render
from .render import H, MARGIN_X, STRIP_Y, TOP, W, font

STORE = {}           # name -> (zlib bytes, manifest entry)
PALETTE = [0, 92, 173, 255]   # how light the panel's four greys print, black first: estimates


def _levels(img, greys):
    """An "L" or "1" image -> rows of levels, 0 white to 1 or 3 black, and bits per pixel."""
    if img.mode == "1":
        return [[0 if v else 1 for v in row] for row in _rows(img.convert("L"))], 1
    if not greys:
        return [[0 if v else 1 for v in row] for row in _rows(img.convert("1").convert("L"))], 1
    pal = Image.new("P", (1, 1))
    pal.putpalette([v for x in PALETTE for v in (x, x, x)] + [255] * (768 - 12))
    q = img.convert("RGB").quantize(palette=pal, dither=Image.Dither.FLOYDSTEINBERG)
    return [[3 - min(v, 3) for v in row] for row in _rows(q)], 2


def _rows(img):
    data = list(img.tobytes()) if img.mode in ("L", "P") else list(img.getdata())
    return [data[y * img.width:(y + 1) * img.width] for y in range(img.height)]


def _pack(bits, w):
    out = bytearray()
    for row in bits:
        for x in range(0, w, 8):
            b = 0
            for i, v in enumerate(row[x:x + 8]):
                if v:
                    b |= 0x80 >> i
            out.append(b)
    return bytes(out)


def store(img, greys):
    """Keeps a picture and returns what the manifest says about it."""
    levels, bpp = _levels(img, greys)
    if bpp == 1:
        raw = _pack(levels, img.width)
    else:
        raw = _pack([[v >> 1 for v in row] for row in levels], img.width) + _pack([[v & 1 for v in row] for row in levels], img.width)
    name = "%08x%02x" % (zlib.crc32(raw), bpp)
    if name not in STORE:
        z = zlib.compress(raw, 9)
        STORE[name] = (z, dict(name=name, crc=zlib.crc32(raw), size=len(z), w=img.width, h=img.height, bpp=bpp))
    return STORE[name][1]


def lock_picture(index, w, greys):
    """One of three lock screen pictures, w x 480 (520 beside the stats, 800 full screen): a sky, a sun and hills,
    drawn in code like the card pictures. Returns its manifest entry (the hello's lock.pic); the bitmap is in STORE."""
    img = Image.new("L", (w, H), 255)
    d = ImageDraw.Draw(img)
    for y in range(H):                                   # the sky, darker at the top
        d.line([(0, y), (w, y)], fill=int(150 + 90 * y / H))
    sun = [(0.62, 0.30), (0.25, 0.22), (0.80, 0.40)][index % 3]
    cx, cy = int(w * sun[0]), int(H * sun[1])
    d.ellipse([cx - 62, cy - 62, cx + 62, cy + 62], fill=255)
    for base, amp, period, shade in ((300, 40, 90, 120), (390, 30, 60, 40)):
        pts = [(x, base + amp * math.sin(x / period + index)) for x in range(0, w + 8, 8)]
        d.polygon([(0, H)] + pts + [(w, H)], fill=shade)
    return store(img.filter(ImageFilter.GaussianBlur(1.2)), greys)


def _grades(out, intervals):
    names = ("Again", "Hard", "Good", "Easy")
    out.paste(render.strip("grades", [(n, fsrs.label(ms)) for n, ms in zip(names, intervals)]), (0, STRIP_Y))


def _pack_rect(img, x, y, w, h):
    return render.pack(img.crop((x, y, x + w, y + h)))


def render_picture(card, intervals, greys):
    """Returns (zlib bytes, crc32, meta, pictures), like render.render with the manifest entries of its pictures."""
    occlusion = card.get("kind") == "occlusion"
    return (_occlusion if occlusion else _question)(card, intervals, greys)


def _question(card, intervals, greys):
    """The question, the picture, and the answer under it."""
    width = W - 2 * MARGIN_X
    for size in range(30, 17, -2):
        lh = round(size * 1.28)
        ql, al = render.wrap(card["front"], font(size, True), width), render.wrap(card["back"], font(size), width)
        pic_h = STRIP_Y - 16 - TOP - render._height(ql, lh) - render._height(al, lh) - 44
        if pic_h >= card["image_h"]:
            break
    pic_h = max(card["image_h"], min(pic_h, round(card["image_h"] * 1.4)))
    img = Image.new("L", (W, H), 255)
    d = ImageDraw.Draw(img)
    y = render._draw_lines(d, ql, font(size, True), MARGIN_X, TOP, lh) + 10
    pic = store(card["image"](width, pic_h), greys)
    ay = y + pic_h + 22
    render._draw_lines(d, al, font(size), MARGIN_X, ay, lh)
    out = render._to_1bit(img)
    _grades(out, intervals)
    big_h = min(STRIP_Y, round(card["image_h"] * 2.2))
    big = store(card["image"](W, big_h), greys)
    meta = dict(hide=[], qstrip="question_zoom", choices=None, masks=[[MARGIN_X - 6, ay - 8, width + 12, STRIP_Y - ay, 0]],
                pic=dict(name=pic["name"], x=MARGIN_X, y=y),
                zoom=dict(name=big["name"], x=0, y=(STRIP_Y - big_h) // 2, masks=[]))
    raw = render.pack(out)
    return zlib.compress(raw, 9), zlib.crc32(raw), meta, [pic, big]


def _occlusion(card, intervals, greys):
    """A diagram with one label asked about and the others covered. The line above it holds the prompt, and the answer
    in its place: the question view's pixels for that line follow the frame, as a patch."""
    pw, ph = 704, 320
    x0, y0 = MARGIN_X, 96
    pic = store(card["image"](pw, ph), greys)
    img = Image.new("L", (W, H), 255)
    ImageDraw.Draw(img).text((MARGIN_X, 44), card["back"], font=font(24), fill=0)
    bx, by, bw, bh = card["boxes"](pw, ph)[card["asked"]]
    ImageDraw.Draw(img).rectangle([x0 + bx - 3, y0 + by - 3, x0 + bx + bw + 2, y0 + by + bh + 2], outline=0, width=2)
    out = render._to_1bit(img)
    _grades(out, intervals)
    q = Image.new("L", (W, H), 255)
    ImageDraw.Draw(q).text((MARGIN_X, 44), card["front"], font=font(24, True), fill=0)
    head = (MARGIN_X, 40, 704, 40)

    def masks(w, h, ox, oy):
        boxes = card["boxes"](w, h)
        out_ = [[ox + x, oy + y, bw_, bh_, 3] for i, (x, y, bw_, bh_) in enumerate(boxes) if i != card["asked"]]
        x, y, bw_, bh_ = boxes[card["asked"]]
        return out_ + [[ox + x - 4, oy + y - 4, bw_ + 8, bh_ + 8, 2]]

    big = store(card["image"](W, STRIP_Y - 16), greys)
    meta = dict(hide=[], qstrip="question_zoom", choices=None, masks=masks(pw, ph, x0, y0), patch=list(head),
                pic=dict(name=pic["name"], x=x0, y=y0),
                zoom=dict(name=big["name"], x=0, y=8, masks=masks(W, STRIP_Y - 16, 0, 8)))
    raw = render.pack(out) + _pack_rect(render._to_1bit(q), *head)
    return zlib.compress(raw, 9), zlib.crc32(raw), meta, [pic, big]
