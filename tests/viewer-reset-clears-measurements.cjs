// 阅片台「复位视图」回归：画一个距离测量后点重置，测量标注必须消失。
// 用法：node tests/viewer-reset-clears-measurements.cjs [nifti.gz] [dist 根目录]
//   dist 根目录默认 viewer-src/dist（源码构建产物）。
const fs = require('node:fs');
const path = require('node:path');
const http = require('node:http');
const assert = require('node:assert/strict');
const puppeteer = require('../viewer-web/node_modules/puppeteer-core');

const niftiPath = process.argv[2]
  || 'D:/medical_public_samples/lung/images/LIDC-IDRI-0001_img.nii.gz';
const root = path.resolve(process.argv[3] || path.join(__dirname, '../viewer-src/dist'));
const pause = (ms) => new Promise((r) => setTimeout(r, ms));

const server = http.createServer((req, res) => {
  if (req.url === '/favicon.ico') { res.writeHead(204); res.end(); return; }
  const rel = req.url === '/' ? '/index.html' : req.url.split('?')[0];
  const file = path.resolve(root, '.' + rel);
  if (!file.startsWith(root + path.sep) || !fs.existsSync(file)) { res.writeHead(404); res.end(); return; }
  res.setHeader('Content-Type', file.endsWith('.js') ? 'application/javascript'
    : file.endsWith('.html') ? 'text/html' : 'application/octet-stream');
  fs.createReadStream(file).pipe(res);
});

const countAnnotations = (page) => page.evaluate(() => {
  const axial = document.getElementById('viewport-axial');
  const groups = axial ? axial.querySelectorAll('svg g[data-annotation-uid]') : [];
  return groups.length;
});

(async () => {
  assert(fs.existsSync(niftiPath), `找不到测试用 NIfTI: ${niftiPath}`);
  assert(fs.existsSync(path.join(root, 'index.html')), `找不到查看器页面: ${root}`);
  await new Promise((r) => server.listen(0, '127.0.0.1', r));

  const browser = await puppeteer.launch({
    executablePath: 'C:/Program Files/Google/Chrome/Application/chrome.exe',
    headless: 'new',
    args: ['--enable-unsafe-swiftshader', '--use-gl=swiftshader', '--ignore-gpu-blocklist', '--no-sandbox'],
  });
  const page = await browser.newPage();
  await page.setViewport({ width: 1200, height: 900 });
  const logs = [];
  page.on('console', (m) => logs.push(`[${m.type()}] ${m.text()}`));
  page.on('pageerror', (e) => logs.push(`[pageerror] ${e.message}`));

  try {
    await page.goto(`http://127.0.0.1:${server.address().port}/`, { waitUntil: 'networkidle2', timeout: 60000 });

    const input = await page.$('#fileInput');
    assert(input, '页面里没有 #fileInput');
    await input.uploadFile(niftiPath);
    await page.waitForFunction(() => {
      const name = document.getElementById('seriesName');
      return name && !/未加载序列/.test(name.textContent || '');
    }, { timeout: 180000 });
    await pause(5000);

    // 选距离测量，在轴位视口里拖一条线
    await page.click('#btnDistance');
    await pause(300);
    const box = await (await page.$('#viewport-axial')).boundingBox();
    assert(box && box.width > 50 && box.height > 50, '轴位视口尺寸异常');
    const x1 = box.x + box.width * 0.35;
    const y1 = box.y + box.height * 0.4;
    const x2 = box.x + box.width * 0.65;
    const y2 = box.y + box.height * 0.6;
    await page.mouse.move(x1, y1);
    await page.mouse.down();
    for (let i = 1; i <= 8; i += 1) {
      await page.mouse.move(x1 + ((x2 - x1) * i) / 8, y1 + ((y2 - y1) * i) / 8);
      await pause(40);
    }
    await page.mouse.up();
    await pause(800);

    const before = await countAnnotations(page);
    assert(before > 0, `画完距离测量后没看到标注（g[data-annotation-uid]=${before}）`);

    await page.click('#btnReset');
    await pause(800);

    const after = await countAnnotations(page);
    assert.equal(after, 0, `点重置后测量标注还在（${after} 个）`);

    const status = await page.evaluate(() => (document.getElementById('statusLeft') || {}).textContent || '');
    console.log(JSON.stringify({ ok: true, before, after, status }));
  } catch (error) {
    console.error(logs.slice(-40).join('\n'));
    throw error;
  } finally {
    await browser.close();
    server.close();
  }
})().catch((error) => {
  console.error('FAIL:', error.message);
  process.exit(1);
});
