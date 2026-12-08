// Judy 图标包渲染管线（v1.2.0 补建，替代 v1.1.0 未留档的临时脚本）：
// 她的 SVG 源稿（files/judy-icons/extracted/toolbar_icons/svg/，viewBox
// 24）与小尺寸变体（src/icons/judy_variants/）经 resvg 4x 超采样渲染为
// 1024 主稿 src/icons/judy_master/*.png，再由 downscale_judy.py 分档
// 缩小+锐化。映射 = main.cpp 的 TbIcon 顺序；tb01（关闭）是自研 A7 迷你
// 书+红叉，不在本管线内、永不覆写。
const fs = require('fs');
const path = require('path');
const { Resvg } = require('@resvg/resvg-js') // 需自行 npm install @resvg/resvg-js;
const SVGDIR = require('path').join(__dirname, 'judy_svg'); // 工具栏图标 SVG 源目录（本地留存）
const VARDIR = require('path').join(__dirname, 'judy_variants');
const OUT = require('path').join(__dirname, 'judy_master');
fs.mkdirSync(OUT, { recursive: true });
// TbIcon 序 -> Judy svg 文件名（tb01 关闭跳过）
const MAP = {
  0: '01_open_folder', 2: '12_first_page', 3: '13_prev_page', 4: '14_next_page',
  5: '15_last_page', 6: '21_zoom_in', 7: '20_zoom_out', 8: '27_fit_page',
  9: '23_rotate_ccw_90', 10: '24_rotate_cw_90', 11: '18_multi_page_stack',
  12: '17_two_page_view', 13: '16_continuous_scroll', 14: '10_sidebar_view',
  15: '22_export_pdf', 16: '06_table_check',
};
function render(svgPath, outPng) {
  const svg = fs.readFileSync(svgPath, 'utf8');
  const r = new Resvg(svg, { fitTo: { mode: 'width', value: 1024 } });
  fs.writeFileSync(outPng, r.render().asPng());
}
for (const [idx, name] of Object.entries(MAP)) {
  const nn = String(idx).padStart(2, '0');
  render(path.join(SVGDIR, name + '.svg'), path.join(OUT, `tb${nn}.png`));
}
for (const f of fs.readdirSync(VARDIR)) {
  if (f.endsWith('.svg')) render(path.join(VARDIR, f), path.join(OUT, f.replace('.svg', '.png')));
}
console.log('masters rendered to', OUT);
