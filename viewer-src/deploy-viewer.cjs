const fs = require('fs');
const path = require('path');

// dist-qt515 是 Qt 5.15 专用构建的目录；现在的构建直接输出到 dist。
// 两个都认，免得换构建环境后还要改脚本。
const sourceName = ['dist-qt515', 'dist'].find((name) =>
  fs.existsSync(path.join(__dirname, name))
);
if (!sourceName) throw new Error('Build output missing (run npm run build first)');
const source = path.join(__dirname, sourceName);
const target = path.resolve(__dirname, '../viewer-web/dist/cornerstone3d');
const htmlPath = path.join(target, 'index.html');
const bundle = fs.readdirSync(source).find((n) => /^bundle\.[a-z0-9]+\.js$/i.test(n));
if (!bundle) throw new Error('Build output missing');
// 主包、分包（46/113/588/856…）、worker、wasm 必须一起拷：只更新主包会让
// 懒加载分包在运行时 404（2026-12-10：bundle.stripdel01.js 引用的 468/646/694/704
// 全都不在服务目录里，NIfTI/JPEG 解码和 3D 直接失效）。
// 宿主整合用的 index.html 保留不动，最后只改它的 bundle 引用。
for (const entry of fs.readdirSync(source, { withFileTypes: true })) {
  if (entry.name === 'index.html' || entry.name === 'webgl2-compat.js') continue;
  fs.cpSync(path.join(source, entry.name), path.join(target, entry.name), { recursive: true });
}
const html = fs.readFileSync(htmlPath, 'utf8');
if (!/bundle\.[a-z0-9]+\.js/i.test(html)) throw new Error('Host bundle reference missing');
fs.writeFileSync(htmlPath, html.replace(/bundle\.[a-z0-9]+\.js/gi, bundle));
const patchedHtml = fs.readFileSync(htmlPath, 'utf8');
const controlsStart = patchedHtml.indexOf('<div class="d3-controls">');
if (controlsStart >= 0) {
  const controlsEnd = patchedHtml.indexOf('</div>', controlsStart);
  if (controlsEnd > controlsStart) {
    const next = `${patchedHtml.slice(0, controlsStart)}<div class="d3-controls"><input id="volumeShift" type="range" min="-1000" max="1000" step="10" value="-280" title="原始 3D 密度"/><output id="volumeShiftValue" for="volumeShift">-280</output></div>${patchedHtml.slice(controlsEnd + 6)}`;
    fs.writeFileSync(htmlPath, next);
  }
}
// 构建目录里的 viewer-web 是客户端实际从磁盘读的那份，一并同步，
// 否则改了仓库里的 dist，跑起来的 exe 还是旧页面。
const releases = [
  path.resolve(__dirname, '../qt6_8_3-Release/release/viewer-web/cornerstone3d'),
  path.resolve(__dirname, '../build/Desktop_Qt_6_8_3_MSVC2022_64bit_Release/release/viewer-web/cornerstone3d'),
  path.resolve(__dirname, '../build/Desktop_Qt_6_8_3_MSVC2022_64bit_Debug/debug/viewer-web/cornerstone3d'),
];
const synced = releases.filter((dir) => {
  if (!fs.existsSync(dir)) return false;
  fs.cpSync(target, dir, { recursive: true });
  return true;
});
console.log(JSON.stringify({ source: sourceName, bundle, target, synced }));
