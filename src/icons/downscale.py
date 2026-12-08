#!/usr/bin/env python3
"""master/*.png (1024) -> src/icons_png/tb{NN}_{size}.png。

Lanczos 缩放 + 分档锐化：小档线条宁粗勿细、色块宁满勿空，锐化以
24 档 4 倍放大不发虚为准（32 轻、24 中、16 重）。
"""
import os
from PIL import Image, ImageFilter

HERE = os.path.dirname(os.path.abspath(__file__))
NAMES = ['open', 'close', 'first', 'prev', 'next', 'last', 'zoomin',
         'zoomout', 'fitpage', 'rotate_left', 'rotate_right', 'single',
         'dual', 'cont', 'panel', 'pdf', 'health']
# 16 档专用稿（字样不可辨时换纯造型版）：图标名 -> master 名
SMALL_OVERRIDE = {'rotate_left': 'rotate_left_s', 'rotate_right': 'rotate_right_s'}
OUT = os.path.join(HERE, '..', 'icons_png')
os.makedirs(OUT, exist_ok=True)
SHARP = {32: (1.2, 85, 1), 24: (1.0, 100, 1), 16: (0.9, 120, 1)}
for i, name in enumerate(NAMES):
    master = Image.open(os.path.join(HERE, 'master', name + '.png')).convert('RGBA')
    for size, (radius, percent, thr) in SHARP.items():
        src = master
        if size == 16 and name in SMALL_OVERRIDE:
            src = Image.open(os.path.join(
                HERE, 'master', SMALL_OVERRIDE[name] + '.png')).convert('RGBA')
        im = src.resize((size, size), Image.LANCZOS)
        im = im.filter(ImageFilter.UnsharpMask(radius=radius, percent=percent, threshold=thr))
        im.save(os.path.join(OUT, f'tb{i:02d}_{size}.png'), optimize=True)
print('wrote', len(NAMES) * len(SHARP), 'pngs to', os.path.normpath(OUT))
