"""Makes the fonts in this directory. Needs fonttools; run it only to change them."""

import pathlib

from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.ttLib import TTCollection
from fontTools.ttLib.tables.TupleVariation import TupleVariation

HERE = pathlib.Path(__file__).parent


def box(left, right, top):
    pen = TTGlyphPen(None)
    if right > left:
        pen.moveTo((left, 0))
        pen.lineTo((left, top))
        pen.lineTo((right, top))
        pen.lineTo((right, 0))
        pen.closePath()
    return pen.glyph()


def build(family, chars, weight=400, variable=False):
    """Every glyph is a box 100 units wide, in an advance of 500."""
    names = [".notdef"] + [f"u{ord(c):04X}" for c in chars]
    fb = FontBuilder(1000, isTTF=True)
    fb.setupGlyphOrder(names)
    fb.setupCharacterMap({ord(c): f"u{ord(c):04X}" for c in chars})
    glyphs = {n: box(100, 200, 500 if n == "u0078" else 700) for n in names}
    if " " in chars:
        glyphs["u0020"] = box(0, 0, 0)
    fb.setupGlyf(glyphs)
    fb.setupHorizontalMetrics({n: (500, 0 if n == "u0020" else 100) for n in names})
    fb.setupHorizontalHeader(ascent=800, descent=-200)
    fb.setupNameTable({"familyName": family, "styleName": "Regular"})
    fb.setupOS2(sTypoAscender=800, sTypoDescender=-200, sxHeight=500,
                usWeightClass=weight, version=4)
    fb.setupPost(underlinePosition=-100, underlineThickness=50)
    if variable:
        fb.setupFvar([("wght", 100, 400, 900, "Weight")], [])
        # At 900, boxes are 300 wide and advances 700.
        points = [(0, 0), (0, 0), (200, 0), (200, 0), (0, 0), (200, 0), (0, 0), (0, 0)]
        fb.setupGvar({
            n: [TupleVariation({"wght": (0, 1, 1)}, points)] for n in names if n != "u0020"
        })
    return fb.font


build("TWB Variable", " Hx", variable=True).save(HERE / "variable.ttf")
collection = TTCollection()
collection.fonts = [build("TWB First", "H"), build("TWB Second", "x\u05d0\u05d1", weight=700)]
collection.save(HERE / "collection.ttc")
