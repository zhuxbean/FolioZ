// 工具栏图标离线渲染管线（第三轮生产方式）：
//   src/icons/*.svg（256 viewBox 矢量稿） --resvg @1024--> master/*.png
//   master/*.png --PIL Lanczos+锐化--> src/icons_png/tb{NN}_{16|24|32}.png
// 依赖：@resvg/resvg-js（npm i @resvg/resvg-js，或复用
// hidden_files/icon-r4-tools/node_modules）、Python3 + PIL（跑 downscale.py）。
// 用法：node render_icons.cjs && python3 downscale.py
const fs = require('fs');
const path = require('path');
let Resvg;
try {
    ({ Resvg } = require('@resvg/resvg-js'));
} catch (e) {
    const alt = path.join(__dirname, '..', '..', 'hidden_files', 'icon-r4-tools',
                          'node_modules', '@resvg', 'resvg-js');
    ({ Resvg } = require(alt));
}
// 枚举序与 main.cpp 的 TbIcon 一致，编号即资源/文件名序。
const NAMES = ['open', 'close', 'first', 'prev', 'next', 'last', 'zoomin',
               'zoomout', 'fitpage', 'rotate_left', 'rotate_right', 'single',
               'dual', 'cont', 'panel', 'pdf', 'health'];
// 附加稿：左/右旋的 16 档专用版（只留弯箭头、无 90° 字样、略放大加粗）。
const EXTRA = ['rotate_left_s', 'rotate_right_s'];
const masterDir = path.join(__dirname, 'master');
fs.mkdirSync(masterDir, { recursive: true });
for (const name of NAMES.concat(EXTRA)) {
    const svg = fs.readFileSync(path.join(__dirname, name + '.svg'), 'utf8');
    const r = new Resvg(svg, {
        fitTo: { mode: 'width', value: 1024 },
        font: { loadSystemFonts: true, defaultFontFamily: 'DejaVu Sans' },
    });
    fs.writeFileSync(path.join(masterDir, name + '.png'), r.render().asPng());
    console.log('master', name);
}
