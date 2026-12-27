"""Regenerate the logo assets with Python and Pillow."""

from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


ROOT = Path(__file__).resolve().parent
SIZES = (16, 20, 24, 28, 32, 40, 48, 56, 64, 96, 128, 256)
# Trace of the selected 1254 px artwork, including its asymmetric S cutout.
# Keep a little graphite under the coloured faces to avoid antialiasing seams.
VIEW = (155, 154, 944)
GRAPHITE = '#354559'
FACES = (
    (GRAPHITE, [(213, 790), (213, 407), (390, 235), (918, 235), (940, 235),
                (706, 445), (559, 445), (301, 702), (330, 702), (213, 819)]),
    (GRAPHITE, [(254, 1017), (437, 829), (674, 829), (911, 591),
                (1041, 591), (1041, 846), (868, 1017)]),
    ('#6CAFB0', [(918, 235), (1038, 235), (1038, 465), (911, 591),
                 (560, 591), (706, 445)]),
    ('#96A3D5', [(213, 790), (301, 702), (665, 702), (539, 829),
                 (457, 829), (276, 1017), (213, 1017)]),
)


def raster(size):
    left, top, extent = VIEW
    # Sample each frame directly from the polygons, with extra precision for the tray.
    width = max(512, size * 4)
    scale = width / extent
    canvas = Image.new('RGBA', (width, width))
    draw = ImageDraw.Draw(canvas)
    for color, points in FACES:
        draw.polygon([(round((x - left) * scale), round((y - top) * scale))
                      for x, y in points], fill=color)
    return canvas.resize((size, size), Image.Resampling.LANCZOS)


def write_svg():
    left, top, extent = VIEW
    lines = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="{left} {top} {extent} {extent}">',
             '  <title>SysDashWidget</title>']
    for color, points in FACES:
        coords = ' '.join(f'{x},{y}' for x, y in points)
        lines.append(f'  <polygon fill="{color}" points="{coords}"/>')
    lines.append('</svg>')
    (ROOT / 'SysDashWidget.svg').write_text('\n'.join(lines) + '\n', encoding='utf-8', newline='\n')


def write_preview(icons):
    preview = Image.new('RGBA', (504, 240), '#EDF2F5')
    draw = ImageDraw.Draw(preview)
    draw.rectangle((252, 0, 503, 239), fill='#11161F')
    draw.line((0, 161, 251, 161), fill='#CBD7E0')
    draw.line((252, 161, 503, 161), fill='#344356')
    font = ImageFont.load_default(size=12)
    for left, text in ((0, '#354659'), (252, '#AABBCB')):
        preview.alpha_composite(icons[128], (left + 62, 17))
        for center, size in zip((50, 100, 152, 206), (16, 20, 24, 32)):
            x = left + center
            preview.alpha_composite(icons[size], (x - size // 2, 192 - size // 2))
            draw.text((x, 222), str(size), fill=text, font=font, anchor='mm')
    preview.convert('RGB').save(ROOT / 'logo-preview.png', optimize=True)


def main():
    icons = {size: raster(size) for size in SIZES}
    write_svg()
    raster(1024).save(ROOT / 'SysDashWidget.png', optimize=True)
    icons[256].save(ROOT / 'SysDashWidget.ico', sizes=[(s, s) for s in SIZES],
                    append_images=[icons[s] for s in SIZES if s != 256])
    write_preview(icons)


if __name__ == '__main__':
    main()
