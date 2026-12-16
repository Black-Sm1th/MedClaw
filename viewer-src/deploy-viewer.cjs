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
// 宿主 HTML 保留自己的桥接脚本和样式。只同步主包引用与构建时生成的首屏样式。
const styleBlock = /<style\s+id=["']medclaw-viewer-css["']>[^]*?<\/style>/i;
const builtHtml = fs.readFileSync(path.join(source, 'index.html'), 'utf8');
const viewerStyle = builtHtml.match(styleBlock)?.[0];
if (!viewerStyle?.includes('.topbar-hidden-imports')) throw new Error('Missing viewer CSS. Rebuild before deploying.');
const html = fs.readFileSync(htmlPath, 'utf8');
if (!/<\/head>/i.test(html) || !/bundle\.[a-z0-9]+\.js/i.test(html)) throw new Error('Invalid host HTML');
// Append after the host's existing head styles, matching style-loader's former cascade.
const nextHtml = html.replace(styleBlock, '')
  .replace(/bundle\.[a-z0-9]+\.js/gi, bundle)
  .replace(/<\/head>/i, () => viewerStyle + '</head>');
for (const entry of fs.readdirSync(source, { withFileTypes: true })) {
  if (entry.name === 'index.html' || entry.name === 'webgl2-compat.js') continue;
  fs.cpSync(path.join(source, entry.name), path.join(target, entry.name), { recursive: true });
}
fs.writeFileSync(htmlPath, nextHtml);
// 不再重写 <div class="d3-controls">：宿主 index.html 里已经有 3D 外观下拉框
// 和密度滑杆，写死一份会把下拉框冲掉（2026-12-11）。
// 构建目录里的 viewer-web 是客户端实际从磁盘读的那份，一并同步，
// 否则改了仓库里的 dist，跑起来的 exe 还是旧页面。
const releases = [
  path.resolve(__dirname, '../qt6_8_3-Release/release/viewer-web/cornerstone3d'),
  path.resolve(__dirname, '../build/Desktop_Qt_6_8_3_MSVC2022_64bit_Release/release/viewer-web/cornerstone3d'),
  path.resolve(__dirname, '../build/Desktop_Qt_6_8_3_MSVC2022_64bit_Debug/debug/viewer-web/cornerstone3d'),
  // 本机实际构建/安装的目录（deploy 之前漏了这两个，导致改了页面却还是旧 bundle）
  path.resolve(__dirname, '../build/qt6_8_3-Release/release/viewer-web/cornerstone3d'),
  path.resolve('D:/workspace/AetherStudy/client/viewer-web/dist/cornerstone3d'),
];
const synced = releases.filter((dir) => {
  if (!fs.existsSync(dir)) return false;
  fs.cpSync(target, dir, { recursive: true });
  return true;
});
console.log(JSON.stringify({ source: sourceName, bundle, target, synced }));
