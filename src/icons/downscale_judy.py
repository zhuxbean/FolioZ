#!/usr/bin/env python3
"""judy_master/*.png (1024) -> src/icons_png/tb{NN}_{size}.png。

与第三轮自研管线同一参数口径：Lanczos 缩放 + 分档锐化
（32 轻、24 中、16 重）。小尺寸变体（judy_variants 的稿）只替换对应
档位：pdf 16/24、health 16、rotl/rotr 16/24、fitpage 16、panel 16。
tb01（关闭，自研 A7 迷你书+红叉）不在本管线内，永不覆写。
"""
import os
from PIL import Image, ImageFilter

HERE = os.path.dirname(os.path.abspath(__file__))
MASTER = os.path.join(HERE, 'judy_master')
OUT = os.path.join(HERE, '..', 'icons_png')
SHARP = {32: (1.2, 85, 1), 24: (1.0, 100, 1), 16: (0.9, 120, 1)}
# (图标序, 档) -> 变体主稿名（无扩展名）
OVERRIDE = {
    (15, 24): 'pdf_s24', (15, 16): 'pdf_s16',
    (16, 16): 'health_s16',
    (9, 24): 'rotl_s24', (9, 16): 'rotl_s16',
    (10, 24): 'rotr_s24', (10, 16): 'rotr_s16',
    (8, 16): 'fitpage_s16',
    (14, 16): 'panel_s16',
}
n = 0
for i in range(17):
    if i == 1:
        continue  # 关闭：自研图标，不覆写
    base = Image.open(os.path.join(MASTER, f'tb{i:02d}.png')).convert('RGBA')
    for size, (radius, percent, thr) in SHARP.items():
        src = base
        ov = OVERRIDE.get((i, size))
        if ov:
            src = Image.open(os.path.join(MASTER, ov + '.png')).convert('RGBA')
        im = src.resize((size, size), Image.LANCZOS)
        im = im.filter(ImageFilter.UnsharpMask(radius=radius, percent=percent, threshold=thr))
        im.save(os.path.join(OUT, f'tb{i:02d}_{size}.png'), optimize=True)
        n += 1
print('wrote', n, 'pngs to', os.path.normpath(OUT))
