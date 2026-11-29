/**
 * 影像 SDK 挂载时注入的 UI 骨架。
 * 布局对齐 MediView DICOM Viewer 设计稿。
 */
export function buildViewerShell(options = {}) {
  const {
    showToolbar = true,
    showStatusBar = true,
    showImport = true,
    showDiagnostic = true,
  } = options;

  const importBlock = `
    <div class="topbar-hidden-imports" ${showImport ? '' : 'hidden'}>
      <label id="btnImportFiles" class="btn-primary upload-control">导入文件
        <input type="file" id="fileInput" multiple accept=".dcm,.dicom,.ima,.nii,.nii.gz" />
      </label>
      <label id="btnImportFolder" class="btn-secondary upload-control">导入文件夹
        <input type="file" id="folderInput" webkitdirectory directory multiple accept=".dcm,.dicom,.ima,*" />
      </label>
      <span id="fileInfo" class="file-info">未加载数据</span>
    </div>`;

  const toolbar = showToolbar
    ? `
  <div class="topbar">
    <div class="logo"><b>◆</b> MediView <span style="color:var(--muted);font-weight:400;font-size:12px">DICOM Viewer</span></div>
    <div class="patient-chip" id="patientChip">未加载影像</div>
    ${importBlock}
  </div>
  <div class="toolbar-wrap">
    <div id="toolbar" class="cs3d-toolbar" data-cs3d-part="toolbar">
      <div class="tgroup">
        <button type="button" class="tbtn active" data-tool="pan" id="btnPan"><span class="tip">移动 (Pan)</span></button>
        <button type="button" class="tbtn" data-tool="zoom" id="btnZoom"><span class="tip">放大缩小 (Zoom)</span></button>
        <button type="button" class="tbtn" data-tool="wwwc" id="btnWwwc"><span class="tip">窗宽窗位 (W/L)</span></button>
        <button type="button" class="tbtn" data-tool="cross" id="btnCrosshairs"><span class="tip">十字线 (Crosshair)</span></button>
      </div>
      <div class="tsep"></div>
      <div class="tgroup">
        <button type="button" class="tbtn" data-tool="distance" id="btnDistance"><span class="tip">距离测量</span></button>
        <button type="button" class="tbtn" data-tool="angle" id="btnAngle"><span class="tip">角度测量</span></button>
      </div>
      <div class="tsep"></div>
      <div class="tgroup">
        <button type="button" class="tbtn" id="btnReset"><span class="tip">复位视图</span></button>
      </div>
    </div>
  </div>`
    : `
  <div class="cs3d-toolbar-hidden" hidden>
    ${importBlock}
    <input id="volumeShift" type="range" min="-1000" max="1000" step="10" value="-280" />
    <output id="volumeShiftValue">-280</output>
    <button type="button" id="btnReset"></button>
    <button type="button" id="btnCrosshairs"></button>
  </div>`;

  const diagnostic = showDiagnostic
    ? `
  <div id="diagnosticPanel" class="diagnostic-panel">
    <div class="diagnostic-title">加载状态</div>
    <div id="diagnosticMessage">就绪，请导入 DICOM 序列或 NII/NII.GZ 文件</div>
  </div>`
    : `<div id="diagnosticPanel" class="diagnostic-panel hidden" hidden>
        <div id="diagnosticMessage"></div>
      </div>`;

  const statusBar = showStatusBar
    ? `
  <div class="bottombar" id="statusBar" data-cs3d-part="status">
    <div class="info" id="statusLeft">就绪</div>
    <span id="statusRight">Cornerstone3D Imaging SDK</span>
    <div class="playbtns">
      <button type="button" class="pbtn" id="btnCinePrev" title="上一张">◀</button>
      <button type="button" class="pbtn pbtn-play" id="btnCinePlay" title="播放">▶</button>
      <button type="button" class="pbtn" id="btnCineNext" title="下一张">▶</button>
      <label class="cine-fps" title="播放帧率">
        <input id="cineFpsInput" type="number" min="1" max="60" step="1" value="10" />
        <span>fps</span>
      </label>
      <label class="cine-loop">
        <span>循环</span>
        <button type="button" class="cine-switch active" id="btnCineLoop" title="循环" role="switch" aria-checked="true"></button>
      </label>
    </div>
    <div class="presets">
      <button type="button" class="preset-btn on" data-preset="soft">腹部</button>
      <button type="button" class="preset-btn" data-preset="lung">肺窗</button>
      <button type="button" class="preset-btn" data-preset="bone">骨窗</button>
      <button type="button" class="preset-btn" data-preset="brain">脑窗</button>
    </div>
  </div>`
    : `<div id="statusBar" hidden><span id="statusLeft"></span><span id="statusRight"></span></div>`;

  return `
${toolbar}
${diagnostic}
  <div class="series-strip" id="seriesStrip" hidden>
    <div class="series-strip-track" id="seriesStripTrack"></div>
  </div>
  <div class="main">
    <div class="left">
      <div class="panel-title">原始图像</div>
      <div class="source-preview-wrap">
        <canvas id="sourcePreview" class="source-preview"></canvas>
        <div class="source-preview-empty" id="sourcePreviewEmpty">加载影像后显示原图</div>
      </div>
      <div class="series-head">
        <div class="sname" id="seriesName">未加载序列</div>
        <div class="ssub" id="seriesSub"></div>
      </div>
      <div class="panel-title">Mask 列表 <span class="count" id="maskCount">0</span></div>
      <div class="mask-toolbar">
        <label class="mask-all-toggle" title="显示全部 Mask">
          <input type="checkbox" id="maskShowAll" />
          <span>显示全部</span>
        </label>
      </div>
      <div class="mask-list" id="maskList"></div>
      <div id="sliceList" hidden></div>
      <span id="sliceCount" hidden>0</span>
    </div>
    <div class="viewport-area">
      <div class="layout-bar" id="medclawLayoutToolbar">
        <button type="button" class="lbtn active" data-medclaw-layout="single">单图 · 轴向</button>
        <button type="button" class="lbtn" data-medclaw-layout="mpr">三视图 MPR</button>
        <button type="button" class="lbtn" data-medclaw-layout="four">四视图 MPR + 3D</button>
      </div>
      <div id="viewportGrid" class="cs3d-viewport-grid" data-cs3d-part="viewports" data-layout="single">
        <div class="viewport-container" id="container-axial">
          <div class="viewport-label">Axial</div>
          <div class="viewport-element" id="viewport-axial" data-cs3d-viewport="axial"></div>
          <canvas id="maskOverlay" class="mask-overlay" data-mask-overlay="axial"></canvas>
        </div>
        <div class="viewport-container" id="container-coronal">
          <div class="viewport-label">Coronal</div>
          <div class="viewport-element" id="viewport-coronal" data-cs3d-viewport="coronal"></div>
          <canvas id="maskOverlayCoronal" class="mask-overlay" data-mask-overlay="coronal"></canvas>
        </div>
        <div class="viewport-container" id="container-sagittal">
          <div class="viewport-label">Sagittal</div>
          <div class="viewport-element" id="viewport-sagittal" data-cs3d-viewport="sagittal"></div>
          <canvas id="maskOverlaySagittal" class="mask-overlay" data-mask-overlay="sagittal"></canvas>
        </div>
        <div class="viewport-container" id="container-3d">
          <div class="viewport-label">3D</div>
          <div class="viewport-element" id="viewport-3d" data-cs3d-viewport="3d"></div>
          <div class="d3-controls">
            <input id="volumeShift" type="range" min="-1000" max="1000" step="10" value="-280" title="原始 3D 密度" />
            <output id="volumeShiftValue" for="volumeShift">-280</output>
          </div>
        </div>
      </div>
    </div>
    <div class="right">
      <div class="panel-title">DICOM Tags</div>
      <div class="tag-filter"><input id="tagFilter" placeholder="过滤标签..." /></div>
      <div class="tag-list" id="tagList"></div>
    </div>
  </div>
${statusBar}`;
}

export function hasViewerShell(root) {
  return Boolean(
    root?.querySelector?.('#viewport-axial') ||
      root?.querySelector?.('[data-cs3d-viewport="axial"]')
  );
}
