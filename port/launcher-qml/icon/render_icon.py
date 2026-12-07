# render_icon.py <svg> <outdir> : renders the icon at the sizes Windows and Linux use, writes the .ico and a preview sheet (dark and light backgrounds)
import sys
from pathlib import Path
from PySide6.QtCore import QByteArray, QRectF, Qt
from PySide6.QtGui import QGuiApplication, QImage, QPainter, QColor
from PySide6.QtSvg import QSvgRenderer

app = QGuiApplication(sys.argv[:1])
svg, out = Path(sys.argv[1]), Path(sys.argv[2]); out.mkdir(parents=True, exist_ok=True)
r = QSvgRenderer(QByteArray(svg.read_bytes()))
SIZES = (256, 128, 64, 48, 32, 24, 16)
def render(s):
    im = QImage(s, s, QImage.Format_ARGB32); im.fill(Qt.transparent)
    p = QPainter(im); p.setRenderHint(QPainter.Antialiasing); p.setRenderHint(QPainter.SmoothPixmapTransform); r.render(p, QRectF(0, 0, s, s)); p.end()
    return im
for s in SIZES + (512,):
    render(s).save(str(out / f"{svg.stem}_{s}.png"))
# preview: each size on a dark and a light strip, small ones also blown up 4x (pixel view)
W = 1100; sheet = QImage(W, 420, QImage.Format_ARGB32); sheet.fill(QColor(30, 30, 33))
p = QPainter(sheet)
p.fillRect(0, 210, W, 210, QColor(236, 234, 228))
for row, y0 in ((0, 0), (1, 210)):
    x = 20
    for s in SIZES:
        im = render(s); p.drawImage(x, y0 + 20 + (128 - min(s, 128)) // 2, im.scaled(min(s, 128), min(s, 128)) if s > 128 else im); x += max(s if s <= 128 else 128, 24) + 24
    for s in (32, 16):
        big = render(s).scaled(s * 4, s * 4, Qt.IgnoreAspectRatio, Qt.FastTransformation); p.drawImage(x, y0 + 20, big); x += s * 4 + 24
p.end(); sheet.save(str(out / f"{svg.stem}_sheet.png"))
# .ico with the Windows sizes (Pillow writes the container)
from PIL import Image
Image.open(out / f"{svg.stem}_256.png").save(out / f"{svg.stem}.ico", sizes=[(s, s) for s in SIZES])
print("written", out)
