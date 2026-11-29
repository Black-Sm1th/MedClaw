const fs = require('fs');
const path = require('path');
const source = path.join(__dirname, 'dist-qt515');
const target = path.resolve(__dirname, '../../viewer-web/dist/cornerstone3d');
const htmlPath = path.join(target, 'index.html');
const bundle = fs.readdirSync(source).find(n => /^bundle\.[a-f0-9]+\.js$/.test(n));
if (!bundle) throw new Error('Build output missing');
// Preserve the host integration HTML; copy only generated JS, WASM and workers.
for (const entry of fs.readdirSync(source, { withFileTypes: true })) {
  if (entry.name === 'index.html' || entry.name === 'webgl2-compat.js') continue;
  fs.cpSync(path.join(source, entry.name), path.join(target, entry.name), { recursive: true });
}
const html = fs.readFileSync(htmlPath, 'utf8');
if (!/bundle\.[a-f0-9]+\.js/.test(html)) throw new Error('Host bundle reference missing');
fs.writeFileSync(htmlPath, html.replace(/bundle\.[a-f0-9]+\.js/g, bundle));
const patchedHtml = fs.readFileSync(htmlPath, 'utf8');
const controlsStart = patchedHtml.indexOf('<div class="d3-controls">');
if (controlsStart >= 0) {
  const controlsEnd = patchedHtml.indexOf('</div>', controlsStart);
  if (controlsEnd > controlsStart) {
    const next = `${patchedHtml.slice(0, controlsStart)}<div class="d3-controls"><input id="volumeShift" type="range" min="-1000" max="1000" step="10" value="-280" title="原始 3D 密度"/><output id="volumeShiftValue" for="volumeShift">-280</output></div>${patchedHtml.slice(controlsEnd + 6)}`;
    fs.writeFileSync(htmlPath, next);
  }
}
const release = path.resolve(__dirname, '../qt6_8_3-Release/release/viewer-web/cornerstone3d');
if (fs.existsSync(release)) fs.cpSync(target, release, { recursive: true });
console.log(JSON.stringify({ bundle, target, release }));
