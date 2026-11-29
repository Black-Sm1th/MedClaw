# 阅片台前端源码（恢复版）

这里是 `build/cornerstone-qt515-compat/` 在 **2026-11-24 随 `build/` 一起被清空** 之后，
从 ZCode 会话库（`~/.zcode/cli/db/db.sqlite` 的 `part.state.metadata.readFileState.content`）
恢复出来的源码工程。

## 各文件来源（不是同一时刻的快照，务必先看版本）

| 文件 | 来源 | 时刻 |
|---|---|---|
| `src/main.js` | 会话库整份快照 + 按时间序重放（`tests/full-replay-mainjs.py`），再补回 bundle 里手打的桥接 | 基座 2026-09-24 11:17:28，重放到 2026-10-22（含 mgz）；另含重定向桥接、绑定自愈、标签图兜底 |
| `src/mask-surface.js` | 同上 | 2026-09-24 |
| `src/ui-shell.js` | 同上 | 2026-11-18（含 `#seriesStrip` 结构） |
| `src/series-strip.js` | **从线上 bundle 的 `window.__medclawSetSeriesStrip` 反写**（bundle 里是手打进去的，src 快照里没有） | 行为对齐线上 bundle |
| `src/style.css` | 从线上 `bundle.stripdel01.js` 里未压缩的 CSS 字符串导出（`tests/extract-viewer-theme.py`） | 线上最终态 |
| `src/vtk-webgl-patch.js` | `D:\workspace\cornerstone3d\src` 的副本 + 按线上 bundle 补了 shader 属性位置补丁与 WebGL2 文案 | 2026-09-15 基底 |
| `index.html` | 从线上部署页抽 body 骨架、剥掉宿主脚本（`tests/make-viewer-src-index.py`） | 线上最终态 |
| `package.json` | 按 `D:\workspace\cornerstone3d` 的依赖表重建 | — |
| `webpack.config.js` / `server.js` | 重建（`target: es2017` 对 Qt 5.15 / Chromium 87） | — |
| `deploy-viewer.cjs` | 会话库快照 | 2026-11-19 |

## 已知缺口

1. `main.js` 已重放到 **2026-10-22（含 mgz 支持）**；11-18 之后宿主侧两件事已补：
   - 缩略图条「×」：`src/series-strip.js`（按 bundle 行为重写，`window.__medclawSetSeriesStrip`，
     点条目/删除走 `console.log('MEDCLAW_MEDVIEW:{...}')` 回传宿主）；
   - 器官名：`maskNameFromFile()` 优先读 `window.__medclawLabelNames[文件名][labelId]`，内置 RADAR 表只做兜底。
2. 「重定向影像」`window.__medclawRedirect` 已用源码变量重写进 `main.js`（`installRedirectBridge()`），
   **不再需要** `tests/patch-viewer-redirect.py`；灰度图误判成标签图的兜底（唯一值 >256 抛 `__notLabelmap` +
   全是 mask 时把第一个提升为主图 + 状态栏提示）也已进 `summarizeLabelVolume()` / `splitNiftiFiles()`，
   `tests/patch-viewer-labelmap-guard.py` 只用于旧 bundle。
3. 与线上 bundle 做过一次中文文案差集（`build/ui-diff*.txt`），落在源码里的缺口已补齐：
   - 工具绑定丢失时的 `pointerdown` 自愈（`installToolBindingSelfHeal()`，切布局后会重新挂）；
   - VTK shader 属性位置补丁（`vertexDC`/`vertexMC` → location 0）。
   剩余差集 9 条均核实为压缩/模板串差异（同一文案不同变量名）或注释，无缺失功能；
   唯一行为差异：`get3DContext` 失败时我们返回 `null`（线上是 throw），错误文案已对齐
   「无法创建 WebGL2 上下文（体绘制需要 WebGL2）」——保留 `null` 是为了不触发 `Proxy(null)` 崩溃。
3. `vtk-webgl-patch.js` 没有会话快照，只有 D 盘旧副本；如果线上行为不同需要从 bundle 反推。
4. 宿主侧运行时文件不属于本工程，部署时才加：
   - `webgl2-compat.js`（Qt WebEngine getContext 重试）
   - `redirect.js`（「重定向影像」对话框，依赖 bundle 里的 `window.__medclawRedirect`）
   - `index.html` 里的 `[MedViewer]` 日志 / GPU 探针 / 宿主样式覆盖
5. 页面里那条 `404 (Not Found)` 是浏览器自动请求 `/favicon.ico`，与功能无关。

## 构建 / 运行

依赖直接用 D 盘工程的 `node_modules`（本机没有重新 `npm i`）：

```bash
cd viewer-src
cmd //c mklink /J node_modules D:\workspace\cornerstone3d\node_modules   # 只需一次
node node_modules/webpack-cli/bin/cli.js --mode production --config webpack.config.js
node server.js 3021        # http://127.0.0.1:3021/
```

产物在 `viewer-src/dist/`，**不要**在验证通过前覆盖 `viewer-web/dist/cornerstone3d/`。

## 构建 / 冒烟结果（2026-11-29，本机）

- webpack 5.108 / node 24，`--mode production` **约 25 秒编译通过**；
  主包 `bundle.71dbd62c.js` **4.44MB**（线上 `bundle.stripdel01.js` 4.45MB），
  另有 `216.bundle.*.js` 3.28MB（vendor，对齐线上的 `43.bundle.*`）、`workers/`、两个 wasm。
- `node server.js 3021` + `tests/viewer-src-smoke.cjs`（Chrome headless + SwiftShader）**PASS**：
  - `Cornerstone3D 四视图应用启动完成!`，5 个 `.viewport-element`、`#maskList` 存在；
  - 调 `__medclawSetSeriesStrip([2 项], active)` 后条可见、`.active` 正确，
    点「×」回传 `MEDCLAW_MEDVIEW:{"type":"remove",...}`；
  - `window.__medclawRedirect` 的 4 个 API 都在，无体数据时 `applyOrientation` 优雅返回
    `{ok:false,error:'no volume'}`；
  - headless 软渲染下 WebGL 上下文会丢、3D 被禁用，属预期。
- 页面里 `GPU 渲染档位: [object Object]` 不是 bug：把对象参数 JSON 化的那段脚本在部署页
  的内联脚本里（宿主补丁），本工程没有收录。

