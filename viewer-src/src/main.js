// ============================================================
// Cornerstone3D 医学影像四视图 (Webpack build / SDK)
// 功能：轴位 + 矢状位 + 冠状位 + 3D体渲染
// 对外：CornerstoneViewer.mount(el, options) → 实例 API
// ============================================================

import viewerCss from './style.css';

// 必须在创建任何 VTK 实例之前安装（见下方 installVtkWebGlPatch）：
// 修复 getContext()===null 时 new Proxy(null) 导致的
// "Cannot create proxy with a non-object as target or handler"
import { installVtkWebGlPatch, installTinyCanvasWebGlGuard } from './vtk-webgl-patch.js';
import {
  init as csInit,
  RenderingEngine,
  Enums,
  volumeLoader,
  setVolumesForViewports,
  imageLoader,
  metaData,
  cornerstoneStreamingImageVolumeLoader,
  eventTarget,
  getRenderingCapabilities,
  getRenderingEngine,
  cache,
  setUseCPURendering,
  utilities as csUtilities,
} from '@cornerstonejs/core';

import {
  init as csToolsInit,
  addTool,
  ToolGroupManager,
  StackScrollTool,
  CrosshairsTool,
  ZoomTool,
  PanTool,
  WindowLevelTool,
  TrackballRotateTool,
  LengthTool,
  AngleTool,
  annotation as csAnnotation,
  Enums as ToolsEnums,
} from '@cornerstonejs/tools';

import cornerstoneDICOMImageLoader from '@cornerstonejs/dicom-image-loader';
import {
  cornerstoneNiftiImageLoader,
  createNiftiImageIdsAndCacheMetadata,
  init as niftiInit,
} from '@cornerstonejs/nifti-volume-loader';
import { buildViewerShell, hasViewerShell } from './ui-shell.js';

// Normal pages already have this stylesheet before first paint. Keep the
// standalone bundle usable when embedded in a shell without our HTML head.
if (!document.getElementById('medclaw-viewer-css')) {
  const style = document.createElement('style');
  style.id = 'medclaw-viewer-css';
  style.textContent = viewerCss;
  document.head.appendChild(style);
}
import { installSeriesStrip, refreshSeriesStrip } from './series-strip.js';
import { createDisplayLayers } from './display-layers.js';
import { inverse, niftiToLps, planeGeometry, referenceCorrection } from './layer-sampling.js';
import { VOLUME_PRESETS, VOLUME_PRESET_MAP, DEFAULT_VOLUME_PRESET } from './volume-presets.js';
import * as NiftiReader from 'nifti-reader-js';
// Mask 3D 面绘制：等值面提取 + 表面平滑
import { createMaskSurfaceLayer } from './mask-surface.js';
// DICOM 文件由本地 fileManager 注册，完整像素数据交给 Cornerstone loader
// 在 volume 创建后按需读取，避免排序阶段占满主线程。

installVtkWebGlPatch();
// vtk/Cornerstone 在创建体纹理时会用 4×4、4×1 的小 canvas 另开 WebGL2 上下文
// 探测纹素格式，探完再 loseContext。Intel 核显上 lose 任意 context 会把整块
// GPU 重置，正在用的 MPR/3D 上下文随之丢失（日志里的
// "CONTEXT_LOST_WEBGL: loseContext: context lost" 就是它）。正式视口建好后
// 直接拒绝这些探测 canvas 的 WebGL 请求，让探测走「不支持」分支。
installTinyCanvasWebGlGuard();

// ============================================================
// 常量
// ============================================================
const RENDERING_ENGINE_ID = 'MY_RENDERING_ENGINE';
const VOLUME_ID_PREFIX = 'cornerstoneStreamingImageVolume:CT_VOLUME';
const LOCAL_VOLUME_ID_PREFIX = 'localVolume:CT_VOLUME';

const VIEWPORT_IDS = {
  AXIAL: 'CT_AXIAL',
  SAGITTAL: 'CT_SAGITTAL',
  CORONAL: 'CT_CORONAL',
  D3: 'CT_3D',
};

const TOOL_GROUP_2D = 'TOOLGROUP_2D';
const TOOL_GROUP_3D = 'TOOLGROUP_3D';

// 窗宽窗位预设 (WW/WL)
const PRESETS = {
  soft:  { ww: 400,  wl: 40,  label: '腹部 (400/40)' },
  lung:  { ww: 1500, wl: -500, label: '肺窗 (1500/-500)' },
  bone:  { ww: 2000, wl: 300,  label: '骨窗 (2000/300)' },
  brain: { ww: 80,   wl: 40,   label: '脑窗 (80/40)' },
};

const DICOM_TAG_LABELS = {
  x00080018: ['SOPInstanceUID', 'UI'],
  x00080020: ['StudyDate', 'DA'],
  x00080050: ['AccessionNumber', 'SH'],
  x00080060: ['Modality', 'CS'],
  x00080070: ['Manufacturer', 'LO'],
  x00080080: ['InstitutionName', 'LO'],
  x00081030: ['StudyDescription', 'LO'],
  x0008103e: ['SeriesDescription', 'LO'],
  x00081090: ['ManufacturerModelName', 'LO'],
  x00100010: ['PatientName', 'PN'],
  x00100020: ['PatientID', 'LO'],
  x00100030: ['PatientBirthDate', 'DA'],
  x00100040: ['PatientSex', 'CS'],
  x00101010: ['PatientAge', 'AS'],
  x00180050: ['SliceThickness', 'DS'],
  x00181030: ['ProtocolName', 'LO'],
  x0020000d: ['StudyInstanceUID', 'UI'],
  x0020000e: ['SeriesInstanceUID', 'UI'],
  x00200011: ['SeriesNumber', 'IS'],
  x00200013: ['InstanceNumber', 'IS'],
  x00200032: ['ImagePositionPatient', 'DS'],
  x00280010: ['Rows', 'US'],
  x00280011: ['Columns', 'US'],
  x00280030: ['PixelSpacing', 'DS'],
  x00280100: ['BitsAllocated', 'US'],
  x00281050: ['WindowCenter', 'DS'],
  x00281051: ['WindowWidth', 'DS'],
  x00281052: ['RescaleIntercept', 'DS'],
  x00281053: ['RescaleSlope', 'DS'],
  x00281054: ['RescaleType', 'LO'],
};

const BLEND_MODES = {
  composite: Enums.BlendModes.COMPOSITE,
  mip:       Enums.BlendModes.MAXIMUM_INTENSITY_BLEND,
  minip:     Enums.BlendModes.MINIMUM_INTENSITY_BLEND,
  average:   Enums.BlendModes.AVERAGE_INTENSITY_BLEND,
};

// 3D 体渲染外观预设（来自 3D Slicer 的 presets.xml，见 volume-presets.js）。
// 不做任何不透明度偏移：Slicer 的预设在 Shift=0 下才是设计效果。
const AUTO_VOLUME_PRESET = 'Auto';
const AUTO_VOLUME_PRESET_LABEL = '默认（跟随窗宽窗位）';
const VOLUME_RENDERING_PRESETS = {};
VOLUME_PRESETS.forEach((preset) => {
  VOLUME_RENDERING_PRESETS[preset.name] = { label: preset.label, defaultOpacityShift: 0 };
});
// 3D Slicer 在「不选预设」时并不是没有外观，而是把 2D 的窗宽/窗位 + 阈值
// 抄成一套灰度 TF（黑→白）和线性不透明度，整个可见范围作为表面渲染。
// 非 CT 数据默认走这个，就不会一上来套 CT-AAA2/MR-T2 这些按 HU/T2 标定的预设。
VOLUME_RENDERING_PRESETS[AUTO_VOLUME_PRESET] = {
  label: AUTO_VOLUME_PRESET_LABEL,
  defaultOpacityShift: 0,
};

// ============================================================
// 状态
// ============================================================
let renderingEngine = null;
let activePreset = 'soft';
let activeBlendMode = 'composite';
let activeVolumeRenderingPreset = DEFAULT_VOLUME_PRESET;
let activeVolumeOpacityShift = 0;
// 3D 质量状态：交互中用 volume3DInteractiveQuality（挂载时实际成功的那档），
// 停下来 180ms 后按 still 档再渲染一帧（Slicer 的 interactive/still 质量）。
let volume3DInteractiveQuality = null;
let volume3DQualityState = { still: false };
let volume3DStillTimer = 0;
let volumePresetPanelOpen = false;
// 用户手动选过 3D 外观后，换层不再自动改；换新的体数据时重置
let volumePresetUserChosen = false;
let volumePresetDefaultForVolumeId = '';
let autoVolumeTfTimer = 0;
let hasData = false;
let currentVolume = null;
let currentVolumeId = null;
let compareEntries = [];
let displayLayers, referenceTransform;
let toolsRegistered = false;
let currentNiftiObjectUrl = null;
let currentNiftiScaling = { slope: 1, intercept: 0, corrected: false };
/** 3D 体渲染是否可用；核显/显存不足时会自动降级关闭，避免拖垮 MPR。 */
let volume3DEnabled = true;
/** 是否走 GPU（false 时 MPR 用 CPU，3D 关闭） */
let useGpuRendering = true;
/** 当前设备的渲染档位：high | medium | low */
let gpuProfile = { tier: 'high', quality: 2, sampleDistanceMultiplier: 1, reasons: [] };
/** 每次导入递增；用于作废上一次异步 3D 挂载 / 进度监听 */
let dataLoadToken = 0;
/** 取消当前 volume 进度监听 */
let stopVolumeWatch = null;
/** SDK 是否已 mount（当前仅支持单实例） */
let isMounted = false;
let isDestroyed = false;
let cornerstoneInitialized = false;
let rootEl = null;
let mountOptions = {};
let injectedShell = false;
const hostListeners = new Map();
const domCleanups = [];

// 集成显卡 / 软件光栅 / 移动端常见关键字。独显机型不会命中，保持高质量。
const LOW_END_GPU_PATTERN =
  /intel|uhd|iris|hd graphics|adreno|mali|apple m[1-3]|radeon graphics(?!\s+(rx|pro|vega\s*[5-9]|xt))|swiftshader|llvmpipe|softpipe|microsoft basic render|virtualbox|vmware|llvmpipe/i;

// ============================================================
// DOM 引用（mount 时绑定到容器内）
// ============================================================
let fileInput = null;
let fileInfo = null;
let statusLeft = null;
let diagnosticPanel = null;
let diagnosticMessage = null;
let volumeShiftInput = null;
let volumeShiftValue = null;
let volumePresetSelect = null;
let volumeBlendModeSelect = null;
let volumePresetGridButton = null;
let volumePresetPanel = null;
let btnReset = null;
let btnCrosshairs = null;
let btnFullscreen = null;
let currentSliceInfos = [];
let currentStudyMeta = {};
let currentDicomTags = [];
let activeMouseTool = 'wwwc';
let mprVolumesReady = false;
let volume3dReady = false;
let pendingStackImageIds = [];
let currentViewerLayout = 'single';
let layoutSwitchToken = 0;
let cinePlaying = false;
let cineLoop = true;
let cineTimer = null;
let cineFps = 10;
let lastVoiRange = null;
let hudRaf = 0;
const hudBoundElements = new WeakSet();
const MASK_PALETTE = [
  [176, 108, 108],
  [88, 140, 164],
  [92, 148, 124],
  [176, 148, 88],
  [132, 116, 164],
  [176, 128, 96],
  [96, 144, 152],
  [148, 112, 120],
];

// RADAR 器官分割标签（label id -> 中文名）。0 为背景，不进列表。
const RADAR_ORGAN_NAMES = {
  1: '肾上腺',
  2: '主动脉',
  3: '竖脊肌',
  4: '脑',
  5: '锁骨',
  6: '大肠',
  7: '十二指肠',
  8: '食管',
  9: '面部',
  10: '股骨',
  11: '胆囊',
  12: '臀肌',
  13: '心脏',
  14: '髋关节',
  15: '肱骨',
  16: '髂动脉',
  17: '髂静脉',
  18: '髂腰肌',
  19: '下腔静脉',
  20: '肾',
  21: '肝',
  22: '肺',
  23: '胰腺',
  24: '门静脉',
  25: '肺动脉',
  26: '肋骨',
  27: '骶骨',
  28: '肩胛骨',
  29: '小肠',
  30: '脾',
  31: '胃',
  32: '气管',
  33: '膀胱',
  34: '颈椎',
  35: '腰椎',
  36: '胸椎',
};

function hslToRgb(h, s, l) {
  const a = s * Math.min(l, 1 - l);
  const f = (n) => {
    const k = (n + h / 30) % 12;
    return Math.round(255 * (l - a * Math.max(Math.min(k - 3, 9 - k, 1), -1)));
  };
  return [f(0), f(8), f(4)];
}

function paletteColor(index) {
  if (index < MASK_PALETTE.length) return MASK_PALETTE[index].slice();
  return hslToRgb((index * 43) % 360, 0.34, 0.50);
}

const MASK_SWATCH_COLORS = [
  '#b06c6c', '#588ca4', '#5c947c', '#b09458',
  '#8474a4', '#b08060', '#609098', '#947078',
  '#6a8a9a', '#9a7a62', '#6e8e72', '#8a6e86',
  '#c4a070', '#5a7a88', '#7a6a5a', '#d7dde3',
];
let maskColorPopover = null;
let maskColorTargetId = null;
let currentMasks = [];
let selectedMaskId = null;
let maskOverlayRaf = 0;
let currentLabelmap = null;
let labelmapScratch = null;
let maskSurfaceLayer = null;

function emit(eventName, payload) {
  const optionHandler = mountOptions?.on?.[eventName];
  if (typeof optionHandler === 'function') {
    try {
      optionHandler(payload);
    } catch (error) {
      console.warn(`[CornerstoneViewer] on.${eventName} 回调异常:`, error);
    }
  }

  const set = hostListeners.get(eventName);
  if (!set) return;
  for (const handler of set) {
    try {
      handler(payload);
    } catch (error) {
      console.warn(`[CornerstoneViewer] listener(${eventName}) 异常:`, error);
    }
  }
}

function on(eventName, handler) {
  if (typeof handler !== 'function') return () => {};
  if (!hostListeners.has(eventName)) hostListeners.set(eventName, new Set());
  hostListeners.get(eventName).add(handler);
  return () => off(eventName, handler);
}

function off(eventName, handler) {
  hostListeners.get(eventName)?.delete(handler);
}

function bindDom(root) {
  const q = (sel) => root.querySelector(sel);
  fileInput = q('#fileInput');
  fileInfo = q('#fileInfo');
  statusLeft = q('#statusLeft');
  diagnosticPanel = q('#diagnosticPanel');
  diagnosticMessage = q('#diagnosticMessage');
  volumeShiftInput = q('#volumeShift');
  volumeShiftValue = q('#volumeShiftValue');
  volumePresetSelect = q('#volumePreset');
  volumeBlendModeSelect = q('#volumeBlendMode');
  volumePresetGridButton = q('#volumePresetGridBtn');
  btnReset = q('#btnReset');
  btnCrosshairs = q('#btnCrosshairs');
  btnFullscreen = q('#btnFullscreen');
}

function formatDicomName(value) {
  return String(value || '')
    .replace(/\^+/g, ' ')
    .replace(/\s+/g, ' ')
    .trim();
}

function formatDicomDate(value) {
  const raw = String(value || '').replace(/-/g, '');
  if (raw.length >= 8) {
    return `${raw.slice(0, 4)}-${raw.slice(4, 6)}-${raw.slice(6, 8)}`;
  }
  return value || '';
}

function formatPatientSex(value) {
  const sex = String(value || '').toUpperCase();
  if (sex === 'M') return '男';
  if (sex === 'F') return '女';
  if (sex === 'O') return '其他';
  return value || '';
}

function formatMetaValue(value) {
  if (value == null || value === '') return '';
  if (typeof value === 'number' && Number.isFinite(value)) return String(value);
  if (ArrayBuffer.isView(value)) return Array.from(value).slice(0, 12).join(', ');
  if (Array.isArray(value)) return value.map((item) => formatMetaValue(item)).filter(Boolean).join(' \\ ');
  return String(value);
}

function collectNiftiTags(file, imageIds, volume) {
  const imageId = imageIds?.[0];
  const niftiMetadata = imageId ? metaData.get('niftiHeader', imageId) : null;
  const header = niftiMetadata?.header || niftiMetadata || {};
  const dims = volume?.dimensions || header.dims || header.dim || [];
  const spacing = volume?.spacing || header.pixDims || header.pixdim || [];
  const origin = volume?.origin || [];
  const range = volume?.voxelManager?.getRange?.() || [];
  const rows = [
    ['filename', file?.name || '', 'LO'],
    ['format', 'NIfTI-1', 'CS'],
    ['dimensions', Array.isArray(dims) ? dims.slice(0, 4).join(' × ') : String(dims || ''), 'US'],
    ['spacing', Array.isArray(spacing) ? spacing.slice(0, 3).map((n) => Number(n).toFixed(3)).join(' \\ ') : '', 'DS'],
    ['origin', Array.isArray(origin) ? origin.map((n) => Number(n).toFixed(3)).join(' \\ ') : '', 'DS'],
    ['datatype', header.datatypeCode ?? header.datatype ?? '', 'US'],
    ['scl_slope', header.scl_slope ?? currentNiftiScaling.slope ?? '', 'DS'],
    ['scl_inter', header.scl_inter ?? currentNiftiScaling.intercept ?? '', 'DS'],
    ['descrip', header.description || header.descrip || '', 'LO'],
    ['magic', header.magic || '', 'CS'],
    ['vox_offset', header.vox_offset ?? '', 'DS'],
    ['qform_code', header.qform_code ?? '', 'US'],
    ['sform_code', header.sform_code ?? '', 'US'],
    ['scalarRange', range.length ? `${range[0]} \\ ${range[1]}` : '', 'DS'],
    ['numSlices', String(imageIds?.length || ''), 'IS'],
  ];
  return rows
    .map(([keyword, value, vr]) => [keyword, formatMetaValue(value), vr])
    .filter(([, value]) => value !== '')
    .map(([keyword, value, vr]) => ({
      id: 'hdr',
      keyword,
      vr,
      value,
    }));
}

function collectDicomTags(dataset) {
  const tags = [];
  if (!dataset?.elements) {
    Object.keys(DICOM_TAG_LABELS).forEach((key) => {
      const [keyword, vr] = DICOM_TAG_LABELS[key];
      const value = getTagValue(dataset, key, '');
      if (value === undefined || value === null || value === '') return;
      tags.push({
        id: `(${key.slice(1, 5)},${key.slice(5, 9)})`.toUpperCase(),
        keyword,
        vr,
        value: String(value),
      });
    });
    return tags;
  }
  Object.keys(dataset.elements)
    .filter((key) => /^x[0-9a-f]{8}$/i.test(key) && key.toLowerCase() !== 'x7fe00010')
    .sort()
    .forEach((key) => {
      const el = dataset.elements[key];
      const known = DICOM_TAG_LABELS[key.toLowerCase()];
      const vr = el?.vr || known?.[1] || '';
      let value = '';
      try {
        if (vr === 'SQ') {
          value = `[Sequence] ${el.items?.length || 0} items`;
        } else if (vr === 'OB' || vr === 'OW' || vr === 'OF' || vr === 'UN') {
          value = `<binary ${el.length || 0} bytes>`;
        } else {
          value = getTagValue(dataset, key, '');
          if ((value === '' || value == null) && /^(US|SS|UL|SL|UV|SV)$/.test(vr)) {
            try { value = dataset.uint16(key); } catch {
              try { value = dataset.uint32(key); } catch { value = ''; }
            }
          }
        }
      } catch {
        value = '';
      }
      if (value === undefined || value === null || value === '') return;
      tags.push({
        id: `(${key.slice(1, 5)},${key.slice(5, 9)})`.toUpperCase(),
        keyword: known ? known[0] : '',
        vr,
        value: String(value),
      });
    });
  return tags;
}

function renderTagList(filterText = '') {
  const list = document.getElementById('tagList');
  if (!list) return;
  const title = document.getElementById('tagPanelTitle') || document.querySelector('.right .panel-title');
  if (title) {
    title.textContent = currentStudyMeta.modality === 'NIfTI' ? 'NIfTI 元数据' : 'DICOM Tags';
  }
  const kw = String(filterText || '').trim().toLowerCase();
  const rows = currentDicomTags.filter((tag) => {
    if (!kw) return true;
    return `${tag.id} ${tag.keyword} ${tag.value}`.toLowerCase().includes(kw);
  });
  list.innerHTML = rows.map((tag, index) => (
    `<div class="tagrow" data-tag-index="${index}" title="双击查看详情: ${escapeAttr(tag.value)}">` +
    `<span class="tagid">${tag.id}</span>` +
    `<span class="tagkw">${tag.keyword || '—'}</span>` +
    `<span class="tagval">${escapeAttr(tag.value)}</span>` +
    `<span class="tagvr">${tag.vr || ''}</span>` +
    `</div>`
  )).join('') || '<div class="tagrow"><span class="tagkw">暂无标签</span></div>';
}

function ensureTagDetailPopup() {
  let popup = document.getElementById('tagDetailPopup');
  if (popup) return popup;
  popup = document.createElement('div');
  popup.id = 'tagDetailPopup';
  popup.className = 'tag-detail-overlay';
  popup.hidden = true;
  popup.innerHTML =
    '<div class="tag-detail-dialog">' +
      '<div class="tag-detail-head"><span>DICOM Tag 详情</span>' +
      '<button type="button" class="tag-detail-close" aria-label="关闭">×</button></div>' +
      '<pre class="tag-detail-body"></pre>' +
    '</div>';
  document.body.appendChild(popup);
  popup.addEventListener('click', (event) => {
    if (event.target === popup || event.target.classList.contains('tag-detail-close')) {
      popup.hidden = true;
    }
  });
  return popup;
}

function openTagDetail(tag) {
  if (!tag) return;
  const popup = ensureTagDetailPopup();
  const body = popup.querySelector('.tag-detail-body');
  if (body) {
    body.textContent =
      `Tag      ${tag.id}\n` +
      `Keyword  ${tag.keyword || '—'}\n` +
      `VR       ${tag.vr || '—'}\n\n` +
      `Value\n${tag.value || ''}`;
  }
  popup.hidden = false;
}

function escapeAttr(value) {
  return String(value || '')
    .replace(/&/g, '&amp;')
    .replace(/"/g, '&quot;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;');
}

function renderSliceList(activeIndex = 0) {
  const countEl = document.getElementById('sliceCount');
  if (countEl) countEl.textContent = String(currentSliceInfos.length);
  scheduleSourcePreview();
  scheduleMaskOverlay();
  void activeIndex;
}

function rgbCss(rgb, alpha = 1) {
  const [r, g, b] = rgb || MASK_PALETTE[0];
  return `rgba(${r}, ${g}, ${b}, ${alpha})`;
}

function formatMm(value, digits = 1) {
  const n = Number(value);
  if (!Number.isFinite(n)) return '—';
  return `${n.toFixed(digits)} mm`;
}

function formatIjk(value) {
  if (!Array.isArray(value) || value.length < 3) return '—';
  return value.slice(0, 3).map((n) => Math.round(Number(n) || 0)).join(', ');
}

function maskDiameter(mask) {
  const size = mask?.size_mm || {};
  const candidates = [size.long_axis, size.dx, size.dy, size.dz]
    .map(Number)
    .filter((n) => Number.isFinite(n) && n > 0);
  if (candidates.length) return Math.max(...candidates);
  const bbox = mask?.bbox_mm;
  if (bbox?.min && bbox?.max) {
    return Math.max(
      Math.abs(bbox.max[0] - bbox.min[0]),
      Math.abs(bbox.max[1] - bbox.min[1]),
      Math.abs(bbox.max[2] - bbox.min[2])
    );
  }
  return NaN;
}

function normalizeMask(raw, index) {
  const src = raw && typeof raw === 'object' ? raw : {};
  const lut = src.lut && typeof src.lut === 'object' ? src.lut : {};
  const lutFirst = Object.values(lut)[0] || {};
  const color = Array.isArray(src.color) && src.color.length >= 3
    ? src.color.map(Number).slice(0, 3)
    : Array.isArray(lutFirst.color) && lutFirst.color.length >= 3
      ? lutFirst.color.map(Number).slice(0, 3)
      : paletteColor(index);
  const centroid = src.centroid_ijk || src.centroid || [];
  let sliceIndex = Number.isFinite(Number(src.slice_index))
    ? Number(src.slice_index)
    : Number.isFinite(Number(centroid[2]))
      ? Math.round(Number(centroid[2]))
      : NaN;
  const isLabelmap = src.type === 'labelmap' || src.label != null;
  const opacity = Number.isFinite(Number(src.opacity))
    ? Math.max(0, Math.min(1, Number(src.opacity)))
    : 0.5;
  return {
    id: src.id != null ? String(src.id) : String(index + 1),
    // 条目自己带的名字优先；内置 RADAR 表只在来源确实像 RADAR 时才用
    name: src.name
      || lutFirst.label
      || radarOrganNameForFile({ name: `${src.source || ''} ${src.id || ''}` }, src.label || src.id)
      || `标签 ${src.label || src.id || index + 1}`,
    type: src.type || 'box',
    visible: isLabelmap ? src.visible === true : src.visible !== false,
    opacity,
    color,
    centroid_ijk: Array.isArray(centroid) ? centroid.map(Number) : [],
    centroid_mm: Array.isArray(src.centroid_mm) ? src.centroid_mm.map(Number) : [],
    bbox_ijk: src.bbox_ijk || null,
    bbox_mm: src.bbox_mm || null,
    size_mm: src.size_mm || {},
    slice_index: Number.isFinite(sliceIndex) ? sliceIndex : null,
    label: Number(src.label || src.id || index + 1),
    voxel_count: Number(src.voxel_count || src.count || 0) || null,
  };
}

function collectMaskItems(spec) {
  if (!spec) return [];
  if (Array.isArray(spec)) return spec;
  const fromAnnot = Array.isArray(spec.annotations) ? spec.annotations : [];
  const fromObjects = Array.isArray(spec.objects) ? spec.objects : [];
  const fromOverlays = Array.isArray(spec.overlays) ? spec.overlays : [];
  const overlayAnnots = fromOverlays.flatMap((item) => {
    if (!item) return [];
    if (Array.isArray(item.annotations)) return item.annotations;
    if (item.type === 'labelmap' && !item.centroid_ijk && !item.bbox_ijk && !item.slice_index) {
      const lut = item.lut && typeof item.lut === 'object' ? item.lut : {};
      const keys = Object.keys(lut);
      if (!keys.length) {
        return [{
          id: item.name || 'seg',
          name: item.name || '分割',
          color: item.color,
          type: 'labelmap',
        }];
      }
      return keys.map((key) => ({
        id: key,
        name: lut[key]?.label || item.name || `标签 ${key}`,
        color: lut[key]?.color,
        label: Number(key),
        type: 'labelmap',
      }));
    }
    return [item];
  });
  return [...fromAnnot, ...fromObjects, ...overlayAnnots];
}

function setMaskItems(spec) {
  const items = collectMaskItems(spec);
  if (!items.length) {
    currentLabelmap = null;
    invalidateMaskSurfaces();
  }
  currentMasks = items.map((item, index) => normalizeMask(item, index));
  if (!currentMasks.some((mask) => mask.id === selectedMaskId)) {
    selectedMaskId = null;
  }
  const showAll = document.getElementById('maskShowAll');
  if (showAll) showAll.checked = currentMasks.length > 0 && currentMasks.every((mask) => mask.visible);
  renderMaskList();
  scheduleMaskOverlay();
  syncMaskSurfaces();
}

function renderMaskList() {
  const list = document.getElementById('maskList');
  const countEl = document.getElementById('maskCount');
  if (countEl) countEl.textContent = String(currentMasks.length);
  if (!list) return;
  if (!currentMasks.length) {
    list.innerHTML = '<div class="mask-empty">暂无 Mask。打开分割后将按器官列出中文名称。</div>';
    return;
  }
  list.innerHTML = currentMasks.map((mask) => {
    const diameter = formatMm(maskDiameter(mask));
    const coord = mask.centroid_mm.length >= 3
      ? mask.centroid_mm.map((n) => Number(n).toFixed(1)).join(', ') + ' mm'
      : formatIjk(mask.centroid_ijk);
    const slice = mask.slice_index == null ? '—' : mask.slice_index + 1;
    const checked = mask.visible ? 'checked' : '';
    const on = mask.id === selectedMaskId ? 'on' : '';
    const hidden = mask.visible ? '' : 'hidden-mask';
    const opacityPct = Math.round((Number(mask.opacity) || 0) * 100);
    return `<div class="mask-card ${on} ${hidden}" data-mask-id="${escapeAttr(mask.id)}">
      <div class="mask-card-head">
        <button type="button" class="mask-swatch" data-mask-action="pick-color" style="background:${escapeAttr(rgbCss(mask.color, 1))}" title="设置颜色"></button>
        <div class="mask-name" title="${escapeAttr(mask.name)}">${escapeAttr(mask.name)}</div>
        <label class="mask-vis" data-mask-action="noop">
          <input type="checkbox" data-mask-action="visible" ${checked} />
          <span>显示</span>
        </label>
      </div>
      <div class="mask-opacity" data-mask-action="noop">
        <span>不透明</span>
        <input type="range" min="0" max="100" step="1" value="${opacityPct}" data-mask-action="opacity" />
        <b data-opacity-value>${opacityPct}%</b>
      </div>
      <div class="mask-metrics">
        <div>器官 <b>${escapeAttr(mask.name)}</b></div>
        <div>体素 <b>${mask.voxel_count == null ? '—' : String(mask.voxel_count)}</b></div>
        <div>直径 <b>${diameter}</b></div>
        <div>坐标 <b>${escapeAttr(coord)}</b></div>
        <div>中心层 <b>${slice}</b></div>
      </div>
    </div>`;
  }).join('');
}

function rgbToHex(rgb) {
  const [r, g, b] = (rgb || []).map((n) => Math.max(0, Math.min(255, Math.round(Number(n) || 0))));
  return `#${[r, g, b].map((n) => n.toString(16).padStart(2, '0')).join('')}`;
}

function hexToRgb(hex) {
  let raw = String(hex || '').trim();
  if (/^rgb\(/i.test(raw)) {
    const parts = raw.replace(/[^\d,]/g, '').split(',').map(Number);
    if (parts.length >= 3) {
      return parts.slice(0, 3).map((n) => Math.max(0, Math.min(255, Math.round(n))));
    }
  }
  raw = raw.replace('#', '');
  if (raw.length === 3) {
    raw = raw.split('').map((ch) => ch + ch).join('');
  }
  if (raw.length !== 6 || /[^0-9a-f]/i.test(raw)) return MASK_PALETTE[0];
  return [
    parseInt(raw.slice(0, 2), 16),
    parseInt(raw.slice(2, 4), 16),
    parseInt(raw.slice(4, 6), 16),
  ];
}

function ijkToWorld(ijk) {
  if (!Array.isArray(ijk) || ijk.length < 3) return null;
  const i = Number(ijk[0]);
  const j = Number(ijk[1]);
  const k = Number(ijk[2]);
  if (![i, j, k].every(Number.isFinite)) return null;
  const origin = currentVolume?.origin;
  const direction = currentVolume?.direction;
  const spacing = currentVolume?.spacing || currentLabelmap?.pix || [1, 1, 1];
  const sx = Number(spacing[0]) || 1;
  const sy = Number(spacing[1]) || 1;
  const sz = Number(spacing[2]) || 1;
  if (origin && direction && origin.length >= 3 && direction.length >= 9) {
    return [
      origin[0] + i * sx * direction[0] + j * sy * direction[3] + k * sz * direction[6],
      origin[1] + i * sx * direction[1] + j * sy * direction[4] + k * sz * direction[7],
      origin[2] + i * sx * direction[2] + j * sy * direction[5] + k * sz * direction[8],
    ];
  }
  return [i * sx, j * sy, k * sz];
}

function maskWorldCenter(mask) {
  if (Array.isArray(mask?.centroid_world) && mask.centroid_world.length >= 3) {
    return mask.centroid_world.map(Number);
  }
  const fromVolume = ijkToWorld(mask?.centroid_ijk);
  if (fromVolume) return fromVolume;
  if (Array.isArray(mask?.centroid_mm) && mask.centroid_mm.length >= 3) {
    return mask.centroid_mm.map(Number);
  }
  return null;
}

function maskCardEl(id) {
  const list = document.getElementById('maskList');
  if (!list) return null;
  return list.querySelector(`.mask-card[data-mask-id="${String(id).replace(/"/g, '')}"]`);
}

function paintMaskSwatch(id, rgb) {
  const card = maskCardEl(id);
  const swatch = card?.querySelector?.('.mask-swatch');
  if (swatch) swatch.style.setProperty('background', rgbCss(rgb, 1));
}

function ensureMaskColorPopover() {
  if (maskColorPopover) return maskColorPopover;
  const pop = document.createElement('div');
  pop.className = 'mask-color-popover';
  pop.innerHTML = MASK_SWATCH_COLORS.map((hex) => (
    `<button type="button" class="mask-color-chip" data-mask-action="apply-color" data-color="${hex}" style="background:${hex}" title="${hex}"></button>`
  )).join('');
  document.body.appendChild(pop);
  trackListener(pop, 'click', (event) => {
    event.preventDefault();
    event.stopPropagation();
    const chip = event.target?.closest?.('[data-mask-action="apply-color"]');
    if (!chip || maskColorTargetId == null) return;
    setMaskColor(maskColorTargetId, chip.getAttribute('data-color'));
    hideMaskColorPopover();
  });
  maskColorPopover = pop;
  return pop;
}

function hideMaskColorPopover() {
  maskColorPopover?.classList.remove('open');
  maskColorTargetId = null;
}

function showMaskColorPopover(anchor, id) {
  const pop = ensureMaskColorPopover();
  maskColorTargetId = id;
  const rect = anchor.getBoundingClientRect();
  const left = Math.max(8, Math.min(window.innerWidth - 176, rect.left));
  const top = Math.min(window.innerHeight - 120, rect.bottom + 6);
  pop.style.left = `${left}px`;
  pop.style.top = `${top}px`;
  pop.classList.add('open');
}

function findMask(id) {
  return currentMasks.find((mask) => mask.id === String(id));
}

function setMaskVisible(id, visible) {
  const mask = findMask(id);
  if (!mask) return;
  mask.visible = !!visible;
  const showAll = document.getElementById('maskShowAll');
  if (showAll) showAll.checked = currentMasks.every((item) => item.visible);
  renderMaskList();
  scheduleMaskOverlay();
  syncMaskSurfaces();
}

function setAllMasksVisible(visible) {
  currentMasks.forEach((mask) => { mask.visible = !!visible; });
  renderMaskList();
  scheduleMaskOverlay();
  syncMaskSurfaces();
}

function setMaskColor(id, hex) {
  const mask = findMask(id);
  if (!mask) return;
  const next = hexToRgb(hex);
  mask.color = next;
  paintMaskSwatch(id, next);
  scheduleMaskOverlay();
  syncMaskSurfaces();
}

function setMaskOpacity(id, value, refreshList = false) {
  const mask = findMask(id);
  if (!mask) return;
  const n = Number(value);
  mask.opacity = Number.isFinite(n)
    ? Math.max(0, Math.min(1, n > 1 ? n / 100 : n))
    : 0.5;
  if (refreshList) {
    renderMaskList();
  } else {
    const card = maskCardEl(id);
    const label = card?.querySelector?.('[data-opacity-value]');
    if (label) label.textContent = `${Math.round(mask.opacity * 100)}%`;
  }
  scheduleMaskOverlay();
  syncMaskSurfaces();
}

function jumpToMask(id) {
  const mask = findMask(id);
  if (!mask) return;
  selectedMaskId = mask.id;
  currentMasks.forEach((item) => {
    if (item.type !== 'labelmap' && item.label == null) return;
    item.visible = item.id === mask.id;
    if (item.visible) item.opacity = 1;
  });
  const showAll = document.getElementById('maskShowAll');
  if (showAll) showAll.checked = false;
  renderMaskList();
  focusOnMask(mask);
  scheduleMaskOverlay();
  syncMaskSurfaces();
}

function focusOnMask(mask) {
  const world = maskWorldCenter(mask);
  if (world) {
    focusViewportsOnWorld(world);
    return;
  }
  if (mask.slice_index != null) jumpToSlice(mask.slice_index);
}

function focusViewportsOnWorld(world) {
  if (!world || world.length < 3 || !renderingEngine) return;
  const axial = getAxialViewport();
  if (isStackViewport(axial) && currentLabelmap) {
    const ijk = worldToLabelIjk(world, true);
    if (ijk) jumpToSlice(ijk[2]);
  }
  if (currentViewerLayout === 'single' && !mprVolumesReady) {
    applyViewerLayout('mpr').then(() => focusViewportsOnWorld(world)).catch(() => {});
    return;
  }
  const toolGroup2D = ToolGroupManager.getToolGroup(TOOL_GROUP_2D);
  const crosshairs = toolGroup2D?.getToolInstance?.(CrosshairsTool.toolName);
  if (crosshairs && typeof crosshairs.setToolCenter === 'function') {
    if (!crosshairsEnabled) setActiveMouseTool('cross');
    try {
      crosshairs.setToolCenter(world);
    } catch (error) {
      console.warn('十字线对焦失败:', error);
      panVolumeCamerasToWorld(world);
    }
  } else {
    panVolumeCamerasToWorld(world);
  }
  focusVolume3DOnWorld(world);
  scheduleMaskOverlay();
}

function panVolumeCamerasToWorld(world) {
  [VIEWPORT_IDS.AXIAL, VIEWPORT_IDS.SAGITTAL, VIEWPORT_IDS.CORONAL].forEach((viewportId) => {
    const viewport = renderingEngine?.getViewport?.(viewportId);
    if (!viewport || isStackViewport(viewport)) return;
    try {
      const camera = viewport.getCamera?.();
      if (!camera?.focalPoint || !camera?.position || !camera?.viewPlaneNormal) {
        viewport.setCamera?.({ focalPoint: world });
        viewport.render?.();
        return;
      }
      const n = camera.viewPlaneNormal;
      const scroll =
        (world[0] - camera.focalPoint[0]) * n[0] +
        (world[1] - camera.focalPoint[1]) * n[1] +
        (world[2] - camera.focalPoint[2]) * n[2];
      viewport.setCamera({
        focalPoint: [
          camera.focalPoint[0] + scroll * n[0],
          camera.focalPoint[1] + scroll * n[1],
          camera.focalPoint[2] + scroll * n[2],
        ],
        position: [
          camera.position[0] + scroll * n[0],
          camera.position[1] + scroll * n[1],
          camera.position[2] + scroll * n[2],
        ],
      });
      viewport.render?.();
    } catch (error) {
      console.warn('MPR 对焦失败:', viewportId, error);
    }
  });
}

function focusVolume3DOnWorld(world) {
  const viewport3D = renderingEngine?.getViewport?.(VIEWPORT_IDS.D3);
  if (!viewport3D) return;
  try {
    const camera = viewport3D.getCamera?.();
    if (camera?.position && camera?.focalPoint) {
      const offset = [
        camera.position[0] - camera.focalPoint[0],
        camera.position[1] - camera.focalPoint[1],
        camera.position[2] - camera.focalPoint[2],
      ];
      viewport3D.setCamera({
        focalPoint: world,
        position: [world[0] + offset[0], world[1] + offset[1], world[2] + offset[2]],
      });
    } else {
      viewport3D.setCamera?.({ focalPoint: world });
    }
    viewport3D.render?.();
  } catch (error) {
    console.warn('3D 对焦失败:', error);
  }
}

let sourcePreviewLastAt = 0;
let sourcePreviewTimer = 0;

function scheduleSourcePreview() {
  if (maskOverlayRaf) return;
  maskOverlayRaf = requestAnimationFrame(() => {
    maskOverlayRaf = 0;
    drawMaskOverlay();
    // 原图预览是从 WebGL canvas 整块拷到 2D canvas（会强制 GPU 同步），
    // 窗宽窗位 / 缩放拖动时每帧都拷会把阅片台拖慢。这里限制到 ~7fps，
    // 并用一个尾部定时器保证最后一次拖动结束后预览不会停在旧画面。
    const now = performance.now();
    const wait = 140 - (now - sourcePreviewLastAt);
    if (wait <= 0) {
      sourcePreviewLastAt = now;
      updateSourcePreview();
      return;
    }
    if (!sourcePreviewTimer) {
      sourcePreviewTimer = setTimeout(() => {
        sourcePreviewTimer = 0;
        sourcePreviewLastAt = performance.now();
        updateSourcePreview();
      }, wait);
    }
  });
}

function scheduleMaskOverlay() {
  scheduleSourcePreview();
}

function updateSourcePreview() {
  const canvas = document.getElementById('sourcePreview');
  const wrap = document.querySelector('.source-preview-wrap');
  // 左栏隐藏（全屏显示 / 窄窗口）时整块预览没人看，别再做 WebGL → 2D 拷贝
  if (!canvas || !wrap || wrap.offsetParent === null) return;
  const canvases = Array.from(document.querySelectorAll('#viewport-axial canvas.cornerstone-canvas'));
  const axial = canvases.find((el) => el.clientWidth && el.width > 1 && el.height > 1);
  if (!axial || axial.width < 2 || axial.height < 2) {
    wrap.classList.remove('has-image');
    return;
  }
  wrap.classList.add('has-image');
  const ctx = canvas.getContext('2d');
  if (!ctx) return;
  const dpr = window.devicePixelRatio || 1;
  const cssW = Math.round(canvas.clientWidth * dpr);
  const cssH = Math.round(canvas.clientHeight * dpr);
  if (cssW < 8 || cssH < 8) return;
  if (canvas.width !== cssW) canvas.width = cssW;
  if (canvas.height !== cssH) canvas.height = cssH;
  ctx.fillStyle = '#000';
  ctx.fillRect(0, 0, cssW, cssH);
  const scale = Math.min(cssW / axial.width, cssH / axial.height);
  const dw = axial.width * scale;
  const dh = axial.height * scale;
  ctx.imageSmoothingEnabled = true;
  ctx.drawImage(axial, (cssW - dw) / 2, (cssH - dh) / 2, dw, dh);
}

function ijkToOverlay(mask, canvas) {
  const axial = getAxialViewport();
  const ijk = mask.centroid_ijk;
  if (!canvas || !axial || !Array.isArray(ijk) || ijk.length < 2) return null;
  try {
    if (typeof axial.worldToCanvas === 'function' && Array.isArray(mask.centroid_mm) && mask.centroid_mm.length >= 3) {
      const canvasPt = axial.worldToCanvas(mask.centroid_mm);
      if (canvasPt && Number.isFinite(canvasPt[0])) {
        return { x: canvasPt[0], y: canvasPt[1] };
      }
    }
  } catch {
    /* fall through */
  }
  const cols = Number(currentStudyMeta.columns) || 0;
  const rows = Number(currentStudyMeta.rows) || 0;
  if (cols > 1 && rows > 1) {
    return {
      x: (Number(ijk[0]) / (cols - 1)) * canvas.clientWidth,
      y: (Number(ijk[1]) / (rows - 1)) * canvas.clientHeight,
    };
  }
  return { x: canvas.clientWidth / 2, y: canvas.clientHeight / 2 };
}

function maskOnCurrentSlice(mask, sliceIndex) {
  if (!mask.visible) return false;
  if (mask.slice_index != null && Math.abs(mask.slice_index - sliceIndex) <= 2) return true;
  const bbox = mask.bbox_ijk;
  const z = Number(bbox?.min?.[2]);
  const z2 = Number(bbox?.max?.[2]);
  if (Number.isFinite(z) && Number.isFinite(z2)) {
    const lo = Math.min(z, z2);
    const hi = Math.max(z, z2);
    return sliceIndex >= lo - 0.5 && sliceIndex <= hi + 0.5;
  }
  return Number.isFinite(mask.slice_index);
}

function organColorMap(options = {}) {
  const includeHidden = options.includeHidden === true;
  const colors = new Map();
  currentMasks.forEach((mask) => {
    if (!includeHidden && !mask.visible) return;
    const id = Number(mask.label);
    if (!Number.isFinite(id) || id === 0) return;
    const selected = mask.id === selectedMaskId;
    const opacity = Number.isFinite(Number(mask.opacity))
      ? Number(mask.opacity)
      : (selected ? 1 : 0.5);
    colors.set(id, {
      rgb: mask.color || MASK_PALETTE[0],
      selected,
      opacity: Math.max(0, Math.min(1, opacity)),
    });
  });
  return colors;
}

function overlayCanvases() {
  return [
    { plane: 'axial', canvas: document.getElementById('maskOverlay'), host: document.getElementById('container-axial'), viewportId: VIEWPORT_IDS.AXIAL },
    { plane: 'coronal', canvas: document.getElementById('maskOverlayCoronal'), host: document.getElementById('container-coronal'), viewportId: VIEWPORT_IDS.CORONAL },
    { plane: 'sagittal', canvas: document.getElementById('maskOverlaySagittal'), host: document.getElementById('container-sagittal'), viewportId: VIEWPORT_IDS.SAGITTAL },
  ];
}

function clampIndex(value, maxExclusive) {
  if (!Number.isFinite(value) || maxExclusive <= 1) return 0;
  return Math.max(0, Math.min(maxExclusive - 1, Math.round(value)));
}

function worldToLabelIjk(world, clamp = true) {
  if (!world || world.length < 3 || !currentLabelmap) return null;
  const { nx, ny, nz, pix, origin: labelOrigin, direction: labelDirection, spacing: labelSpacing } = currentLabelmap;
  const origin = labelOrigin || currentVolume?.origin || [0, 0, 0];
  const direction = labelDirection || currentVolume?.direction || [1, 0, 0, 0, 1, 0, 0, 0, 1];
  const spacing = labelSpacing || currentVolume?.spacing || pix || [1, 1, 1];
  const [i, j, k] = worldToIjk(world, origin, direction, spacing, false);
  if (!clamp) return [i, j, k];
  const ii = Math.round(i);
  const jj = Math.round(j);
  const kk = Math.round(k);
  if (ii < 0 || jj < 0 || kk < 0 || ii >= nx || jj >= ny || kk >= nz) return null;
  return [ii, jj, kk];
}

function planeSliceIjk(viewport, plane) {
  const { nx, ny, nz } = currentLabelmap || {};
  const fallback = currentSliceIndex(viewport);
  try {
    const camera = viewport?.getCamera?.();
    const focal = camera?.focalPoint;
    const ijk = worldToLabelIjk(focal);
    if (ijk) {
      if (plane === 'axial') return ijk[2];
      if (plane === 'coronal') return ijk[1];
      if (plane === 'sagittal') return ijk[0];
    }
  } catch {
    /* fall through */
  }
  if (plane === 'axial') return clampIndex(fallback, nz);
  if (plane === 'coronal') return clampIndex(fallback, ny);
  return clampIndex(fallback, nx);
}

const overlaySignatureByCanvas = new WeakMap();

function overlayColorSignature() {
  let signature = `${selectedMaskId == null ? '' : selectedMaskId};`;
  currentMasks.forEach((mask) => {
    signature += `${mask.id}:${mask.label}:${mask.visible ? 1 : 0}:${mask.color || ''}:`
      + `${mask.opacity == null ? '' : mask.opacity};`;
  });
  return signature;
}

function overlayLabelmapSignature() {
  if (!currentLabelmap?.labels || !(currentLabelmap.nx > 0)) return '';
  return `${currentLabelmap.nx}x${currentLabelmap.ny}x${currentLabelmap.nz}:`
    + `${currentLabelmap.labels.length}:${currentLabelmap.source || ''}`;
}

function overlayCameraVector(value) {
  if (!Array.isArray(value) && !ArrayBuffer.isView(value)) return '';
  return Array.from(value).map((n) => Number(n).toFixed(3)).join(',');
}

// Cornerstone 的 planar Viewport 把首次解析时的画布尺寸缓存在
// cachedCanvasDimensions 里（从 renderContext.vtk.canvas.clientWidth 取值）。
// 新布局里刚启用/刚显示出来的视口在第一次 IMAGE_RENDERED 时画布可能还是
// 默认的 300×150，canvasToWorld 会用错尺寸缓存出一套错误投影，而且要等到
// 下一次 viewport.resize() 才清掉；镜头本身（getCamera）却是对的，所以
// 覆盖层的签名看起来没变，Mask 会一直停在错位的位置（缩放/切布局后跑偏）。
// 这里直接用 getCamera() 的镜头参数还原投影，和 Cornerstone 的
// canvasToWorldPlanarViewState 同一套公式，不依赖那层缓存。
function cameraToCanvasWorld(camera, cssX, cssY, cssWidth, cssHeight) {
  const focal = camera?.focalPoint;
  const viewUp = camera?.viewUp;
  const normal = camera?.viewPlaneNormal;
  if (!focal || !viewUp || !normal
      || focal.length < 3 || viewUp.length < 3 || normal.length < 3) return null;
  const safeW = Math.max(Number(cssWidth) || 0, 1);
  const safeH = Math.max(Number(cssHeight) || 0, 1);
  const normalize = (v) => {
    const len = Math.hypot(v[0], v[1], v[2]) || 1;
    return [v[0] / len, v[1] / len, v[2] / len];
  };
  const up = normalize(viewUp);
  const n = normalize(normal);
  let right = [
    up[1] * n[2] - up[2] * n[1],
    up[2] * n[0] - up[0] * n[2],
    up[0] * n[1] - up[1] * n[0],
  ];
  const rightLen = Math.hypot(right[0], right[1], right[2]);
  right = rightLen < 1e-6 ? [1, 0, 0] : right.map((v) => v / rightLen);
  const parallelScale = Number(camera.parallelScale) > 0 ? Number(camera.parallelScale) : 1;
  const worldHeight = parallelScale * 2;
  const presentation = camera.presentationScale;
  const scaleRatio = presentation && Number(presentation[0]) > 0 && Number(presentation[1]) > 0
    ? Number(presentation[0]) / Number(presentation[1])
    : 1;
  const worldWidth = worldHeight * (safeW / safeH) / (scaleRatio || 1);
  const xOffset = (cssX / safeW - 0.5) * worldWidth;
  const yOffset = (0.5 - cssY / safeH) * worldHeight;
  return [
    focal[0] + right[0] * xOffset + up[0] * yOffset,
    focal[1] + right[1] * xOffset + up[1] * yOffset,
    focal[2] + right[2] * xOffset + up[2] * yOffset,
  ];
}

/**
 * 覆盖层是否真的需要重画。窗宽窗位（VOI）变化不影响几何位置，
 * 但每次 VOI_MODIFIED 都会走到这里；没有这个签名，拖 W/L 时每帧都要
 * 把三个视口按像素重采样一遍，是阅片台卡顿的主因。
 */
function overlaySignature(plane, canvas, viewport) {
  if (!viewport) return '';
  const camera = viewport.getCamera?.() || {};
  return [
    plane,
    canvas.width,
    canvas.height,
    currentSliceIndex(viewport),
    overlayLabelmapSignature(),
    overlayColorSignature(),
    overlayCameraVector(camera.position),
    overlayCameraVector(camera.focalPoint),
    overlayCameraVector(camera.viewUp),
    overlayCameraVector(camera.viewPlaneNormal),
    overlayCameraVector(camera.presentationScale),
    camera.flipHorizontal ? '1' : '0',
    camera.flipVertical ? '1' : '0',
    Number.isFinite(camera.parallelScale) ? camera.parallelScale.toFixed(4) : '',
  ].join('|');
}

function drawMaskOverlay() {
  const planes = overlayCanvases();
  const colors = hasData && currentMasks.length ? organColorMap() : new Map();
  planes.forEach(({ plane, canvas, host, viewportId }) => {
    if (!canvas || !host || !host.isConnected) return;
    // 单层图布局里的冠/矢视口是 display:none，别在隐藏视口上做逐像素重绘
    if (host.offsetParent === null) return;
    // Coordinates from Cornerstone are CSS pixels. Allocate a backing store
    // only for active overlays, using the content box (no viewport border).
    const dpr = window.devicePixelRatio || 1;
    const w = Math.round(canvas.clientWidth * dpr);
    const h = Math.round(canvas.clientHeight * dpr);
    if (w < 4 || h < 4) return;
    if (!colors.size) {
      if (canvas.width !== 1) canvas.width = canvas.height = 1;
      canvas.__medclawOverlayImage = null;
      overlaySignatureByCanvas.delete(canvas);
      return;
    }
    if (canvas.width !== w || canvas.height !== h) {
      canvas.width = w;
      canvas.height = h;
      overlaySignatureByCanvas.delete(canvas);
    }
    const viewport = renderingEngine?.getViewport?.(viewportId);
    const signature = overlaySignature(plane, canvas, viewport);
    if (overlaySignatureByCanvas.get(canvas) === signature) return;
    overlaySignatureByCanvas.set(canvas, signature);
    const ctx = canvas.getContext('2d');
    if (!ctx) return;
    ctx.clearRect(0, 0, canvas.width, canvas.height);
    if (!colors.size || !viewport) return;
    if (currentLabelmap?.labels && currentLabelmap.nx > 0) {
      drawLabelmapOnViewport(ctx, canvas, viewport, colors);
      return;
    }
    if (plane !== 'axial') return;
    ctx.save();
    ctx.scale(w / canvas.clientWidth, h / canvas.clientHeight);
    drawMaskMarkers(ctx, canvas);
    ctx.restore();
  });
}

function drawMaskMarkers(ctx, canvas) {
  const axial = getAxialViewport();
  const sliceIndex = currentSliceIndex(axial);
  currentMasks.forEach((mask) => {
    if (!mask.visible || !maskOnCurrentSlice(mask, sliceIndex)) return;
    const pt = ijkToOverlay(mask, canvas);
    if (!pt) return;
    const selected = mask.id === selectedMaskId;
    const radius = Math.max(10, Math.min(canvas.clientWidth, canvas.clientHeight) * 0.035);
    ctx.beginPath();
    ctx.arc(pt.x, pt.y, radius, 0, Math.PI * 2);
    ctx.fillStyle = rgbCss(mask.color, selected ? 0.28 : 0.18);
    ctx.fill();
    ctx.lineWidth = selected ? 2.4 : 1.6;
    ctx.strokeStyle = rgbCss(mask.color, 0.95);
    ctx.stroke();
    ctx.beginPath();
    ctx.moveTo(pt.x - radius * 1.6, pt.y);
    ctx.lineTo(pt.x + radius * 1.6, pt.y);
    ctx.moveTo(pt.x, pt.y - radius * 1.6);
    ctx.lineTo(pt.x, pt.y + radius * 1.6);
    ctx.stroke();
    ctx.font = '12px Segoe UI, Microsoft YaHei, sans-serif';
    ctx.fillStyle = rgbCss(mask.color, 1);
    ctx.fillText(mask.name, pt.x + radius + 4, pt.y - 4);
  });
}

function sampleLabelId(i, j, k) {
  const { nx, ny, nz, labels } = currentLabelmap;
  if (i < 0 || j < 0 || k < 0 || i >= nx || j >= ny || k >= nz) return 0;
  return labels[(k * ny + j) * nx + i] || 0;
}

function drawLabelmapOnViewport(ctx, canvas, viewport, colors) {
  const width = canvas.width;
  const height = canvas.height;
  if (width < 2 || height < 2) return;
  let camera;
  try {
    camera = viewport.getCamera?.();
  } catch {
    return;
  }
  if (!camera) return;
  const cssWidth = canvas.clientWidth || width;
  const cssHeight = canvas.clientHeight || height;
  const maxCssX = (width - 1) * cssWidth / width;
  const maxCssY = (height - 1) * cssHeight / height;
  const tl = cameraToCanvasWorld(camera, 0, 0, cssWidth, cssHeight);
  const tr = cameraToCanvasWorld(camera, maxCssX, 0, cssWidth, cssHeight);
  const bl = cameraToCanvasWorld(camera, 0, maxCssY, cssWidth, cssHeight);
  if (!tl || !tr || !bl) return;
  const originIjk = worldToLabelIjk(tl, false);
  const rightIjk = worldToLabelIjk(tr, false);
  const downIjk = worldToLabelIjk(bl, false);
  if (!originIjk || !rightIjk || !downIjk) return;
  const diX = (rightIjk[0] - originIjk[0]) / Math.max(1, width - 1);
  const djX = (rightIjk[1] - originIjk[1]) / Math.max(1, width - 1);
  const dkX = (rightIjk[2] - originIjk[2]) / Math.max(1, width - 1);
  const diY = (downIjk[0] - originIjk[0]) / Math.max(1, height - 1);
  const djY = (downIjk[1] - originIjk[1]) / Math.max(1, height - 1);
  const dkY = (downIjk[2] - originIjk[2]) / Math.max(1, height - 1);
  const { nx, ny, nz, labels } = currentLabelmap;
  // Work at native density up to 2 MP, then bound per-frame resampling cost.
  const step = Math.max(1, Math.ceil(Math.sqrt(width * height / 2100000)));
  let image = canvas.__medclawOverlayImage;
  if (!image || image.width !== width || image.height !== height) {
    image = ctx.createImageData(width, height);
    canvas.__medclawOverlayImage = image;
  } else {
    image.data.fill(0);
  }
  const pixels = image.data;
  let painted = false;
  for (let y = 0; y < height; y += step) {
    const i0 = originIjk[0] + diY * y;
    const j0 = originIjk[1] + djY * y;
    const k0 = originIjk[2] + dkY * y;
    const yEnd = Math.min(height, y + step);
    for (let x = 0; x < width; x += step) {
      const i = Math.round(i0 + diX * x);
      const j = Math.round(j0 + djX * x);
      const k = Math.round(k0 + dkX * x);
      if (i < 0 || j < 0 || k < 0 || i >= nx || j >= ny || k >= nz) continue;
      const id = labels[(k * ny + j) * nx + i];
      if (!id) continue;
      const entry = colors.get(id);
      if (!entry) continue;
      const alpha = Math.round(
        (entry.selected ? Math.max(entry.opacity, 0.72) : entry.opacity) * 150
      );
      const xEnd = Math.min(width, x + step);
      for (let yy = y; yy < yEnd; yy += 1) {
        let p = (yy * width + x) * 4;
        for (let xx = x; xx < xEnd; xx += 1) {
          pixels[p] = entry.rgb[0];
          pixels[p + 1] = entry.rgb[1];
          pixels[p + 2] = entry.rgb[2];
          pixels[p + 3] = alpha;
          p += 4;
        }
      }
      painted = true;
    }
  }
  if (!painted) return;
  ctx.putImageData(image, 0, 0);
}

// ============================================================
// Mask 3D 面绘制（表面重建）
// 分割 Mask 在 3D 里不再走体渲染（体绘制），而是提取等值面网格做面绘制，
// 并对表面做体域高斯 + 网格 Taubin 两级平滑。见 src/mask-surface.js。
// ============================================================
function currentVolumeLooksLikeLabelmap() {
  if (currentLabelmap && currentVolume) return false;
  const range = getVolumeScalarRange();
  if (!range) return false;
  if (range.max <= 1.5) return false;
  return range.min >= 0 && range.max <= 255 && range.max < 200;
}

/** 交给面绘制层的标签体素网格：优先用 Mask 标签卷，其次用「原图本身即标签图」的体数据。 */
function maskLabelGrid() {
  if (currentVolumeLooksLikeLabelmap()) {
    const data = currentVolume?.getScalarData?.();
    const dims = currentVolume?.dimensions;
    if (!data || !Array.isArray(dims) || dims.some((d) => !Number(d))) return null;
    return {
      nx: dims[0],
      ny: dims[1],
      nz: dims[2],
      spacing: currentVolume.spacing || [1, 1, 1],
      origin: currentVolume.origin || [0, 0, 0],
      direction: currentVolume.direction || [1, 0, 0, 0, 1, 0, 0, 0, 1],
      data,
      signature: `volume:${currentVolumeId}:${dims[0]}x${dims[1]}x${dims[2]}`,
    };
  }
  const labelmap = currentLabelmap;
  if (!labelmap?.labels || !labelmap.nx || !labelmap.ny || !labelmap.nz) return null;
  return {
    nx: labelmap.nx,
    ny: labelmap.ny,
    nz: labelmap.nz,
    spacing: labelmap.spacing || labelmap.pix || currentVolume?.spacing || [1, 1, 1],
    origin: labelmap.origin || currentVolume?.origin || [0, 0, 0],
    direction: labelmap.direction || currentVolume?.direction || [1, 0, 0, 0, 1, 0, 0, 0, 1],
    data: labelmap.labels,
    signature: `labelmap:${currentVolumeId}:${labelmap.source || ''}:${labelmap.nx}x${labelmap.ny}x${labelmap.nz}`,
  };
}

function maskSurfaceColors() {
  const colors = new Map();
  organColorMap().forEach((entry, id) => {
    const mask = currentMasks.find((item) => Number(item.label) === id);
    // 3D 表面直接用卡片上的不透明度：选中态只在 2D 覆盖层里加权，
    // 否则把不透明度拖到 0 也藏不住表面。
    colors.set(id, { rgb: entry.rgb, opacity: entry.opacity, name: mask?.name });
  });
  return colors;
}

function mask3DContext() {
  const viewport3D = renderingEngine?.getViewport?.(VIEWPORT_IDS.D3);
  const renderer = viewport3D?.getRenderer?.();
  if (!viewport3D || !renderer) return null;
  return {
    renderer,
    contains: (actor) => (renderer.getViewProps?.() || []).includes(actor),
  };
}

// ============================================================
// 器官表面 × 体渲染共存
// ------------------------------------------------------------
// 面绘制走不透明通道，体渲染在不透明通道之后合成，因此体渲染的不透明
// 外壳会完全挡住器官表面（旧实现把 Mask 当体积渲染叠在 CT 之上，所以一直可见）。
// 显示器官表面时按比例淡化体渲染转移函数，让表面能透出来；没有表面时还原。
// ============================================================
const MASK_SURFACE_VOLUME_DIM = 0.05;
let activeVolumeDimRatio = 1;

/** 按 ratio 缩放体渲染的不透明度曲线；不做缓存，避免与密度偏移互相污染。 */
function scaleVolumeOpacityCurve(actor, ratio) {
  const opacityFunction = actor?.getProperty?.().getScalarOpacity?.(0);
  if (!opacityFunction || !Number.isFinite(ratio) || ratio === 1) return false;
  const nodes = [];
  for (let index = 0; index < opacityFunction.getSize(); index += 1) {
    const node = [0, 0, 0, 0];
    opacityFunction.getNodeValue(index, node);
    nodes.push([node[0], Math.max(0, Math.min(1, node[1] * ratio))]);
  }
  if (!nodes.length) return false;
  opacityFunction.removeAllPoints();
  nodes.forEach((node) => opacityFunction.addPoint(node[0], node[1]));
  opacityFunction.modified?.();
  actor.modified?.();
  return true;
}

/** 转移函数被整体替换（换预设）后调用，否则淡化系数会与实际曲线不一致。 */
function resetMaskVolumeDim() {
  activeVolumeDimRatio = 1;
}

function syncMaskVolumeDim(hasSurfaces) {
  const target = hasSurfaces ? MASK_SURFACE_VOLUME_DIM : 1;
  if (Math.abs(target - activeVolumeDimRatio) < 1e-6) return false;
  const viewport3D = renderingEngine?.getViewport?.(VIEWPORT_IDS.D3);
  const actor = viewport3D ? getPrimaryVolumeActor(viewport3D) : null;
  if (!actor) return false;
  if (!scaleVolumeOpacityCurve(actor, target / activeVolumeDimRatio)) return false;
  activeVolumeDimRatio = target;
  return true;
}

function refreshMaskVolumeDim() {
  return syncMaskVolumeDim((maskSurfaceLayer?.stats?.().visible || 0) > 0);
}

function getMaskSurfaceLayer() {
  if (!maskSurfaceLayer) {
    maskSurfaceLayer = createMaskSurfaceLayer({
      getGrid: maskLabelGrid,
      getColors: maskSurfaceColors,
      getContext: mask3DContext,
      onLog: (message) => console.warn(message),
      onBuild: ({ label, name, pointCount, cellCount, ms, queued }) => {
        console.info(
          `[mask-surface] ${name || label}: ${cellCount} 面 / ${pointCount} 顶点, ${ms}ms` +
            (queued ? `, 队列 ${queued}` : '')
        );
        refreshMaskVolumeDim();
        scheduleMaskSurfaceRender();
      },
    });
  }
  return maskSurfaceLayer;
}

/** 彻底释放：销毁全部表面 actor（引擎销毁或整页卸载时调用）。 */
function disposeMaskSurfaces() {
  maskSurfaceLayer?.dispose();
}

/** 标签卷被替换 / 重新采样后调用，强制丢弃已缓存的网格。 */
function invalidateMaskSurfaces() {
  maskSurfaceLayer?.invalidate();
}

/**
 * vtk.js 在新增 actor 的那一帧只建渲染节点、不绘制它，所以要再补一次渲染。
 * 用渲染完成事件驱动，避免依赖 rAF/定时器的时序。
 */
let maskSurfaceExtraRender = false;

function renderMaskSurface3D() {
  safeRenderViewports([VIEWPORT_IDS.D3], { onWebGlError: 'ignore' });
}

function scheduleMaskSurfaceRender() {
  maskSurfaceExtraRender = true;
  renderMaskSurface3D();
  // 兜底：万一渲染完成事件没送到（suppressEvents 等），也补一次。
  setTimeout(() => {
    if (maskSurfaceExtraRender) onMaskSurfaceRendered();
  }, 150);
}

function onMaskSurfaceRendered() {
  if (!maskSurfaceExtraRender) return;
  maskSurfaceExtraRender = false;
  renderMaskSurface3D();
}

function syncMaskSurfaces() {
  if (!hasData || !renderingEngine || !volume3DEnabled) return 0;
  try {
    const surfaces = getMaskSurfaceLayer().sync();
    refreshMaskVolumeDim();
    scheduleMaskSurfaceRender();
    return surfaces;
  } catch (error) {
    console.warn('Mask 表面渲染失败:', error);
    return 0;
  }
}

function invertDirection(direction) {
  const m = direction || [1, 0, 0, 0, 1, 0, 0, 0, 1];
  const a00 = m[0], a01 = m[3], a02 = m[6];
  const a10 = m[1], a11 = m[4], a12 = m[7];
  const a20 = m[2], a21 = m[5], a22 = m[8];
  const det = a00 * (a11 * a22 - a12 * a21)
    - a01 * (a10 * a22 - a12 * a20)
    + a02 * (a10 * a21 - a11 * a20);
  if (Math.abs(det) < 1e-8) return m.slice();
  const invDet = 1 / det;
  return [
    (a11 * a22 - a12 * a21) * invDet,
    (a20 * a12 - a10 * a22) * invDet,
    (a10 * a21 - a20 * a11) * invDet,
    (a21 * a02 - a01 * a22) * invDet,
    (a00 * a22 - a20 * a02) * invDet,
    (a20 * a01 - a00 * a21) * invDet,
    (a01 * a12 - a11 * a02) * invDet,
    (a10 * a02 - a00 * a12) * invDet,
    (a00 * a11 - a10 * a01) * invDet,
  ];
}

function worldToIjk(world, origin, direction, spacing, round = true) {
  const dx = world[0] - origin[0];
  const dy = world[1] - origin[1];
  const dz = world[2] - origin[2];
  const inv = invertDirection(direction);
  const lx = inv[0] * dx + inv[3] * dy + inv[6] * dz;
  const ly = inv[1] * dx + inv[4] * dy + inv[7] * dz;
  const lz = inv[2] * dx + inv[5] * dy + inv[8] * dz;
  const i = lx / (spacing[0] || 1);
  const j = ly / (spacing[1] || 1);
  const k = lz / (spacing[2] || 1);
  return round
    ? [Math.round(i), Math.round(j), Math.round(k)]
    : [i, j, k];
}

function ijkToWorldAt(i, j, k, origin, direction, spacing) {
  const sx = i * (spacing[0] || 1);
  const sy = j * (spacing[1] || 1);
  const sz = k * (spacing[2] || 1);
  return [
    origin[0] + direction[0] * sx + direction[3] * sy + direction[6] * sz,
    origin[1] + direction[1] * sx + direction[4] * sy + direction[7] * sz,
    origin[2] + direction[2] * sx + direction[5] * sy + direction[8] * sz,
  ];
}

function radarMaskOverlapsVolume(src, volume) {
  const srcNz = Number(src?.nz) || 0;
  const volNz = Number(volume?.dimensions?.[2]) || 0;
  if (srcNz < 2 || volNz < 2) return false;
  const srcMm = srcNz * (Number(src?.spacing?.[2] || src?.pix?.[2]) || 1);
  const volMm = volNz * (Number(volume?.spacing?.[2]) || 1);
  return Math.abs(srcMm - volMm) / Math.max(srcMm, volMm) < 0.35;
}

function alignRadarMaskToVolume(src, volume) {
  if (!src || !volume?.dimensions) return src;
  if (src.nx === volume.dimensions[0]
      && src.ny === volume.dimensions[1]
      && src.nz === volume.dimensions[2])
    return src;
  if (!radarMaskOverlapsVolume(src, volume)) return src;
  const origin = volume.origin || [0, 0, 0];
  const direction = volume.direction || [1, 0, 0, 0, 1, 0, 0, 0, 1];
  const spacing = volume.spacing || [1, 1, 1];
  const [nx, ny, nz] = volume.dimensions;
  const srcSpacing = [
    (nx * spacing[0]) / src.nx,
    (ny * spacing[1]) / src.ny,
    (nz * spacing[2]) / src.nz,
  ];
  return {
    ...src,
    origin,
    direction,
    spacing: srcSpacing,
    pix: srcSpacing,
    alignedToVolume: true,
  };
}

function resampleLabelmapToVolume(volume = currentVolume) {
  if (!currentLabelmap?.labels || !volume?.dimensions) return currentLabelmap;
  const src = currentLabelmap;
  const [nx, ny, nz] = volume.dimensions;
  if (src.nx === nx && src.ny === ny && src.nz === nz) {
    src.origin = volume.origin || src.origin || [0, 0, 0];
    src.direction = volume.direction || src.direction || [1, 0, 0, 0, 1, 0, 0, 0, 1];
    src.spacing = volume.spacing || src.spacing || src.pix;
    src.pix = src.spacing || src.pix;
    currentLabelmap = src;
    return src;
  }
  const packed = src.labels.BYTES_PER_ELEMENT === 1
    ? new Uint8Array(nx * ny * nz)
    : new Uint16Array(nx * ny * nz);
  const origin = volume.origin || [0, 0, 0];
  const direction = volume.direction || [1, 0, 0, 0, 1, 0, 0, 0, 1];
  const spacing = volume.spacing || [1, 1, 1];
  const srcOrigin = src.origin || origin;
  const srcDirection = src.direction || direction;
  const srcSpacing = src.spacing || src.pix || [1, 1, 1];
  const srcNx = src.nx;
  const srcNy = src.ny;
  const srcNz = src.nz;
  const labels = src.labels;
  for (let k = 0; k < nz; k += 1) {
    for (let j = 0; j < ny; j += 1) {
      for (let i = 0; i < nx; i += 1) {
        const world = ijkToWorldAt(i, j, k, origin, direction, spacing);
        const [si, sj, sk] = worldToIjk(world, srcOrigin, srcDirection, srcSpacing, true);
        if (si < 0 || sj < 0 || sk < 0 || si >= srcNx || sj >= srcNy || sk >= srcNz) continue;
        packed[(k * ny + j) * nx + i] = labels[(sk * srcNy + sj) * srcNx + si] || 0;
      }
    }
  }
  currentLabelmap = {
    ...src,
    nx,
    ny,
    nz,
    pix: spacing,
    spacing,
    origin,
    direction,
    labels: packed,
    resampledToVolume: true,
  };
  invalidateMaskSurfaces();
  return currentLabelmap;
}

function sameVec(a, b, eps) {
  if (!a || !b || a.length !== b.length) return false;
  for (let i = 0; i < a.length; i += 1) {
    if (Math.abs(Number(a[i]) - Number(b[i])) > eps) return false;
  }
  return true;
}

// 旧的「Mask 体渲染叠加」实现（ensureLabelmapVolume / mountLabelmapOn3D /
// applyOrganColorsTo3D）已由 Mask 3D 面绘制取代，见上方 syncMaskSurfaces。

function updatePatientChip() {
  const chip = document.getElementById('patientChip');
  const seriesName = document.getElementById('seriesName');
  const seriesSub = document.getElementById('seriesSub');
  const hudPatient = document.getElementById('hudAxPatient');
  const hudSeries = document.getElementById('hudAxSeries');
  const meta = currentStudyMeta || {};
  const name = formatDicomName(meta.patientName) || '未知患者';
  const sex = formatPatientSex(meta.patientSex);
  const age = meta.patientAge || '';
  const modality = meta.modality || '';
  const desc = meta.seriesDescription || meta.studyDescription || meta.protocolName || '';
  const date = formatDicomDate(meta.studyDate);
  const study = meta.accessionNumber || meta.studyId || '';
  const parts = [
    `患者: <span>${name}</span>`,
    [sex, age].filter(Boolean).join(' / '),
    [modality, desc].filter(Boolean).join(' '),
    date,
    study ? `Study: <span>${study}</span>` : '',
  ].filter(Boolean);
  if (chip) chip.innerHTML = parts.length ? parts.join(' ｜ ') : '未加载影像';
  if (seriesName) {
    const seriesNo = meta.seriesNumber ? `S${meta.seriesNumber} · ` : '';
    seriesName.textContent = `${seriesNo}${desc || modality || '序列'}`;
  }
  if (seriesSub) {
    const thick = meta.sliceThickness ? `层厚 ${meta.sliceThickness}mm` : '';
    seriesSub.innerHTML = [modality, desc, thick].filter(Boolean).join(' · ') || '';
    if (currentSliceInfos.length) {
      seriesSub.innerHTML += `${seriesSub.innerHTML ? '<br>' : ''}Inst 1 – ${currentSliceInfos.length}`;
    }
  }
  if (hudPatient) {
    hudPatient.innerHTML = `${name}${sex || age ? ` / ${[sex, age].filter(Boolean).join(' / ')}` : ''}${date ? `<br>${date}` : ''}`;
  }
  if (hudSeries) {
    hudSeries.textContent = [desc || modality, meta.sliceThickness ? `层厚 ${meta.sliceThickness}mm` : '']
      .filter(Boolean).join(' · ');
  }
  updatePrimaryViewLabel();
}

function getAxialViewport() {
  return renderingEngine?.getViewport?.(VIEWPORT_IDS.AXIAL);
}

function sourceImageCount() {
  return Math.max(1, currentSliceInfos.length || 0);
}

function isSingleSourceImage() {
  return sourceImageCount() <= 1;
}

function volumeIsPlanar(volume, imageCount) {
  if ((imageCount || 0) <= 1) return true;
  const dims = volume?.dimensions;
  return Array.isArray(dims) && dims.some((d) => Number(d) <= 1);
}

function acquisitionOrientationName() {
  const id = !useGpuRendering && getAxialViewport()?.getCurrentImageId?.();
  const plane = id && metaData.get('imagePlaneModule', id);
  const cosines = plane?.rowCosines && plane?.columnCosines
    ? [...plane.rowCosines, ...plane.columnCosines].join(' ') : '';
  const iop = String(cosines || currentStudyMeta.imageOrientation || '')
    .split(/\\|\s+/)
    .map(Number)
    .filter((n) => !Number.isNaN(n));
  if (iop.length < 6) return 'Acquisition';
  const normal = [
    iop[1] * iop[5] - iop[2] * iop[4],
    iop[2] * iop[3] - iop[0] * iop[5],
    iop[0] * iop[4] - iop[1] * iop[3],
  ];
  const ax = Math.abs(normal[0]);
  const ay = Math.abs(normal[1]);
  const az = Math.abs(normal[2]);
  if (az >= ax && az >= ay) return 'Axial';
  if (ay >= ax && ay >= az) return 'Coronal';
  return 'Sagittal';
}

function updatePrimaryViewLabel() {
  const planar = Boolean(document.body?.dataset.planarOnly);
  const nativePlane = !useGpuRendering && isStackViewport(getAxialViewport());
  const name = planar || nativePlane ? acquisitionOrientationName() : 'Axial';
  const lbl = document.querySelector('#container-axial .corner.tl .lbl');
  if (lbl) lbl.textContent = name;
  const vpLabel = document.querySelector('#container-axial .viewport-label');
  if (vpLabel) vpLabel.textContent = name;
  const marks = document.querySelectorAll('#container-axial .orient');
  const map = {
    Axial: ['R', 'L', 'A', 'P'],
    Sagittal: ['A', 'P', 'S', 'I'],
    Coronal: ['R', 'L', 'S', 'I'],
  };
  let labels = map[name] || map.Axial;
  if (nativePlane) {
    // Native stack order can differ from the resliced LPS orientation.
    const vp = getAxialViewport();
    const id = vp.getCurrentImageId?.();
    const plane = id && metaData.get('imagePlaneModule', id);
    const edges = v => {
      if (!v?.length) return ['', ''];
      const axis = [0, 1, 2].sort((a, b) => Math.abs(v[b]) - Math.abs(v[a]))[0];
      const pair = ['RL', 'AP', 'IS'][axis].split('');
      return (v[axis] < 0) !== (vp.getRotation?.() === 180) ? pair.reverse() : pair;
    };
    labels = [...edges(plane?.rowCosines), ...edges(plane?.columnCosines)];
  }
  if (marks.length >= 4) {
    marks[0].textContent = labels[0];
    marks[1].textContent = labels[1];
    marks[2].textContent = labels[2];
    marks[3].textContent = labels[3];
  }
}

function isStackViewport(viewport) {
  const type = viewport?.requestedType || viewport?.type;
  return type === Enums.ViewportType.STACK || type === 'stack';
}

// Stack shows native DICOM rows (often posterior-up). MPR axial uses
// viewUp = anterior, looking toward the feet. Rotate the 2D stack 180°
// so single-series matches MPR; never change MPR cameras.
const STACK_MATCH_MPR_ROTATION = 180;

function applyStackOrientationToMatchMpr(viewport = getAxialViewport()) {
  if (!isStackViewport(viewport)) return;
  try {
    // StackViewport.setProperties() ignores rotation. Use the dedicated API.
    if (typeof viewport.setRotation === 'function') {
      const cpuVolume = !useGpuRendering && /^(nifti|localVolume):/.test(viewport.getCurrentImageId?.() || '');
      if (cpuVolume) {
        const plane = metaData.get('imagePlaneModule', viewport.getCurrentImageId());
        const reversed = plane?.rowCosines?.[0] < -0.5 && plane?.columnCosines?.[1] < -0.5;
        viewport.setRotation(reversed ? 180 : 0);
        // CPU setRotation alone does not invalidate its cached canvas transform.
        viewport.setCamera({ scale: viewport.getZoom() });
      } else {
        viewport.setRotation(STACK_MATCH_MPR_ROTATION);
      }
      return;
    }
    viewport.setCamera?.({
      viewUp: [0, 1, 0],
      flipHorizontal: true,
      flipVertical: true,
    });
  } catch (error) {
    console.warn('单序列方位对齐失败:', error);
  }
}

function enableOrthographicAxial() {
  const axialEl = document.getElementById('viewport-axial');
  if (!axialEl || !renderingEngine) return;
  try {
    renderingEngine.disableElement(VIEWPORT_IDS.AXIAL);
  } catch {
    /* ignore */
  }
  enableOrthographicViewport(
    VIEWPORT_IDS.AXIAL,
    'viewport-axial',
    Enums.OrientationAxis.AXIAL,
    useGpuRendering ? Enums.RenderBackends.GPU : Enums.RenderBackends.CPU
  );
}

async function showSingleImageSkipMessage() {
  const axial = document.getElementById('viewport-axial');
  if (!axial) return;
  let note = document.getElementById('singleImageSkipNote');
  if (!note) {
    note = document.createElement('div');
    note.id = 'singleImageSkipNote';
    note.className = 'single-image-skip';
    axial.parentElement?.appendChild(note);
  }
  note.textContent = '单张 DICOM 不进行预览，请打开整个序列文件夹后再查看。';
  note.hidden = false;
}

function hideSingleImageSkipMessage() {
  const note = document.getElementById('singleImageSkipNote');
  if (note) note.hidden = true;
}

async function displayStackOnAxial(imageIds, options = {}) {
  const axialEl = document.getElementById('viewport-axial');
  if (!axialEl) {
    throw new Error('轴向视口不存在');
  }
  if (!renderingEngine) {
    throw new Error(renderingEngineMissingMessage());
  }
  const planarOnly = options.planarOnly === true || (
    options.planarOnly !== false && imageIds.length <= 1
  );
  try {
    renderingEngine.disableElement(VIEWPORT_IDS.AXIAL);
  } catch {
    /* ignore */
  }
  renderingEngine.enableElement({
    viewportId: VIEWPORT_IDS.AXIAL,
    type: Enums.ViewportType.STACK,
    element: axialEl,
    defaultOptions: {
      renderBackend: useGpuRendering ? Enums.RenderBackends.GPU : Enums.RenderBackends.CPU,
      background: [0, 0, 0],
    },
  });
  const viewport = renderingEngine.getViewport(VIEWPORT_IDS.AXIAL);
  const index = Math.min(imageIds.length - 1, options.index ?? 0);
  await viewport.setStack(imageIds, index);
  if (!useGpuRendering) {
    const image = cache.getImage(imageIds[index]);
    if (image?.rowPixelSpacing > image?.columnPixelSpacing) {
      // StackViewport.getCameraCPU uses physical distance per CSS pixel,
      // while setCameraCPU assumes square pixels. Correct only parallel
      // zoom requests so a drag doesn't compound the spacing ratio.
      const setCamera = viewport.setCamera.bind(viewport);
      viewport.setCamera = (camera, ...args) => {
        if (camera.parallelScale > 0 && camera.scale == null) {
          const before = viewport.getCamera();
          camera = { ...camera, scale: before.scale * before.parallelScale / camera.parallelScale };
        }
        return setCamera(camera, ...args);
      };
    }
  }
  const preset = PRESETS[activePreset] || PRESETS.soft;
  let voiRange = getPresetVoiRange(preset);
  {
    const image = cache.getImage(imageIds[index]);
    const min = image?.minPixelValue;
    const max = image?.maxPixelValue;
    const localStack = String(imageIds[0] || '').startsWith('localVolume:');
    if (Number.isFinite(min) && Number.isFinite(max)
        && (localStack || (min > -200 && max < 200))) {
      voiRange = { lower: min, upper: Math.max(min + 1e-3, max) };
    }
  }
  if (options.voiRange) voiRange = options.voiRange;
  lastVoiRange = voiRange;
  try {
    viewport.setProperties({ voiRange });
  } catch {
    /* ignore */
  }
  viewport.resetCamera({
    resetPan: true,
    resetZoom: true,
    resetToCenter: true,
    resetRotation: false,
  });
  applyStackOrientationToMatchMpr(viewport);
  viewport.render();
  pendingStackImageIds = imageIds.slice();
  scheduleFitViewport();
  if (planarOnly) {
    document.body.dataset.planarOnly = '1';
    setLayoutButtonsForPlanar(true);
  } else {
    delete document.body.dataset.planarOnly;
    setLayoutButtonsForPlanar(false);
  }
  applyGridLayout('single');
  currentViewerLayout = 'single';
  updatePrimaryViewLabel();
}

function applyAcquisitionViewIfPlanar(volume, imageCount) {
  if (!volumeIsPlanar(volume, imageCount)) {
    delete document.body.dataset.planarOnly;
    updatePrimaryViewLabel();
    return false;
  }
  document.body.dataset.planarOnly = '1';
  volume3DEnabled = false;
  setLayoutButtonsForPlanar(true);
  setViewerLayout('single');
  const viewport = renderingEngine?.getViewport(VIEWPORT_IDS.AXIAL);
  try {
    viewport?.setOrientation?.(Enums.OrientationAxis.ACQUISITION);
  } catch (error) {
    console.warn('切换采集方位失败:', error);
  }
  updatePrimaryViewLabel();
  return true;
}

function volumeSliceCount(viewport) {
  const dims = currentVolume?.dimensions;
  if (Array.isArray(dims) && dims.length >= 3) {
    const id = viewport?.id;
    if (id === VIEWPORT_IDS.SAGITTAL) return Math.max(1, dims[0]);
    if (id === VIEWPORT_IDS.CORONAL) return Math.max(1, dims[1]);
    return Math.max(1, dims[2]);
  }
  return viewport?.getNumberOfSlices?.() || sourceImageCount();
}

function volumeSliceIndex(viewport) {
  const dims = currentVolume?.dimensions;
  if (Array.isArray(dims) && dims.length >= 3) {
    try {
      const camera = viewport?.getCamera?.();
      const focal = camera?.focalPoint;
      if (focal && currentVolume.origin && currentVolume.direction && currentVolume.spacing) {
        const [i, j, k] = worldToIjk(
          focal,
          currentVolume.origin,
          currentVolume.direction,
          currentVolume.spacing,
          true
        );
        const id = viewport?.id;
        if (id === VIEWPORT_IDS.SAGITTAL) return clampIndex(i, dims[0]);
        if (id === VIEWPORT_IDS.CORONAL) return clampIndex(j, dims[1]);
        return clampIndex(k, dims[2]);
      }
    } catch {
      /* fall through */
    }
  }
  return 0;
}

function getDisplaySliceInfo(viewport) {
  if (isStackViewport(viewport)) {
    const ids = viewport.getImageIds?.() || pendingStackImageIds;
    const index = (viewport.getCurrentImageIdIndex?.() ?? 0) + 1;
    return { index, count: Math.max(1, ids?.length || 1) };
  }
  if (isSingleSourceImage()) {
    return { index: 1, count: 1 };
  }
  const count = volumeSliceCount(viewport);
  const index = volumeSliceIndex(viewport) + 1;
  return {
    index: Math.min(count, Math.max(1, index)),
    count,
  };
}

function expandDicomImageIds(imageIds) {
  const cacheManager = cornerstoneDICOMImageLoader.wadouri.dataSetCacheManager;
  const expanded = [];
  const sliceInfos = [];
  imageIds.forEach((imageId, fileIndex) => {
    const uri = imageId.startsWith('wadouri:')
      ? imageId.slice('wadouri:'.length)
      : imageId.substring(imageId.indexOf(':') + 1);
    const dataSet = cacheManager.get?.(uri);
    const nFrames = parseInt(dataSet?.intString?.('x00280008') || '1', 10) || 1;
    const sop = dataSet?.string?.('x00080018') || '';
    const inst = parseInt(dataSet?.string?.('x00200013') || String(fileIndex + 1), 10) || (fileIndex + 1);
    if (nFrames > 1) {
      const sep = /[?&]/.test(imageId) ? '&' : '?';
      for (let frame = 1; frame <= nFrames; frame += 1) {
        expanded.push(`${imageId}${sep}frame=${frame}`);
        sliceInfos.push({
          instanceNumber: frame,
          sopUID: sop ? `${sop} [${frame}/${nFrames}]` : `frame ${frame}`,
        });
      }
    } else {
      expanded.push(imageId);
      sliceInfos.push({
        instanceNumber: inst,
        sopUID: sop,
      });
    }
  });
  return { imageIds: expanded, sliceInfos };
}

function voiToWindow(range) {
  if (!range || range.lower == null || range.upper == null) return null;
  const width = range.upper - range.lower;
  const center = (range.upper + range.lower) / 2;
  return { width: Math.round(width), center: Math.round(center) };
}

function readViewportVoi(viewport) {
  const props = viewport?.getProperties?.() || {};
  let range = props.voiRange || props.VOIRange || lastVoiRange;
  if (!range || range.lower == null || range.upper == null) {
    try {
      const actor = viewport?.getActors?.()?.[0]?.actor;
      const cfun = actor?.getProperty?.()?.getRGBTransferFunction?.(0);
      const mapping = cfun?.getMappingRange?.();
      if (mapping && mapping.length >= 2 && mapping[0] !== mapping[1]) {
        range = { lower: mapping[0], upper: mapping[1] };
      }
    } catch {
      /* ignore */
    }
  }
  return voiToWindow(range);
}

function scheduleHudRefresh() {
  if (!hasData) return;
  if (hudRaf) return;
  hudRaf = requestAnimationFrame(() => {
    hudRaf = 0;
    refreshHud();
    scheduleMaskOverlay();
  });
}

function bindViewportHudEvents() {
  if (!renderingEngine) return;
  [VIEWPORT_IDS.AXIAL, VIEWPORT_IDS.SAGITTAL, VIEWPORT_IDS.CORONAL].forEach((viewportId) => {
    const viewport = renderingEngine.getViewport(viewportId);
    const el = viewport?.element;
    if (!el || hudBoundElements.has(el)) return;
    hudBoundElements.add(el);
    const onVoi = (event) => {
      if (voiSyncGuard) return;
      const range = event?.detail?.range || event?.detail?.voiRange;
      if (range?.lower != null && range?.upper != null) {
        lastVoiRange = range;
        displayLayers.nativeRange(range,true);
        syncMprVoiRange(viewportId, range);
        // 3D 外观是「默认」时，跟着 2D 窗宽窗位重建
        scheduleAutoVolumeTfRefresh();
      }
      scheduleHudRefresh();
    };
    trackListener(el, Enums.Events.CAMERA_MODIFIED, () => scheduleHudRefresh());
    trackListener(el, Enums.Events.VOI_MODIFIED, onVoi);
    trackListener(el, Enums.Events.IMAGE_RENDERED, () => {
      displayLayers.draw(renderingEngine?.getViewport(viewportId));
      scheduleHudRefresh();
    });
    trackListener(el, Enums.Events.VOLUME_NEW_IMAGE, () => scheduleHudRefresh());
  });
}

// 拖动 W/L 时 VOI_MODIFIED 每帧都会来一次，HUD 里的片数 / 缩放其实没变。
// 直接写 innerHTML 会触发无谓的 DOM 重建和排版，这里只写变化的那几块。
const hudHtmlCache = new Map();

function setHudInnerHtml(element, key, html) {
  if (!element) return;
  if (hudHtmlCache.get(key) === html) return;
  hudHtmlCache.set(key, html);
  element.innerHTML = html;
}

function refreshHud() {
  const axial = getAxialViewport();
  if (!axial || !hasData) return;
  const axialInfo = getDisplaySliceInfo(axial);
  const sliceIndex = axialInfo.index - 1;
  const sliceCount = axialInfo.count;
  const selectedWindow = displayLayers.overlayWindow;
  const voi = selectedWindow || readViewportVoi(axial)
    || voiToWindow(lastVoiRange)
    || (currentVolume?.voxelManager?.getRange
      ? (() => {
          const [min, max] = currentVolume.voxelManager.getRange() || [];
          return min == null || max == null ? null : voiToWindow({ lower: min, upper: max });
        })()
      : null);
  const ww = voi?.width;
  const wl = voi?.center;
  const cols = currentStudyMeta.columns || '';
  const rows = currentStudyMeta.rows || '';
  const size = rows && cols ? `${cols} × ${rows}` : '';
  const zoomLabel = viewport => {
    const zoom = viewport?.getZoom?.();
    return Number.isFinite(zoom) && zoom > 0 ? 'Zoom ' + Math.max(1, Math.round(zoom * 100)) + '%' : '';
  };
  const zoomText = zoomLabel(axial);

  const axBl = document.getElementById('hudAxBl');
  const axBr = document.getElementById('hudAxBr');
  const corBl = document.getElementById('hudCorBl');
  const sagBl = document.getElementById('hudSagBl');
  const corBr = document.getElementById('hudCorBr');
  const sagBr = document.getElementById('hudSagBr');
  const wcLine = ww != null && wl != null ? `W: ${ww} &nbsp;C: ${wl}` : 'W: — &nbsp;C: —';
  setHudInnerHtml(axBl, 'axBl', `Image: <b>${sliceIndex + 1} / ${sliceCount}</b><br>${wcLine}`);
  setHudInnerHtml(axBr, 'axBr', `${zoomText}${size ? `<br>${size}` : ''}`);
  const cor = renderingEngine?.getViewport?.(VIEWPORT_IDS.CORONAL);
  const sag = renderingEngine?.getViewport?.(VIEWPORT_IDS.SAGITTAL);
  if (corBl && cor) {
    const corVoi = selectedWindow || readViewportVoi(cor) || voi;
    const corWc = corVoi ? `W: ${corVoi.width} &nbsp;C: ${corVoi.center}` : wcLine;
    const corInfo = getDisplaySliceInfo(cor);
    setHudInnerHtml(corBl, 'corBl', `Slice: <b>${corInfo.index} / ${corInfo.count}</b><br>${corWc}`);
  }
  if (sagBl && sag) {
    const sagVoi = selectedWindow || readViewportVoi(sag) || voi;
    const sagWc = sagVoi ? `W: ${sagVoi.width} &nbsp;C: ${sagVoi.center}` : wcLine;
    const sagInfo = getDisplaySliceInfo(sag);
    setHudInnerHtml(sagBl, 'sagBl', `Slice: <b>${sagInfo.index} / ${sagInfo.count}</b><br>${sagWc}`);
  }
  const dims = currentVolume?.dimensions;
  for (const [vp, element, key, axis] of [[cor, corBr, 'corBr', 0], [sag, sagBr, 'sagBr', 1]]) {
    if (!vp || !element) continue;
    const matrix = dims ? dims[axis] + ' × ' + dims[2] : '';
    setHudInnerHtml(element, key, [zoomLabel(vp), matrix].filter(Boolean).join('<br>'));
  }
  if (statusLeft) {
    const statusHtml = `${useGpuRendering ? '' : 'CPU · '}Image <b>${sliceIndex + 1} / ${sliceCount}</b>`;
    if (statusLeft.innerHTML !== statusHtml) statusLeft.innerHTML = statusHtml;
  }

  scheduleSourcePreview();
}

function currentSliceIndex(viewport) {
  if (!viewport) return 0;
  if (isStackViewport(viewport)) {
    return viewport.getCurrentImageIdIndex?.() ?? 0;
  }
  return volumeSliceIndex(viewport);
}

function sliceCountOf(viewport) {
  if (isStackViewport(viewport)) {
    return Math.max(
      1,
      viewport.getImageIds?.()?.length || pendingStackImageIds.length || currentSliceInfos.length || 1
    );
  }
  return volumeSliceCount(viewport);
}

function jumpToSlice(index) {
  const axial = getAxialViewport();
  if (!axial || !hasData) return;
  const count = sliceCountOf(axial);
  const target = Math.max(0, Math.min(count - 1, Number(index) || 0));
  if (isStackViewport(axial) && typeof axial.setImageIdIndex === 'function') {
    axial.setImageIdIndex(target);
  } else {
    const current = currentSliceIndex(axial);
    const delta = target - current;
    if (delta) axial.scroll(delta);
  }
  try { axial.render(); } catch { /* ignore */ }
  refreshHud();
}

function stopCine() {
  cinePlaying = false;
  if (cineTimer) {
    clearInterval(cineTimer);
    cineTimer = null;
  }
  const playBtn = document.getElementById('btnCinePlay');
  if (playBtn) playBtn.textContent = '▶';
}

function toggleCine() {
  if (cinePlaying) {
    stopCine();
    return;
  }
  if (!hasData) return;
  cinePlaying = true;
  cineFps = readCineFps();
  const playBtn = document.getElementById('btnCinePlay');
  if (playBtn) playBtn.textContent = '⏸';
  cineTimer = setInterval(() => {
    const axial = getAxialViewport();
    if (!axial) return;
    const count = sliceCountOf(axial);
    const current = currentSliceIndex(axial);
    if (current >= count - 1) {
      if (cineLoop) jumpToSlice(0);
      else stopCine();
      return;
    }
    jumpToSlice(current + 1);
  }, Math.round(1000 / cineFps));
}

function readCineFps() {
  const input = document.getElementById('cineFpsInput');
  const value = Number(input?.value);
  if (!Number.isFinite(value)) return cineFps;
  return Math.min(60, Math.max(1, Math.round(value)));
}

function applyCineFps() {
  const input = document.getElementById('cineFpsInput');
  cineFps = readCineFps();
  if (input) input.value = String(cineFps);
  if (cinePlaying) {
    stopCine();
    toggleCine();
  }
}

function mouseToolName(toolKey) {
  switch (toolKey) {
    case 'zoom': return ZoomTool.toolName;
    case 'wwwc': return WindowLevelTool.toolName;
    case 'cross': return CrosshairsTool.toolName;
    case 'distance': return LengthTool.toolName;
    case 'angle': return AngleTool.toolName;
    default: return PanTool.toolName;
  }
}

function setActiveMouseTool(toolKey) {
  const next = toolKey || 'pan';
  activeMouseTool = next;
  document.querySelectorAll('#toolbar [data-tool]').forEach((btn) => {
    btn.classList.toggle('active', btn.getAttribute('data-tool') === next);
  });
  const toolGroup2D = ToolGroupManager.getToolGroup(TOOL_GROUP_2D);
  if (!toolGroup2D) return;

  const primaryTools = [
    PanTool.toolName,
    ZoomTool.toolName,
    WindowLevelTool.toolName,
    CrosshairsTool.toolName,
    LengthTool.toolName,
    AngleTool.toolName,
  ];
  const selected = mouseToolName(next);
  primaryTools.forEach((name) => {
    if (name === selected) return;
    try {
      if (name === CrosshairsTool.toolName) toolGroup2D.setToolDisabled(name);
      else toolGroup2D.setToolPassive(name);
    } catch { /* ignore */ }
  });

  crosshairsEnabled = next === 'cross';
  try {
    toolGroup2D.setToolActive(selected, {
      bindings: [{ mouseButton: ToolsEnums.MouseBindings.Primary }],
    });
  } catch (error) {
    console.warn('切换工具失败:', error);
  }

  if (next !== 'zoom') {
    try {
      toolGroup2D.setToolActive(ZoomTool.toolName, {
        bindings: [{ mouseButton: ToolsEnums.MouseBindings.Secondary }],
      });
    } catch { /* ignore */ }
  }
  if (next !== 'pan') {
    try {
      toolGroup2D.setToolActive(PanTool.toolName, {
        bindings: [{ mouseButton: ToolsEnums.MouseBindings.Auxiliary }],
      });
    } catch { /* ignore */ }
  }

  if (next === 'cross') {
    const instance = toolGroup2D.getToolInstance(CrosshairsTool.toolName);
    if (instance) {
      setTimeout(() => {
        instance.computeToolCenter?.();
        safeRenderViewports(MPR_VIEWPORT_IDS);
      }, 80);
    }
  }
  safeRenderViewports(MPR_VIEWPORT_IDS);
}

function syncPresetButtons(presetName) {
  document.querySelectorAll('.preset-btn').forEach((btn) => {
    btn.classList.toggle('on', btn.dataset.preset === presetName);
  });
  const windowPreset = document.getElementById('windowPreset');
  if (windowPreset && presetName) windowPreset.value = presetName;
}

function applyStudyMetaFromSeries(series) {
  const first = series?.[0] || {};
  currentSliceInfos = series.map((info, index) => ({
    instanceNumber: info.instanceNumber || (index + 1),
    sopUID: info.sopUID || '',
    positionValue: info.positionValue,
  }));
  currentStudyMeta = {
    patientName: first.patientName || '',
    patientSex: first.patientSex || '',
    patientAge: first.patientAge || '',
    modality: first.modality || '',
    studyDate: first.studyDate || '',
    studyDescription: first.studyDescription || '',
    seriesDescription: first.seriesDescription || '',
    protocolName: first.protocolName || '',
    accessionNumber: first.accessionNumber || '',
    seriesNumber: first.seriesNumber || '',
    sliceThickness: first.sliceThickness || '',
    rows: first.rows || '',
    columns: first.columns || '',
    imageOrientation: first.imageOrientation || '',
  };
  currentDicomTags = first.tags || [];
  updatePatientChip();
  renderSliceList(0);
  renderTagList(document.getElementById('tagFilter')?.value || '');
}

function setLayoutButtonsForPlanar(planar) {
  document.querySelectorAll('[data-medclaw-layout="mpr"], [data-medclaw-layout="four"]').forEach((button) => {
    button.hidden = !!planar;
  });
}

function applyGridLayout(layout) {
  const grid = document.getElementById('viewportGrid');
  if (grid) grid.setAttribute('data-layout', layout);
  document.querySelectorAll('[data-medclaw-layout]').forEach((button) => {
    button.classList.toggle('active', button.getAttribute('data-medclaw-layout') === layout);
  });
  scheduleMaskOverlay();
}

function normalizeViewerLayout(layout) {
  let next = layout === 'mpr' || layout === 'four' || layout === '3d' ? layout : 'single';
  if (next === '3d') next = 'four';
  return next;
}

function layoutFeatureName(layout) {
  if (layout === 'mpr') return 'MPR';
  if (layout === 'four' || layout === '3d') return '3D';
  return '单层图';
}

async function applyViewerLayout(layout) {
  const previous = currentViewerLayout
    || document.getElementById('viewportGrid')?.getAttribute('data-layout')
    || 'single';
  const next = normalizeViewerLayout(layout);
  if (!useGpuRendering || document.body?.dataset.stackFallback || document.body?.dataset.planarOnly) {
    if (next !== 'single') {
      setStatus(!useGpuRendering
        ? '正在使用 CPU 切片浏览。MPR 和 3D 需要 WebGL2，请检查硬件加速或显卡驱动。'
        : '当前影像仅支持单层显示', 'error');
      applyGridLayout('single');
      currentViewerLayout = 'single';
      return 'single';
    }
  }

  const token = ++layoutSwitchToken;

  try {
    if (next === 'single') {
      applyGridLayout('single');
      currentViewerLayout = next;
      if (document.body?.dataset.planarOnly && currentVolume) {
        applyAcquisitionViewIfPlanar(currentVolume, sourceImageCount());
      }
      scheduleFitViewport();
      return next;
    }

    if (!hasData) {
      throw new Error('影像尚未加载完成，请稍后再试');
    }

    setStatus(next === 'mpr' ? '正在加载 MPR 三视图...' : '正在加载 MPR 与 3D...');
    await ensureMprVolumes();
    if (token !== layoutSwitchToken) return currentViewerLayout;
    applyGridLayout(next);
    currentViewerLayout = next;
    await waitAnimationFrames(1);
    if (token !== layoutSwitchToken) return currentViewerLayout;
    resizeEngineIfNeeded();
    safeRenderViewports(MPR_VIEWPORT_IDS);

    if (next === 'four') {
      try {
        await waitForElementSize('viewport-3d');
        if (token !== layoutSwitchToken) return currentViewerLayout;
        await ensureVolume3DOnDemand();
      } catch (error3d) {
        if (token !== layoutSwitchToken) return currentViewerLayout;
        const reason = error3d?.message || String(error3d);
        const mprOk = !!(
          renderingEngine?.getViewport?.(VIEWPORT_IDS.SAGITTAL)
          && renderingEngine?.getViewport?.(VIEWPORT_IDS.CORONAL)
        );
        if (mprOk) {
          applyGridLayout('mpr');
          currentViewerLayout = 'mpr';
          setStatus(`3D 加载失败：${reason}。已切回三视图布局。`, 'error');
          scheduleFitViewport();
          return 'mpr';
        }
        applyGridLayout('single');
        currentViewerLayout = 'single';
        setStatus(
          `MPR/3D 加载失败：${reason}。已退回单层图。请更新显卡驱动后完全退出再打开客户端。`,
          'error'
        );
        return 'single';
      }
    }

    if (token !== layoutSwitchToken) return currentViewerLayout;
    setStatus(next === 'mpr' ? 'MPR 三视图已就绪' : 'MPR + 3D 已就绪', 'success');
    scheduleFitViewport();
    scheduleMaskOverlay();
    syncMaskSurfaces();
    return next;
  } catch (error) {
    if (token !== layoutSwitchToken) return currentViewerLayout;
    if (isWebGlRenderError(error) && pendingStackImageIds.length) {
      await restoreCpuStack(error);
      return 'single';
    }
    console.warn('切换布局失败:', error);
    applyGridLayout(previous);
    currentViewerLayout = previous;
    const reason = error?.message || String(error);
    setStatus(`${layoutFeatureName(next)} 加载失败：${reason}`, 'error');
    return previous;
  }
}

function setViewerLayout(layout) {
  // 布局会重建视口元素，切完补挂一次工具绑定自愈
  Promise.resolve().then(() => installToolBindingSelfHeal());
  applyViewerLayout(layout);
  return normalizeViewerLayout(layout);
}

// ============================================================
// 全屏显示
// ------------------------------------------------------------
// 页面先把自己的顶栏 / 左栏（原图 + Mask）/ 右栏（DICOM Tags）收起来，
// 再通过 MEDCLAW_MEDVIEW 消息让宿主把应用窗口切到全屏并隐藏对话列。
// 退出全屏（按钮 / Esc）走同一条链路。
// ============================================================
const VIEWER_FULLSCREEN_CLASS = 'medclaw-fullscreen';

function isViewerFullscreen() {
  return document.body?.classList?.contains(VIEWER_FULLSCREEN_CLASS) === true;
}

function updateFullscreenButton(on) {
  const button = btnFullscreen || document.getElementById('btnFullscreen');
  if (!button) return;
  button.classList.toggle('active', on);
  button.title = on ? '退出全屏 (Esc)' : '全屏显示';
  const tip = button.querySelector('.tip');
  if (tip) tip.textContent = on ? '退出全屏' : '全屏显示';
  const enter = button.querySelector('.fs-enter');
  const exit = button.querySelector('.fs-exit');
  if (enter) enter.style.display = on ? 'none' : '';
  if (exit) exit.style.display = on ? '' : 'none';
}

function setViewerFullscreen(on, options = {}) {
  const next = !!on;
  if (!document.body) return next;
  if (isViewerFullscreen() === next) {
    updateFullscreenButton(next);
    return next;
  }
  document.body.classList.toggle(VIEWER_FULLSCREEN_CLASS, next);
  updateFullscreenButton(next);
  if (!options.silent) {
    try {
      console.log('MEDCLAW_MEDVIEW:' + JSON.stringify({ type: 'fullscreen', on: next }));
    } catch {
      /* ignore */
    }
  }
  scheduleFitViewport();
  scheduleMaskOverlay();
  return next;
}

function toggleViewerFullscreen() {
  return setViewerFullscreen(!isViewerFullscreen());
}

function waitAnimationFrames(count = 2) {
  return new Promise((resolve) => {
    const step = () => {
      count -= 1;
      if (count <= 0) resolve();
      else requestAnimationFrame(step);
    };
    requestAnimationFrame(step);
  });
}

async function ensureMprVolumes() {
  if (mprVolumesReady && currentVolume && currentVolumeId
      && renderingEngine?.getViewport?.(VIEWPORT_IDS.SAGITTAL)
      && renderingEngine?.getViewport?.(VIEWPORT_IDS.CORONAL)) {
    return;
  }
  if (!hasData || !renderingEngine) {
    throw new Error('还没有可显示的影像，无法重建 MPR');
  }
  const axial = renderingEngine.getViewport(VIEWPORT_IDS.AXIAL);
  const stackIndex = isStackViewport(axial) ? (axial.getCurrentImageIdIndex?.() ?? 0) : 0;
  if (isStackViewport(axial) || !currentVolume) {
    const imageIds = pendingStackImageIds.length
      ? pendingStackImageIds
      : (axial?.getImageIds?.() || []);
    if (imageIds.length < 2) {
      throw new Error('当前只有一层影像，无法重建 MPR');
    }
    setStatus('正在重建 MPR...');
    const localVolumeReady = !!(currentVolume && currentVolumeId
      && String(currentVolumeId).startsWith('localVolume:'));
    if (!currentVolume) {
      try {
        const volumeId = `${VOLUME_ID_PREFIX}_${Date.now()}`;
        currentVolumeId = volumeId;
        currentVolume = await volumeLoader.createAndCacheVolume(volumeId, { imageIds });
        currentVolume.autoRenderOnLoad = false;
      } catch (error) {
        throw new Error(`体数据创建失败：${error?.message || error}`);
      }
    } else if (localVolumeReady && currentVolume.loadStatus) {
      currentVolume.loadStatus.loaded = true;
    }
    if (volumeIsPlanar(currentVolume, imageIds.length)) {
      setLayoutButtonsForPlanar(true);
      document.body.dataset.planarOnly = '1';
      applyGridLayout('single');
      currentViewerLayout = 'single';
      throw new Error('当前序列缺少三维层厚信息，无法重建 MPR');
    }
    enableOrthographicAxial();
    enableSecondaryMprViewports();
    await waitAnimationFrames(1);
    try {
      await setVolumesForViewports(
        renderingEngine,
        volumeInputsFor(currentVolumeId),
        [VIEWPORT_IDS.AXIAL, VIEWPORT_IDS.SAGITTAL, VIEWPORT_IDS.CORONAL]
      );
    } catch (error) {
      throw new Error(`MPR 视口挂载失败：${error?.message || error}`);
    }
    if (!String(currentVolumeId || '').startsWith('localVolume:')) {
      stopVolumeWatch = watchVolumeLoadProgress(currentVolume, imageIds.length, dataLoadToken);
      if (!currentVolume.loadStatus?.loaded && !currentVolume.loadStatus?.loading) {
        currentVolume.load();
      }
    } else if (currentVolume.loadStatus) {
      currentVolume.loadStatus.loaded = true;
      currentVolume.loadStatus.loading = false;
    }
    mprVolumesReady = true;
    createToolGroups(true);
    applyPresetToVolumeViewports(activePreset);
    resetVolumeViewportCameras();
    try {
      renderingEngine.getViewport(VIEWPORT_IDS.AXIAL)?.setSliceIndex?.(stackIndex);
    } catch {
      /* ignore */
    }
    safeRenderViewports(MPR_VIEWPORT_IDS);
    bindViewportHudEvents();
    scheduleMaskOverlay();
    return;
  }
  if (!currentVolumeId) {
    throw new Error('尚未准备体数据，无法重建 MPR');
  }
  enableSecondaryMprViewports();
  try {
    axial?.setOrientation?.(Enums.OrientationAxis.AXIAL);
  } catch {
    /* ignore */
  }
  if (!mprVolumesReady) {
    setStatus('正在渲染 MPR...');
    try {
      await setVolumesForViewports(
        renderingEngine,
        volumeInputsFor(currentVolumeId),
        [VIEWPORT_IDS.SAGITTAL, VIEWPORT_IDS.CORONAL]
      );
    } catch (error) {
      throw new Error(`MPR 视口挂载失败：${error?.message || error}`);
    }
    mprVolumesReady = true;
  }
  applyPresetToVolumeViewports(activePreset);
  [VIEWPORT_IDS.SAGITTAL, VIEWPORT_IDS.CORONAL].forEach((viewportId) => {
    try {
      renderingEngine.getViewport(viewportId)?.resetCamera?.({
        resetPan: true,
        resetZoom: true,
        resetToCenter: true,
        resetRotation: true,
      });
    } catch {
      /* ignore */
    }
  });
  createToolGroups(true);
  safeRenderViewports(MPR_VIEWPORT_IDS);
  bindViewportHudEvents();
  scheduleMaskOverlay();
}

function viewportElementSizeOk(elementId) {
  const el = document.getElementById(elementId);
  return !!(el && el.clientWidth > 8 && el.clientHeight > 8);
}

async function waitForElementSize(elementId, frames = 30) {
  for (let i = 0; i < frames; i += 1) {
    if (viewportElementSizeOk(elementId)) return true;
    await waitAnimationFrames(1);
  }
  return viewportElementSizeOk(elementId);
}

function isLocalNpyVolume() {
  return String(currentVolumeId || '').startsWith('localVolume:');
}

function applyAbdomenOverlayVolumeTf(actor) {
  if (!actor?.getProperty) return false;
  const property = actor.getProperty();
  const color = property.getRGBTransferFunction?.(0);
  const opacity = property.getScalarOpacity?.(0);
  if (!color || !opacity) return false;
  color.removeAllPoints();
  opacity.removeAllPoints();
  // RADAR overlay HU is clipped to [-300, 400]. CT-AAA2 is for full-range
  // CT and leaves this volume fully transparent.
  color.addRGBPoint(-300, 0.02, 0.02, 0.03);
  color.addRGBPoint(-80, 0.45, 0.28, 0.22);
  color.addRGBPoint(40, 0.92, 0.78, 0.62);
  color.addRGBPoint(180, 0.98, 0.93, 0.88);
  color.addRGBPoint(400, 1, 1, 1);
  opacity.addPoint(-300, 0);
  opacity.addPoint(-80, 0);
  opacity.addPoint(-20, 0.05);
  opacity.addPoint(40, 0.28);
  opacity.addPoint(120, 0.55);
  opacity.addPoint(400, 0.85);
  property.setShade(true);
  property.setAmbient?.(0.3);
  property.setDiffuse?.(0.7);
  property.setSpecular?.(0.2);
  property.setInterpolationTypeToLinear?.();
  property.modified?.();
  return true;
}

async function ensureVolume3DOnDemand() {
  if (!hasData || !renderingEngine) {
    throw new Error('还没有可显示的影像，无法加载 3D');
  }
  if (!currentVolumeId || !currentVolume) {
    throw new Error('尚未重建体数据，无法加载 3D');
  }
  if (!useGpuRendering) throw new Error('当前使用 CPU，3D 需要 WebGL2 硬件加速');
  volume3DEnabled = true;
  if (volume3dReady && renderingEngine.getViewport?.(VIEWPORT_IDS.D3)
      && viewportElementSizeOk('viewport-3d')) {
    setVolume3DPendingUi(false, '3D 渲染');
    try {
      renderingEngine.getViewport(VIEWPORT_IDS.D3)?.resetCamera?.();
    } catch {
      /* ignore */
    }
    syncMaskSurfaces();
    safeRenderViewports([VIEWPORT_IDS.D3]);
    return;
  }
  setStatus('正在渲染 3D...');
  const ok = await setupVolume3DViewport(currentVolumeId, currentVolume, dataLoadToken);
  if (!ok || !volume3DEnabled) {
    throw new Error('3D 体渲染初始化失败，请检查显卡或改用三视图 MPR');
  }
  setup3DToolGroup();
  setVolume3DPendingUi(false, '3D 渲染');
  volume3dReady = true;
  syncMaskSurfaces();
}

function setStatus(message, type = 'info') {
  const text = String(message || '');
  const showPanel = type === 'error'
    || /加载|解析|进度|失败|超时|正在/.test(text);

  if (!hasData && statusLeft) {
    statusLeft.textContent = text;
  }

  if (diagnosticMessage) {
    diagnosticMessage.textContent = text;
  }

  if (diagnosticPanel) {
    diagnosticPanel.classList.remove('error', 'success', 'hidden');
    if (!showPanel) {
      diagnosticPanel.classList.add('hidden');
    } else {
      if (type === 'error' || type === 'success') {
        diagnosticPanel.classList.add(type);
      }
      if (type === 'success') {
        setTimeout(() => diagnosticPanel.classList.add('hidden'), 1600);
      }
    }
  }

  emit('status', { message, type });
}

function trackListener(target, eventName, handler, options) {
  if (!target) return;
  target.addEventListener(eventName, handler, options);
  domCleanups.push(() => target.removeEventListener(eventName, handler, options));
}

// ============================================================
// GPU / WebGL 能力探测（轻薄本厚层 CT 体渲染保护）
// ============================================================
function probeMax3DTextureSize() {
  // Do not create/lose a throwaway WebGL2 context. Qt WebEngine often has
  // a quota of one context; probing here is why Mol* works and DICOM 3D does not.
  return 0;
}

function detectGpuProfile(webGlProbe = null) {
  const capabilities = getRenderingCapabilities();
  const renderer = webGlProbe?.renderer || capabilities.renderer || 'unknown';
  const maxTextureSize = capabilities.maxTextureSize || 0;
  // 仅在已确认能建上下文时再探测 3D 纹理，避免白白占用配额
  const max3DTextureSize =
    webGlProbe?.ok === false ? 0 : probeMax3DTextureSize();
  const deviceMemory = navigator.deviceMemory || 0;
  const cores = navigator.hardwareConcurrency || 4;
  const reasons = [];
  const probedContexts = webGlProbe?.maxContexts ?? 0;

  const noWebGl = webGlProbe ? !webGlProbe.ok : capabilities.webgl === false;
  const isSoftware = !!capabilities.softwareRasterizer;
  const isIntegratedLike = LOW_END_GPU_PATTERN.test(renderer);
  const lowMemory = deviceMemory > 0 && deviceMemory <= 8;
  const lowCores = cores <= 4;
  const smallTexture = maxTextureSize > 0 && maxTextureSize < 8192;
  const small3D = max3DTextureSize > 0 && max3DTextureSize < 2048;
  const fewContexts = probedContexts > 0 && probedContexts < 2;

  if (noWebGl) reasons.push('webgl-unavailable');
  if (isSoftware) reasons.push('software-rasterizer');
  if (isIntegratedLike) reasons.push('integrated-or-mobile-gpu');
  if (lowMemory) reasons.push(`deviceMemory=${deviceMemory}GB`);
  if (lowCores) reasons.push(`cores=${cores}`);
  if (smallTexture) reasons.push(`maxTexture=${maxTextureSize}`);
  if (small3D) reasons.push(`max3DTexture=${max3DTextureSize}`);
  if (fewContexts) reasons.push(`webglContexts=${probedContexts}`);

  let tier = 'high';
  // 分级放宽：核显/轻薄本走 medium（仍会做 3D，只是质量更低），
  // 仅无 WebGL / 纯软件光栅才 low。其它电脑 MPR 已能出图时不应被误判为「不能 3D」。
  if (noWebGl || isSoftware) {
    tier = 'low';
  } else if (
    isIntegratedLike ||
    lowMemory ||
    lowCores ||
    smallTexture ||
    small3D ||
    fewContexts ||
    (!capabilities.webgl2 && isIntegratedLike)
  ) {
    tier = 'medium';
  }

  // quality: setVolumeRenderingQuality 入参；数值越大采样越密、越吃 GPU。
  // sampleDistanceMultiplier: Cornerstone volumeRendering 配置，越大越省性能。
  // webGlContextCount: 尽量 2 个，把 3D 和 MPR 分到不同上下文，避免 3D 拖黑三视图。
  const profileByTier = {
    high: { quality: 2, sampleDistanceMultiplier: 1, webGlContextCount: 1 },
    medium: { quality: 1, sampleDistanceMultiplier: 1.75, webGlContextCount: 1 },
    low: { quality: 0.4, sampleDistanceMultiplier: 2.5, webGlContextCount: 1 },
  };
  const preset = profileByTier[tier];
  let webGlContextCount = preset.webGlContextCount;
  if (probedContexts > 0) {
    webGlContextCount = Math.max(1, Math.min(webGlContextCount, probedContexts));
  } else {
    // 探测失败时仍请求 2 个（high/medium），创建失败由引擎/补丁兜底
    webGlContextCount = Math.max(1, webGlContextCount);
  }

  return {
    tier,
    quality: preset.quality,
    sampleDistanceMultiplier: preset.sampleDistanceMultiplier,
    webGlContextCount,
    preferSizeOverAccuracy: tier !== 'high' || !capabilities.floatLinear,
    renderer,
    maxTextureSize,
    max3DTextureSize,
    deviceMemory,
    reasons,
    capabilities: {
      ...capabilities,
      // 以实测为准，避免 cornerstone 探针说有 WebGL、真正创建时却失败
      webgl: noWebGl ? false : capabilities.webgl !== false,
      webgl2: webGlProbe?.webgl2 ?? capabilities.webgl2,
      renderer,
    },
    webGlOk: !noWebGl,
  };
}

function estimateVolumeVoxels(volume) {
  const dims = volume?.dimensions;
  if (!Array.isArray(dims) || dims.length < 3) return 0;
  return dims[0] * dims[1] * dims[2];
}

/**
 * 厚层体数据在弱 GPU 上更容易卡顿 / context lost。
 * 策略：**只要 GPU/WebGL 可用就尝试 3D**（用户明确要求不允许无故跳过）；
 * 仅通过降低采样质量 / 独立 WebGL 上下文隔离风险；真正失败才 disable + 恢复 MPR。
 *
 * quality 越小越省：0.25 ≈ 很糊但能转，1 = 默认档，2 = 高清。
 * 体素约数参考：512×512×150≈39M，×300≈79M，×400≈105M。
 */
function resolveVolume3DStrategy(volume) {
  const voxels = estimateVolumeVoxels(volume);
  const heavy = voxels >= 40_000_000;
  const veryHeavy = voxels >= 70_000_000;
  const extreme = voxels >= 100_000_000;

  let quality = gpuProfile.quality;
  let note = '';

  // Capability probes may differ from the retained renderer. Attempt the
  // actual WebGL2 canvas on explicit 3D requests and report its error.

  if (gpuProfile.tier === 'low') {
    if (extreme) quality = Math.min(quality, 0.18);
    else if (veryHeavy) quality = Math.min(quality, 0.22);
    else if (heavy) quality = Math.min(quality, 0.28);
    else quality = Math.min(quality, 0.35);
    note = '已用省显存模式显示 3D（采样已降低）';
  } else if (gpuProfile.tier === 'medium') {
    if (extreme) quality = Math.min(quality, 0.28);
    else if (veryHeavy) quality = Math.min(quality, 0.35);
    else if (heavy) quality = Math.min(quality, 0.45);
    else quality = Math.min(quality, 0.7);
    note = '已用均衡模式显示 3D';
  } else {
    // high：大体数据略降，避免 300+ 层卡成幻灯片
    if (extreme) quality = Math.min(quality, 0.85);
    else if (veryHeavy) quality = Math.min(quality, 1.1);
    if (quality < gpuProfile.quality - 0.05) {
      note = '大体数据已略降 3D 采样质量';
    }
  }

  return { enable3D: true, quality, voxels, note };
}

/** 读取体数据标量范围，用于自动窗宽窗位（分割标签/归一化 NIfTI 不能用 CT 软组织窗）。 */
function getVolumeScalarRange(volume = currentVolume) {
  try {
    const fromManager = volume?.voxelManager?.getRange?.();
    if (Array.isArray(fromManager) && fromManager.length >= 2) {
      const min = Number(fromManager[0]);
      const max = Number(fromManager[1]);
      if (Number.isFinite(min) && Number.isFinite(max) && max >= min) {
        return { min, max };
      }
    }
  } catch {
    /* ignore */
  }
  try {
    const imageData = volume?.imageData;
    const range = imageData?.getPointData?.()?.getScalars?.()?.getRange?.();
    if (Array.isArray(range) && range.length >= 2) {
      const min = Number(range[0]);
      const max = Number(range[1]);
      if (Number.isFinite(min) && Number.isFinite(max) && max >= min) {
        return { min, max };
      }
    }
  } catch {
    /* ignore */
  }
  return null;
}

/**
 * 体数据标量分位数（抽样估算）。MR/DWI 的 p99 可能远高于组织强度
 * （例如配准后的 b0：中位数 ~136、p99 ~2000），拿 min..max 当窗宽会把
 * 整幅图压成灰色，所以非 CT 数据的初始窗用 P2~P98。
 */
function estimateVolumePercentiles(volume = currentVolume, sampleCount = 20000) {
  const dims = Array.from(volume?.dimensions || []);
  if (dims.length < 3) return null;
  const total = dims[0] * dims[1] * dims[2];
  if (!(total > 0)) return null;
  const vm = volume?.voxelManager;
  const values = [];
  try {
    if (vm?.getAtIndex) {
      const stride = Math.max(1, Math.floor(total / sampleCount));
      for (let i = 0; i < total; i += stride) {
        const value = Number(vm.getAtIndex(i));
        // 0 通常是配准/重建后的背景填充，会把 P2 拉到 0、让 3D 默认外观
        // 把背景噪声也画出来；分位数只统计非 0 体素。
        if (Number.isFinite(value) && value !== 0) values.push(value);
      }
    } else {
      const data = volume?.getScalarData?.();
      if (!data?.length) return null;
      const stride = Math.max(1, Math.floor(data.length / sampleCount));
      for (let i = 0; i < data.length; i += stride) {
        const value = Number(data[i]);
        if (Number.isFinite(value) && value !== 0) values.push(value);
      }
    }
  } catch (error) {
    console.warn('估算体数据分位数失败:', error);
    return null;
  }
  if (values.length < 32) return null;
  values.sort((a, b) => a - b);
  const pick = (q) => values[
    Math.min(values.length - 1, Math.max(0, Math.round(q * (values.length - 1))))
  ];
  return {
    p02: pick(0.02),
    p50: pick(0.5),
    p70: pick(0.7),
    p85: pick(0.85),
    p90: pick(0.9),
    p95: pick(0.95),
    p98: pick(0.98),
  };
}

/**
 * CT HU 用预设窗；分割掩膜 / 小动态范围数据自动拉满全范围，避免「有十字线但全黑」。
 * 非 CT（MR/DWI/PET/NIfTI）用 P2~P98 稳健窗：CT 的 soft/lung/bone 窗套到 MR 上会
 * 出现大片灰底、脑组织过曝（2026-12-15 配准 b0 就是 W400/C40 导致的灰块）。
 */
function resolveVoiRange(presetName, volume = currentVolume) {
  const preset = PRESETS[presetName] || PRESETS.soft;
  const scalar = getVolumeScalarRange(volume);
  if (!scalar) {
    return { voiRange: getPresetVoiRange(preset), mode: 'preset', label: preset.label };
  }

  const { min, max } = scalar;
  const span = max - min;
  const modality = String(currentStudyMeta?.modality || '').toUpperCase();
  // 典型 CT：DICOM 模态是 CT，或含空气（负 HU）
  const looksLikeCT = modality === 'CT' || min <= -200 || (min < -20 && max >= 800);
  if (looksLikeCT) {
    return { voiRange: getPresetVoiRange(preset), mode: 'preset', label: preset.label };
  }

  const pct = estimateVolumePercentiles(volume);
  if (pct && Number.isFinite(pct.p02) && Number.isFinite(pct.p98) && pct.p98 > pct.p02) {
    return {
      voiRange: { lower: pct.p02, upper: pct.p98 },
      mode: 'auto',
      label: '自动窗 (P2~P98)',
      scalar,
    };
  }

  const pad = span > 0 ? span * 0.02 : 0.5;
  return {
    voiRange: {
      lower: min - pad,
      upper: max + pad + (span === 0 ? 1 : 0),
    },
    mode: 'auto',
    label: `自动窗 (${min.toFixed(0)}~${max.toFixed(0)})`,
    scalar,
  };
}

function isWebGlRenderError(error) {
  const text = `${error?.message || error || ''} ${error?.stack || ''}`.toLowerCase();
  return (
    text.includes('setcontext') ||
    text.includes('getcontext') ||
    text.includes('webgl') ||
    text.includes('context lost') ||
    text.includes('opengl') ||
    text.includes('cannot create proxy') ||
    text.includes('non-object as target') ||
    text.includes('cannot read properties of null') ||
    text.includes('cannot read property') ||
    text.includes('null is not an object')
  );
}

/** 把 VTK 长堆栈收成用户可读的一句话，避免诊断面板被堆栈刷屏。 */
function summarizeRenderError(reason) {
  const raw = typeof reason === 'string' ? reason : reason?.message || String(reason || '');
  const firstLine = raw.split('\n')[0].trim();
  if (/cannot create proxy|non-object as target/i.test(firstLine)) {
    return 'WebGL 上下文创建失败（请开启浏览器硬件加速，或关闭其它占用 GPU 的标签页后刷新）';
  }
  if (/setContext|getContext|OpenGL|WebGL|context/i.test(firstLine)) {
    return 'WebGL/VTK 体渲染上下文异常（显存可能不足）';
  }
  if (firstLine.length > 120) {
    return `${firstLine.slice(0, 117)}...`;
  }
  return firstLine || '未知渲染错误';
}

function formatInitFailure(error) {
  const msg = error?.message || String(error || '未知错误');
  if (/cannot create proxy|non-object as target|webgl/i.test(msg)) {
    return (
      '初始化失败: GPU/WebGL 不可用。请检查：' +
      '① 浏览器设置中开启「使用硬件加速」；' +
      '② 使用 Chrome / Edge 最新版；' +
      '③ 关闭其它占显存的标签页或 3D 应用后刷新；' +
      '④ 远程桌面/虚拟机可能无可用 GPU。' +
      `（详情: ${summarizeRenderError(msg)}）`
    );
  }
  return `初始化失败: ${msg}`;
}

// 渲染引擎没建起来时，别把内部实现细节直接甩给用户（「轴向视口不存在」看着
// 像程序 bug）。真正原因基本都是这个进程里 WebGL 已经不可用。
function renderingEngineMissingMessage() {
  return (
    '显卡 WebGL 不可用（上下文已丢失），无法创建渲染视口。' +
    '请完全退出客户端后重新打开；若反复出现请更新显卡驱动或关闭其它占用 GPU 的程序。'
  );
}

const MPR_VIEWPORT_IDS = [VIEWPORT_IDS.AXIAL, VIEWPORT_IDS.SAGITTAL, VIEWPORT_IDS.CORONAL];

function setVolume3DPendingUi(pending, labelText) {
  const container = document.getElementById('container-3d');
  const label = container?.querySelector?.('.viewport-label');
  const el = document.getElementById('viewport-3d');
  if (container) {
    container.classList.toggle('volume3d-pending', !!pending);
    container.classList.toggle('volume3d-ready', !pending && !!labelText && !/不可用|跳过|待/.test(labelText));
  }
  if (label && labelText) {
    label.textContent = labelText;
  }
  // 清空 DOM 里残留 canvas，避免上一次 MPR/半截 3D 帧残留成「2D 图」
  if (pending && el) {
    el.querySelectorAll('canvas').forEach((canvas) => {
      try {
        const ctx2d = canvas.getContext?.('2d');
        if (ctx2d) {
          ctx2d.setTransform(1, 0, 0, 1, 0, 0);
          ctx2d.fillStyle = '#0a0a12';
          ctx2d.fillRect(0, 0, canvas.width, canvas.height);
        }
      } catch {
        /* webgl canvas */
      }
    });
  }
}

function removeViewportVolumeActors(viewport) {
  if (!viewport) return;
  try {
    const actorUIDs = Array.from(viewport.getActors?.() || [])
      .map((entry) => entry?.uid)
      .filter(Boolean);
    if (actorUIDs.length && typeof viewport.removeVolumeActors === 'function') {
      viewport.removeVolumeActors(actorUIDs, false);
    } else if (typeof viewport.removeAllActors === 'function') {
      viewport.removeAllActors();
    } else if (actorUIDs.length && typeof viewport.removeActors === 'function') {
      viewport.removeActors(actorUIDs);
    }
  } catch (error) {
    console.warn('移除 viewport actors 失败:', error);
  }
}

/** 完全卸掉 3D 视口（每次重新导入前调用，避免第二次 setVolumes 卡在旧状态）。 */
function tearDownVolume3DViewport() {
  clearTimeout(autoVolumeTfTimer);
  autoVolumeTfTimer = 0;
  volumePointerDown = false;
  if (volume3DStillTimer) {
    clearTimeout(volume3DStillTimer);
    volume3DStillTimer = 0;
  }
  volume3DQualityState = { still: false };
  volume3DInteractiveQuality = null;
  try {
    if (ToolGroupManager.getToolGroup(TOOL_GROUP_3D)) {
      ToolGroupManager.destroyToolGroup(TOOL_GROUP_3D);
    }
  } catch (error) {
    console.warn('销毁 3D 工具组失败:', error);
  }

  try {
    const viewport3D = renderingEngine?.getViewport?.(VIEWPORT_IDS.D3);
    if (viewport3D) {
      removeViewportVolumeActors(viewport3D);
      try {
        renderingEngine.disableElement(VIEWPORT_IDS.D3);
      } catch (error) {
        console.warn('disableElement 3D 失败:', error);
      }
    }
  } catch (error) {
    console.warn('拆除 3D 视口失败:', error);
  }

  setVolume3DPendingUi(true, '3D 渲染（待加载）');
}

/**
 * 新导入前清理：取消异步 3D、拆 3D 视口、去掉旧 volume 缓存。
 * @returns {number} 本次 load token
 */
function beginDataLoad() {
  displayLayers.reset();
  referenceTransform = null;
  compareEntries = [];
  refreshSeriesStrip();
  layoutSwitchToken += 1;
  dataLoadToken += 1;
  const token = dataLoadToken;

  if (typeof stopVolumeWatch === 'function') {
    try {
      stopVolumeWatch();
    } catch {
      /* ignore */
    }
    stopVolumeWatch = null;
  }

  destroyToolGroups();
  tearDownVolume3DViewport();
  mprVolumesReady = false;
  volume3dReady = false;
  pendingStackImageIds = [];
  currentViewerLayout = 'single';
  applyGridLayout('single');
  hideSingleImageSkipMessage();
  setLayoutButtonsForPlanar(false);
  if (document.body?.dataset) delete document.body.dataset.planarOnly;

  // MPR 先卸掉旧 actor，避免与新 volume 叠在一起
  for (const viewportId of MPR_VIEWPORT_IDS) {
    try {
      removeViewportVolumeActors(renderingEngine?.getViewport?.(viewportId));
    } catch {
      /* ignore */
    }
  }

  if (currentNiftiObjectUrl) {
    URL.revokeObjectURL(currentNiftiObjectUrl);
    currentNiftiObjectUrl = null;
  }
  const previousVolumeId = currentVolumeId;
  invalidateMaskSurfaces();
  resetMaskVolumeDim();
  currentVolume = null;
  currentVolumeId = null;
  lastVoiRange = null;
  hasData = false;
  volume3DEnabled = useGpuRendering && gpuProfile.capabilities?.webgl !== false;
  activeVolumeOpacityShift = 0;

  if (previousVolumeId) {
    try {
      cache.removeVolumeLoadObject(previousVolumeId);
    } catch (error) {
      console.warn('移除旧 volume 缓存失败:', previousVolumeId, error);
    }
  }

  return token;
}

function isLoadTokenCurrent(token) {
  return token === dataLoadToken;
}

function filterRenderableViewportIds(viewportIds) {
  if (!viewportIds?.length) {
    return volume3DEnabled
      ? [...MPR_VIEWPORT_IDS, VIEWPORT_IDS.D3]
      : [...MPR_VIEWPORT_IDS];
  }
  if (volume3DEnabled) return viewportIds;
  return viewportIds.filter((id) => id !== VIEWPORT_IDS.D3);
}

/**
 * 关闭 3D：必须拆掉 volume actor，否则 VTK volumePass 会在每次 render 继续抛 setContext。
 * 只改 flag 不够——共享 WebGL 会被 3D 反复拖垮，MPR 也会黑屏。
 * @param {string} reason
 * @param {{ soft?: boolean, recoverMpr?: boolean }} [options]
 *   soft=true 策略性跳过；recoverMpr 默认在非 soft 时尝试恢复三视图
 */
function disableVolume3D(reason, options = {}) {
  const soft = !!options.soft;
  const recoverMpr = options.recoverMpr !== undefined ? !!options.recoverMpr : !soft;
  const alreadyOff = !volume3DEnabled;
  volume3DEnabled = false;

  const shortReason = soft
    ? String(reason || '已跳过 3D')
    : summarizeRenderError(reason);
  console.warn('3D 体渲染已禁用:', reason);

  try {
    if (ToolGroupManager.getToolGroup(TOOL_GROUP_3D)) {
      ToolGroupManager.destroyToolGroup(TOOL_GROUP_3D);
    }
  } catch (error) {
    console.warn('销毁 3D 工具组失败:', error);
  }

  try {
    tearDownVolume3DViewport();
  } catch (error) {
    console.warn('拆除 3D volume actor 失败:', error);
  }

  setVolume3DPendingUi(
    false,
    soft ? '3D 渲染（已跳过）' : '3D 渲染（不可用）'
  );

  if (recoverMpr && hasData && (currentVolumeId || pendingStackImageIds.length)) {
    // 异步恢复，避免在 render 异常栈里同步重建
    queueMicrotask(() => {
      recoverMprRendering(shortReason).catch((err) => {
        console.error('MPR 恢复失败:', err);
      });
    });
  }

  if (!alreadyOff) {
    setStatus(
      soft
        ? `${shortReason}`
        : `3D 渲染不可用（${shortReason}）。正在尽量恢复轴/冠/矢三视图…`,
      soft ? 'success' : 'error'
    );
  }
}

/**
 * 3D 把共享 WebGL 打挂后，重绑 volume + 自动窗 + 强制 MPR 重绘。
 * 简单路径失败则重建仅含 MPR 的渲染引擎。
 */
async function recoverMprRendering(reason = '') {
  if (!hasData) return false;
  if (!useGpuRendering || !currentVolumeId || !currentVolume) return restoreCpuStack(reason);
  console.warn('恢复 MPR 渲染…', reason);

  const rebindAndDraw = async () => {
    if (typeof currentVolume.invalidate === 'function') {
      currentVolume.invalidate();
    } else {
      currentVolume.modified?.();
    }
    await setVolumesForViewports(
      renderingEngine,
      volumeInputsFor(currentVolumeId),
      mprVolumesReady ? [...MPR_VIEWPORT_IDS] : [VIEWPORT_IDS.AXIAL]
    );
    applyPresetToVolumeViewports(activePreset);
    resetVolumeViewportCameras();
    renderingEngine.renderViewports([...MPR_VIEWPORT_IDS]);
  };

  try {
    await rebindAndDraw();
    setStatus(
      `三视图已恢复${reason ? `（3D: ${reason}）` : ''}。可滚动滚轮切层，右键缩放。`,
      'success'
    );
    return true;
  } catch (error) {
    console.warn('MPR 简单恢复失败，重建渲染引擎:', error);
  }

  try {
    const keepCrosshairs = crosshairsEnabled;
    destroyToolGroups();
    destroyRenderingEngineQuietly();

    renderingEngine = new RenderingEngine(RENDERING_ENGINE_ID);
    enableMprViewports(Enums.RenderBackends.GPU);
    await rebindAndDraw();
    const camerasReady = await waitForMprCameras(2000);
    createToolGroups(keepCrosshairs && camerasReady);
    setStatus(
      `三视图已通过重建恢复${reason ? `（3D 已关闭: ${reason}）` : ''}。`,
      'success'
    );
    return true;
  } catch (error) {
    console.error('MPR 重建恢复失败:', error);
    return restoreCpuStack(error);
  }
}

/**
 * @param {string[]} [viewportIds]
 * @param {{ onWebGlError?: 'disable3d' | 'throw' | 'ignore' }} [options]
 *   - disable3d（默认）：WebGL 错误时拆除 3D
 *   - throw：把错误抛给调用方（用于 3D 降质重试）
 *   - ignore：只返回 false
 */
function safeRenderViewports(viewportIds, options = {}) {
  if (!renderingEngine) return false;
  const onWebGlError = options.onWebGlError || 'disable3d';
  const ids = filterRenderableViewportIds(viewportIds);
  if (!ids.length) return true;

  try {
    renderingEngine.renderViewports(ids);
    return true;
  } catch (error) {
    console.error('渲染失败:', error);
    if (isWebGlRenderError(error)) {
      if (onWebGlError === 'throw') {
        throw error;
      }
      if (onWebGlError === 'disable3d') {
        disableVolume3D(error.message || 'WebGL 上下文异常');
        // 再试一次仅 MPR，避免 3D 拖垮整页
        try {
          renderingEngine.renderViewports(MPR_VIEWPORT_IDS);
        } catch (mprError) {
          console.error('MPR 渲染也失败:', mprError);
        }
      }
    }
    return false;
  }
}

/**
 * 仅在体数据加载完成后再挂 3D。半截 volume + VTK volumePass 极易在核显上
 * 触发 setContext(null)，并连累共享 WebGL 上下文导致 MPR 全黑。
 * 失败时先用更低 quality 重试一次，仍失败才关闭 3D。
 */
async function setupVolume3DViewport(volumeId, volume, token = dataLoadToken) {
  if (!volume3DEnabled || !isLoadTokenCurrent(token)) return false;

  const strategy = resolveVolume3DStrategy(volume);
  if (!strategy.enable3D) {
    // 仅无 GPU 时才会走到这里
    disableVolume3D(strategy.note || '当前环境无法进行 3D 体渲染', {
      soft: true,
      recoverMpr: false,
    });
    return false;
  }

  setVolume3DPendingUi(true, '3D 渲染（准备中…）');

  // 等 MPR 先稳定一帧，再挂 3D，减少与纹理上传抢同一上下文
  await new Promise((resolve) => requestAnimationFrame(() => requestAnimationFrame(resolve)));
  if (!isLoadTokenCurrent(token) || !volume3DEnabled) return false;
  safeRenderViewports(MPR_VIEWPORT_IDS, { onWebGlError: 'ignore' });

  // 每次都卸掉重建，避免第二次导入复用半死不活的 VOLUME_3D 状态
  tearDownVolume3DViewport();
  if (!ensureVolume3DViewport()) {
    disableVolume3D('无法创建 3D 视口', { soft: false, recoverMpr: true });
    return false;
  }
  if (!isLoadTokenCurrent(token)) return false;

  const viewport3D = renderingEngine.getViewport(VIEWPORT_IDS.D3);
  if (!viewport3D) return false;

  // 多档质量：从策略值一路降到很省，绝不「还没试就跳过」
  const qualityAttempts = [
    strategy.quality,
    Math.min(strategy.quality, 0.45),
    Math.min(strategy.quality, 0.3),
    0.2,
    0.12,
  ].filter((q, i, arr) => q > 0 && arr.indexOf(q) === i);

  let lastError = null;
  let volumeMounted = false;
  for (let i = 0; i < qualityAttempts.length; i += 1) {
    if (!volume3DEnabled || !isLoadTokenCurrent(token)) return false;
    const quality = qualityAttempts[i];
    const isLast = i === qualityAttempts.length - 1;
    try {
      // suppressEvents=true：先不要中间帧渲染。默认 volume 未设 TF 时会像一张 2D 灰阶图。
      if (!volumeMounted) {
        await viewport3D.setVolumes([{ volumeId }], false, true);
        volumeMounted = true;
        if (!isLoadTokenCurrent(token)) return false;
      }
      const actorAfterMount = getPrimaryVolumeActor(viewport3D);
      if (actorAfterMount) {
        setVolumeRenderingQuality(actorAfterMount, quality);
        if (isLocalNpyVolume())
          applyAbdomenOverlayVolumeTf(actorAfterMount);
      }
      // 先设体绘制预设/不透明度，再统一 render，避免「先 2D 后 3D」闪一下
      ensureDefaultVolumeRenderingPreset();
      await applyVolumeRenderingPreset(activeVolumeRenderingPreset, false, quality, {
        softRender: !isLast,
        skipRender: true,
        volumeId,
      });
      if (!isLoadTokenCurrent(token)) return false;

      try {
        // 标准患者视角（正前略偏上、头朝上）+ fit，和 Slicer 默认 3D 视图一致
        if (!applyStandardVolume3DCamera(viewport3D)) viewport3D.resetCamera?.();
      } catch {
        /* ignore */
      }

      // On the normal path present the final TF and sampling in the first frame.
      // Keep the reduced samples on retries and for very large/slow volumes.
      const startStill = i === 0 && gpuProfile.tier !== 'low' && strategy.voxels < 70000000;
      if (startStill) setVolumeRenderingQuality(actorAfterMount, stillVolumeQuality(), { still: true });
      const rendered = safeRenderViewports([VIEWPORT_IDS.D3], {
        onWebGlError: isLast ? 'disable3d' : 'throw',
      });
      if (!volume3DEnabled || !isLoadTokenCurrent(token)) return false;
      if (!rendered && isLast) {
        throw lastError || new Error('3D 渲染未成功');
      }
      // 确认 MPR 没被连带打挂
      try {
        renderingEngine.renderViewports([...MPR_VIEWPORT_IDS]);
      } catch (mprError) {
        console.warn('3D 成功后 MPR 异常，优先恢复三视图:', mprError);
        disableVolume3D(mprError?.message || '3D 影响了三视图');
        return false;
      }
      setVolume3DPendingUi(false, '3D 渲染');
      syncMaskSurfaces();
      volume3DInteractiveQuality = quality;
      volume3DQualityState.still = startStill;
      bindVolume3DQualityEvents(viewport3D);
      applyVolume3DBackground();
      if (!startStill && i === 0) scheduleVolume3DStillRefine(240);
      const msg =
        i === 0
          ? strategy.note
          : `3D 已以降级质量显示（quality=${quality}）`;
      if (msg) setStatus(msg, 'success');
      else setStatus('3D 体渲染已就绪', 'success');
      return true;
    } catch (error) {
      lastError = error;
      console.warn(`3D 初始化失败 (quality=${quality})，尝试更低质量:`, error);
      // 上下文已丢失则无需再试更低质量
      if (/context lost/i.test(String(error?.message || error || ''))) {
        break;
      }
    }
  }

  if (!isLoadTokenCurrent(token)) return false;
  console.warn('3D 视图设置失败，三视图继续可用:', lastError);
  disableVolume3D(lastError?.message || '3D 初始化失败');
  return false;
}

// ============================================================
// DICOM 辅助函数
// ============================================================

/** 读取文件为 ArrayBuffer */
function readFileAsArrayBuffer(file, timeoutMs = 1000) {
  return new Promise((resolve, reject) => {
    const reader = new FileReader();
    let timerId = setTimeout(() => {
      reader.abort();
      reject(new Error(`读取文件超时: ${file.name}`));
    }, timeoutMs);
    const finish = (callback) => (event) => {
      clearTimeout(timerId);
      callback(event);
    };
    reader.onload = finish(() => resolve(reader.result));
    reader.onerror = finish(reject);
    reader.onabort = finish(() => reject(new Error(`读取文件中止: ${file.name}`)));
    reader.readAsArrayBuffer(file);
  });
}

/** 获取 DICOM tag 值（字符串或数字） */
function getTagValue(dataset, tag, defaultValue = undefined) {
  try {
    const value = dataset.string(tag);
    return value !== undefined && value !== null ? value : defaultValue;
  } catch {
    try {
      return dataset.floatString(tag) ?? defaultValue;
    } catch {
      return defaultValue;
    }
  }
}

function withTimeout(promise, timeoutMs, message) {
  let timerId;
  const timeoutPromise = new Promise((_, reject) => {
    timerId = setTimeout(() => reject(new Error(message)), timeoutMs);
  });

  return Promise.race([promise, timeoutPromise]).finally(() => {
    clearTimeout(timerId);
  });
}

function correctedNiftiImageLoader(imageId) {
  const loadObject = cornerstoneNiftiImageLoader(imageId);
  const promise = loadObject.promise.then((image) => {
    const niftiMetadata = metaData.get('niftiHeader', imageId);
    const header = niftiMetadata?.header || niftiMetadata;
    const slope = !header?.scl_slope || Number.isNaN(header.scl_slope) ? 1 : header.scl_slope;
    const intercept = !header?.scl_inter || Number.isNaN(header.scl_inter) ? 0 : header.scl_inter;

    // nifti-volume-loader 5.6.x misses slope-only and intercept-only scaling.
    const upstreamAppliedScaling = slope !== 1 && intercept !== 0;
    currentNiftiScaling = {
      slope,
      intercept,
      corrected: !upstreamAppliedScaling && (slope !== 1 || intercept !== 0),
    };
    if (!image.__niftiScalingCorrected && !upstreamAppliedScaling && (slope !== 1 || intercept !== 0)) {
      const scalarData = image.voxelManager.getScalarData();
      let min = Infinity;
      let max = -Infinity;
      for (let index = 0; index < scalarData.length; index += 1) {
        const value = scalarData[index] * slope + intercept;
        scalarData[index] = value;
        if (value < min) min = value;
        if (value > max) max = value;
      }
      image.minPixelValue = min;
      image.maxPixelValue = max;
      image.__niftiScalingCorrected = true;
    }

    return image;
  });

  return { ...loadObject, promise };
}

// ============================================================
// 初始化 Cornerstone
// ============================================================
async function initCornerstone() {
  // 以本页实测能力为准，不要乐观假设有 GPU：同一个渲染进程里只要有一个页面
  // 丢过 WebGL 上下文，Chromium 之后对 getContext('webgl2') 直接返回 null。
  // 若这里仍按 GPU 初始化，new RenderingEngine/enableElement 会在 vtk 内部
  // 对 null 上下文调 blendFuncSeparate，抛 TypeError，整页只剩「初始化失败」。
  gpuProfile = detectGpuProfile();
  const gpuAvailable = !!gpuProfile.capabilities?.webgl2;
  // Use one shared GPU context for MPR and volume rendering.
  useGpuRendering = gpuAvailable;
  volume3DEnabled = gpuAvailable;
  gpuProfile.webGlContextCount = 1;
  const planarBackend = useGpuRendering
    ? Enums.RenderBackends.GPU
    : Enums.RenderBackends.CPU;

  // 1. 初始化 cornerstone core
  // preferSizeOverAccuracy: 核显/弱 GPU 优先用更小的纹理格式，降低 3D 显存峰值。
  // webGlContextCount: 默认 7 对轻薄本过重；按档位 + 实测收缩，避免 Proxy(null)。
  csInit({
    rendering: {
      useCPURendering: !useGpuRendering,
      useGenericViewport: false,
      preferSizeOverAccuracy: gpuProfile.preferSizeOverAccuracy,
      strictZSpacingForVolumeViewport: true,
      // Zero creates an empty pool and makes the first GPU viewport fail.
      // CPU engine construction does not allocate this pool.
      webGlContextCount: 1,
      planar: {
        renderBackend: planarBackend,
      },
      volumeRendering: {
        sampleDistanceMultiplier: gpuProfile.sampleDistanceMultiplier,
      },
    },
  });

  // Run only AFTER init: this setter marks core initialized and would otherwise
  // silently skip our configuration (including the context count).
  // 没有 WebGL 的页面必须保持 CPU 模式，否则第一次建视口就会因 null 上下文抛错。
  setUseCPURendering(!useGpuRendering, false);

  // 2. 初始化 cornerstone tools
  csToolsInit();

  // 3. 交给 dicom-image-loader 官方 init 注册 imageLoader、metadata provider 和 worker。
  //    local File 对象仍然走 legacy metadata provider，避免 createVolume 时等不到 metadata。
  const hw = navigator.hardwareConcurrency || 4;
  cornerstoneDICOMImageLoader.init({
    useLegacyMetadataProvider: true,
    // 轻薄本上过多 worker 会与 GPU 解码/上传抢内存
    maxWebWorkers: Math.min(gpuProfile.tier === 'high' ? 8 : 4, Math.max(1, Math.floor(hw / 3))),
  });

  // The NIfTI package supplies an image loader; core still owns volume creation.
  niftiInit({
    beforeSend: (_xhr, headers) => headers,
  });
  imageLoader.registerImageLoader('nifti', correctedNiftiImageLoader);
  const loadCachedLocalImage = (imageId) => {
    const cached = cache.getImage(imageId);
    if (!cached) {
      return {
        promise: Promise.reject(new Error(`No cached local image for ${imageId}`)),
      };
    }
    return { promise: Promise.resolve(cached) };
  };
  imageLoader.registerImageLoader('localVolume', loadCachedLocalImage);

  // 4. 注册 volume loader
  volumeLoader.registerVolumeLoader(
    'cornerstoneStreamingImageVolume',
    cornerstoneStreamingImageVolumeLoader
  );

  // 5. WebGL context lost：厚层 CT 在核显上最常见的失败路径
  eventTarget.addEventListener(Enums.Events.WEBGL_CONTEXT_LOST, () => {
    // 上下文一丢，这块 GPU 在本页就不能再用了（同进程后续页面也会拿不到
    // WebGL）。MPR 恢复直接走 CPU，别再用 GPU 重建把上下文再弄丢一次。
    if (!useGpuRendering) return;
    switchToCpuRendering('WebGL 上下文丢失');
    disableVolume3D('WebGL 上下文丢失（显存可能不足）');
  });

  console.log('Cornerstone3D 初始化完成（含 Web Worker + legacy metadata）');
  console.log('GPU 渲染档位:', {
    tier: gpuProfile.tier,
    useGpuRendering,
    quality: gpuProfile.quality,
    sampleDistanceMultiplier: gpuProfile.sampleDistanceMultiplier,
    preferSizeOverAccuracy: gpuProfile.preferSizeOverAccuracy,
    webGlContextCount: gpuProfile.webGlContextCount,
    renderer: gpuProfile.renderer,
    maxTextureSize: gpuProfile.maxTextureSize,
    max3DTextureSize: gpuProfile.max3DTextureSize,
    reasons: gpuProfile.reasons,
  });
}

// ============================================================
// 创建渲染引擎 & 视图
// ============================================================
function destroyRenderingEngineQuietly() {
  disposeMaskSurfaces();
  try {
    renderingEngine?.destroy?.();
  } catch {
    /* ignore */
  }
  // constructor 里若 ensureContextPool 抛错，赋值可能未完成，但 cache 里已有半成品
  try {
    const orphan = getRenderingEngine(RENDERING_ENGINE_ID);
    orphan?.destroy?.();
  } catch {
    /* ignore */
  }
  renderingEngine = null;
}

function switchToCpuRendering(reason) {
  if (!useGpuRendering) return false;
  console.warn('GPU/WebGL 不可用，改用 CPU 切片浏览:', reason);
  useGpuRendering = false;
  volume3DEnabled = false;
  try {
    setUseCPURendering(true, false);
  } catch {
    /* ignore */
  }
  return true;
}

function enableOrthographicViewport(viewportId, elementId, orientation, backend) {
  const element = document.getElementById(elementId);
  if (!element || !renderingEngine) {
    throw new Error(`视口 ${elementId} 不存在`);
  }
  if (renderingEngine.getViewport?.(viewportId)) return;
  const options = {
    viewportId,
    type: Enums.ViewportType.ORTHOGRAPHIC,
    element,
    defaultOptions: {
      orientation,
      renderBackend: backend,
      background: [0, 0, 0],
    },
  };
  renderingEngine.enableElement(options);
}

function enableAxialViewport(backend) {
  enableOrthographicViewport(
    VIEWPORT_IDS.AXIAL,
    'viewport-axial',
    Enums.OrientationAxis.AXIAL,
    backend
  );
}

// Cornerstone's default CPU LUT indexes by integer value. Fractional voxel
// intensities must be mapped directly, without allocating a range-sized LUT.
function renderCpuScalarSlice(enabled) {
  const { image, canvas, viewport, renderingTools } = enabled;
  const { width, height } = image;
  const buf = renderingTools.scalarCanvas || document.createElement('canvas');
  renderingTools.scalarCanvas = buf;
  if (buf.width !== width || buf.height !== height) {
    buf.width = width;
    buf.height = height;
  }
  const ctx = buf.getContext('2d');
  let rgba = renderingTools.scalarPixels;
  if (!rgba || rgba.width !== width || rgba.height !== height) {
    rgba = ctx.createImageData(width, height);
    renderingTools.scalarPixels = rgba;
  }
  const raw = image.getPixelData();
  const { windowWidth, windowCenter } = viewport.voi;
  // Cornerstone adds 1 and 0.5 when converting a VOI range to width/center.
  const gain = 255 / Math.max(1e-6, windowWidth - 1);
  for (let i = 0; i < raw.length; i++) {
    const gray = (raw[i] - windowCenter + 0.5) * gain + 127.5;
    const p = i * 4;
    rgba.data[p] = rgba.data[p + 1] = rgba.data[p + 2] = viewport.invert ? 255 - gray : gray;
    rgba.data[p + 3] = 255;
  }
  ctx.putImageData(rgba, 0, 0);
  const out = canvas.getContext('2d');
  out.resetTransform();
  out.fillStyle = '#000';
  out.fillRect(0, 0, canvas.width, canvas.height);
  out.setTransform(...enabled.transform.getMatrix());
  out.drawImage(buf, 0, 0);
  out.resetTransform();
}

async function restoreCpuStack(reason) {
  const token = dataLoadToken;
  const ids = pendingStackImageIds.slice();
  if (!ids.length) throw new Error('缺少原始切片');
  const old = getAxialViewport();
  const index = hasData && old ? currentSliceIndex(old) : Math.floor(ids.length / 2);
  const range = lastVoiRange || (currentVolume && resolveVoiRange(activePreset, currentVolume).voiRange);
  destroyToolGroups();
  switchToCpuRendering(reason);
  destroyRenderingEngineQuietly();
  mprVolumesReady = false;
  volume3dReady = false;
  renderingEngine = new RenderingEngine(RENDERING_ENGINE_ID);
  currentViewerLayout = 'single';
  applyGridLayout('single');
  // StackViewport's CPU loader requires VOI metadata on every cached slice.
  for (const id of ids) {
    const image = cache.getImage(id);
    if (image && /^(nifti|localVolume):/.test(id)) {
      // NIfTI values are already scaled by correctedNiftiImageLoader.
      image.slope = 1;
      image.intercept = 0;
      if (image.getPixelData() instanceof Float32Array || image.maxPixelValue - Math.min(0, image.minPixelValue) > 65535) {
        // Prevent StackViewport from replacing the volume's shared float
        // buffer with a per-slice Uint16 rescale before our render callback.
        image.preScale = { scaled: true, scalingParameters: { rescaleSlope: 1, rescaleIntercept: 0 } };
        image.render = renderCpuScalarSlice;
      }
    }
    if (image && range && (image.windowWidth == null || image.windowCenter == null)) {
      image.windowWidth = range.upper - range.lower;
      image.windowCenter = (range.upper + range.lower) / 2;
    }
  }
  await displayStackOnAxial(ids, { index, voiRange: range });
  if (!isLoadTokenCurrent(token)) return false;
  if (hasData) {
    createToolGroups(false);
    bindViewportHudEvents();
    refreshHud();
  }
  setStatus('正在使用 CPU 切片浏览，MPR 和 3D 需要 WebGL2。', 'success');
  return true;
}

function enableSecondaryMprViewports() {
  if (!renderingEngine) {
    throw new Error('渲染引擎未初始化，无法创建 MPR 视口');
  }
  enableOrthographicViewport(
    VIEWPORT_IDS.SAGITTAL,
    'viewport-sagittal',
    Enums.OrientationAxis.SAGITTAL,
    useGpuRendering ? Enums.RenderBackends.GPU : Enums.RenderBackends.CPU
  );
  enableOrthographicViewport(
    VIEWPORT_IDS.CORONAL,
    'viewport-coronal',
    Enums.OrientationAxis.CORONAL,
    useGpuRendering ? Enums.RenderBackends.GPU : Enums.RenderBackends.CPU
  );
}

function enableMprViewports(backend) {
  enableAxialViewport(backend);
  enableSecondaryMprViewports();
}

function ensureVolume3DViewport() {
  if (!volume3DEnabled || !renderingEngine) return false;
  if (renderingEngine.getViewport?.(VIEWPORT_IDS.D3)) return true;
  const d3El = document.getElementById('viewport-3d');
  if (!d3El) return false;

  try {
    // Validate the actual offscreen window used for 3D. Its canvas/context is
    // retained for rendering, so this does not allocate a disposable probe.
    const offscreen = renderingEngine.getOffscreenMultiRenderWindow(VIEWPORT_IDS.AXIAL);
    const gl = offscreen?.getOpenGLRenderWindow?.().get3DContext();
    if (!gl || gl.isContextLost()) throw new Error('WebGL2 上下文不可用或已丢失');
    gpuProfile.max3DTextureSize = gl.getParameter(gl.MAX_3D_TEXTURE_SIZE);
    if (gpuProfile.max3DTextureSize && currentVolume?.dimensions?.some(n => n > gpuProfile.max3DTextureSize)) {
      throw new Error('体数据超过显卡的 3D 纹理上限 ' + gpuProfile.max3DTextureSize);
    }
    renderingEngine.enableElement({
      viewportId: VIEWPORT_IDS.D3,
      type: Enums.ViewportType.VOLUME_3D,
      element: d3El,
      defaultOptions: {
        renderBackend: Enums.RenderBackends.GPU,
        background: [0.1, 0.1, 0.15],
      },
    });
    const label = d3El.parentElement?.querySelector?.('.viewport-label');
    if (label) label.textContent = '3D 渲染';
    // 清屏 alpha=0，让 #viewport-3d 的 CSS 渐变背景透出来（vtk.js 没有渐变背景）
    applyVolume3DBackground();
    return true;
  } catch (error) {
    console.warn('按需创建 3D 视口失败:', error);
    throw new Error(`创建 3D 视口失败：${error?.message || String(error)}`);
  }
}

function createViewports() {
  const d3El = document.getElementById('viewport-3d');
  const backend = useGpuRendering ? Enums.RenderBackends.GPU : Enums.RenderBackends.CPU;
  try {
    setUseCPURendering(!useGpuRendering, false);
  } catch {
    /* ignore */
  }
  const axialOptions = {
    viewportId: VIEWPORT_IDS.AXIAL,
    type: Enums.ViewportType.STACK,
    element: document.getElementById('viewport-axial'),
    defaultOptions: { renderBackend: backend, background: [0, 0, 0] },
  };
  try {
    renderingEngine = new RenderingEngine(RENDERING_ENGINE_ID);
    renderingEngine.enableElement(axialOptions);
  } catch (error) {
    // 这一页拿不到 WebGL（常见于同进程别的页面刚把上下文弄丢）时退回 CPU
    // 单层渲染，不能让 main() 整个失败——否则后续加载只剩「轴向视口不存在」。
    if (backend !== Enums.RenderBackends.GPU || !switchToCpuRendering(error)) throw error;
    destroyRenderingEngineQuietly();
    renderingEngine = new RenderingEngine(RENDERING_ENGINE_ID);
    axialOptions.defaultOptions.renderBackend = Enums.RenderBackends.CPU;
    renderingEngine.enableElement(axialOptions);
    setVolume3DPendingUi(false, '3D 渲染（无 WebGL，不可用）');
  }
  if (d3El) {
    const label = d3El.parentElement?.querySelector?.('.viewport-label');
    if (label) label.textContent = '3D 渲染（点击后加载）';
  }
  // 告诉 vtk-webgl-patch：正式视口已经起来了，别再给探测用的小 canvas 开
  // WebGL（见文件顶部 installTinyCanvasWebGlGuard 的说明）。
  window.__cs3dHasLiveViewport = true;
  console.log('视图创建完成', {
    useGpuRendering,
    volume3DEnabled,
    backend,
  });
  bindViewportHudEvents();
}

// ============================================================
// 创建工具组
// ============================================================
function destroyToolGroups() {
  [TOOL_GROUP_2D, TOOL_GROUP_3D].forEach((toolGroupId) => {
    const toolGroup = ToolGroupManager.getToolGroup(toolGroupId);
    if (!toolGroup) return;

    // ToolGroupManager.destroyToolGroup only removes the group from its store.
    // CrosshairsTool owns DOM volume listeners that must be released first.
    if (toolGroupId === TOOL_GROUP_2D && toolGroup.getToolInstance(CrosshairsTool.toolName)) {
      toolGroup.setToolDisabled(CrosshairsTool.toolName);
    }
    ToolGroupManager.destroyToolGroup(toolGroupId);
  });
}

// WindowLevelTool also calls render() on every viewport sharing a volume,
// including 3D. Our VOI listener already schedules the other slices and the
// debounced Auto TF. Keep Cornerstone's range math (including scaled PET).
class SliceWindowLevelTool extends WindowLevelTool {
  mouseDragCallback(event) {
    const { element, deltaPoints } = event.detail;
    if (displayLayers.drag(deltaPoints.canvas,element.clientHeight)) return;
    const viewport = renderingEngine?.getViewports().find(v => v.element === element);
    const volumeId = viewport?.getVolumeId?.();
    if (!volumeId || !volume3dReady || !MPR_VIEWPORT_IDS.includes(viewport.id)) {
      return super.mouseDragCallback(event);
    }
    const props = viewport.getProperties();
    const descriptor = csUtilities.getScalingDescriptor(viewport, volumeId);
    const args = {
      viewport, volumeId, deltaPointsCanvas: deltaPoints.canvas,
      lower: props.voiRange.lower, upper: props.voiRange.upper,
    };
    const voiRange = descriptor?.modality === 'PT' && descriptor.isPreScaled
      ? this.getPTScaledNewRange({ ...args, isPreScaled: true, clientHeight: element.clientHeight })
      : this.getNewRange({ ...args, voiLutFunction: props.VOILUTFunction });
    if (voiRange.lower >= voiRange.upper) return;
    viewport.setProperties({ voiRange });
    viewport.render();
  }
}

function createToolGroups(enableCrosshairs = crosshairsEnabled) {
  const existingToolGroup2D = ToolGroupManager.getToolGroup(TOOL_GROUP_2D);
  if (existingToolGroup2D) {
    if (existingToolGroup2D.getToolInstance(CrosshairsTool.toolName)) {
      existingToolGroup2D.setToolDisabled(CrosshairsTool.toolName);
    }
    ToolGroupManager.destroyToolGroup(TOOL_GROUP_2D);
  }

  // === 关键：先全局注册工具类，才能在 toolGroup 里 addTool ===
  if (!toolsRegistered) {
    addTool(StackScrollTool);
    addTool(CrosshairsTool);
    addTool(SliceWindowLevelTool);
    addTool(ZoomTool);
    addTool(PanTool);
    addTool(TrackballRotateTool);
    addTool(LengthTool);
    addTool(AngleTool);
    toolsRegistered = true;
  }

  // --- 2D 工具组（先只绑已创建的视口；MPR 点开后再补冠/矢）---
  const toolGroup2D = ToolGroupManager.createToolGroup(TOOL_GROUP_2D);
  [VIEWPORT_IDS.AXIAL, VIEWPORT_IDS.SAGITTAL, VIEWPORT_IDS.CORONAL].forEach((viewportId) => {
    if (renderingEngine?.getViewport?.(viewportId)) {
      toolGroup2D.addViewport(viewportId, RENDERING_ENGINE_ID);
    }
  });

  // 添加工具（Crosshairs 的配置在 addTool 时传入）
  toolGroup2D.addTool(StackScrollTool.toolName);
  toolGroup2D.addTool(CrosshairsTool.toolName, {
    getReferenceLineColor: (viewportId) => {
      switch (viewportId) {
        case VIEWPORT_IDS.AXIAL:    return 'rgb(255, 80, 80)';
        case VIEWPORT_IDS.SAGITTAL: return 'rgb(80, 255, 80)';
        case VIEWPORT_IDS.CORONAL:  return 'rgb(80, 128, 255)';
        default:                    return 'rgb(200, 200, 200)';
      }
    },
    getReferenceLineControllable: () => true,
    getReferenceLineDraggableRotatable: () => true,
    getReferenceLineSlabThicknessControlsOn: () => false,
    // 触屏笔记本的触控会被 matchMedia('(any-pointer:coarse)') 判成移动端，
    // Cornerstone 随即进入 mobile 模式：手柄半径 3→9，而且三个视口所有参考线
    // 的圆圈/矩形手柄常驻显示。桌面端要悬停才显示细手柄，这里强制关掉。
    mobile: { enabled: false },
  });
  toolGroup2D.addTool(WindowLevelTool.toolName);
  // Generic resetViewState emits CAMERA_RESET synchronously. Crosshairs'
  // reset listener calls resetCrosshairs again, so guard the full reset pass.
  const crosshairs = toolGroup2D.getToolInstance(CrosshairsTool.toolName);
  const resetCrosshairs = crosshairs.resetCrosshairs.bind(crosshairs);
  let resettingCrosshairs = false;
  crosshairs.resetCrosshairs = (...args) => {
    if (resettingCrosshairs) return;
    resettingCrosshairs = true;
    try { return resetCrosshairs(...args); }
    finally { resettingCrosshairs = false; }
  };
  toolGroup2D.addTool(ZoomTool.toolName);
  toolGroup2D.addTool(PanTool.toolName);
  toolGroup2D.addTool(LengthTool.toolName);
  toolGroup2D.addTool(AngleTool.toolName);

  toolGroup2D.setToolActive(StackScrollTool.toolName, {
    bindings: [{ mouseButton: ToolsEnums.MouseBindings.Wheel }],
  });

  toolGroup2D.setToolPassive(WindowLevelTool.toolName);
  toolGroup2D.setToolPassive(LengthTool.toolName);
  toolGroup2D.setToolPassive(AngleTool.toolName);
  if (!enableCrosshairs) {
    toolGroup2D.setToolDisabled(CrosshairsTool.toolName);
  }

  setActiveMouseTool(enableCrosshairs && activeMouseTool === 'cross' ? 'cross' : (activeMouseTool || 'wwwc'));

  // --- 3D 工具组（延后到体数据加载完成后再创建，避免 TrackballRotateTool 在
  //     3D viewport 还没有 actor 时被 mousedown 触发）---
  // 3D 工具组在 loadDicomData 完成后由 setup3DToolGroup() 创建

  installToolBindingSelfHeal();
  console.log('2D 工具组创建完成');
}

// ------------------------------------------------------------
// 工具绑定自愈（2026-11-18 实测：切到「输入文件」再切回阅片台，工具绑定会丢，
// 表现为视口里拖不动，但工具按钮仍是蓝底）。按下时检一次，必要时按当前工具重绑。
// ------------------------------------------------------------
const toolHealElements = new WeakSet();

function toolBindingLost() {
  const toolGroup = ToolGroupManager.getToolGroup(TOOL_GROUP_2D);
  if (!toolGroup || typeof toolGroup.getToolOptions !== 'function') return false;
  const toolName = mouseToolName(activeMouseTool || 'wwwc');
  let options = null;
  try {
    options = toolGroup.getToolOptions(toolName);
  } catch {
    return false;
  }
  if (!options) return true; // 工具组里已经没有这个工具了 → 需要重绑
  const hasPrimary = (options.bindings || []).some(
    (binding) => binding && binding.mouseButton === ToolsEnums.MouseBindings.Primary
  );
  return options.mode !== 'Active' || !hasPrimary;
}

function installToolBindingSelfHeal() {
  const viewports = [
    VIEWPORT_IDS.AXIAL,
    VIEWPORT_IDS.SAGITTAL,
    VIEWPORT_IDS.CORONAL,
    VIEWPORT_IDS.D3,
  ];
  viewports.forEach((viewportId) => {
    const element = renderingEngine?.getViewport?.(viewportId)?.element;
    if (!element || toolHealElements.has(element)) return;
    toolHealElements.add(element);
    element.addEventListener(
      'pointerdown',
      () => {
        if (!toolBindingLost()) return;
        console.warn('工具绑定丢失，按下时自动重绑:', activeMouseTool || 'wwwc');
        try {
          setActiveMouseTool(activeMouseTool || 'wwwc');
        } catch (error) {
          console.warn('工具自动重绑失败:', error);
        }
      },
      true
    );
  });
}

// 3D 工具组 - 在 3D 体数据加载完成后调用
function setup3DToolGroup() {
  // 第二次导入时旧组可能仍在，必须重建并重新 bind 视口
  if (ToolGroupManager.getToolGroup(TOOL_GROUP_3D)) {
    try {
      ToolGroupManager.destroyToolGroup(TOOL_GROUP_3D);
    } catch {
      /* ignore */
    }
  }
  if (!renderingEngine?.getViewport?.(VIEWPORT_IDS.D3)) {
    console.warn('setup3DToolGroup: 3D 视口不存在，跳过');
    return;
  }
  const toolGroup3D = ToolGroupManager.createToolGroup(TOOL_GROUP_3D);
  toolGroup3D.addViewport(VIEWPORT_IDS.D3, RENDERING_ENGINE_ID);

  toolGroup3D.addTool(TrackballRotateTool.toolName);
  toolGroup3D.addTool(ZoomTool.toolName);
  toolGroup3D.addTool(PanTool.toolName);

  toolGroup3D.setToolActive(TrackballRotateTool.toolName, {
    bindings: [{ mouseButton: ToolsEnums.MouseBindings.Primary }],
  });

  toolGroup3D.setToolActive(ZoomTool.toolName, {
    bindings: [{ mouseButton: ToolsEnums.MouseBindings.Secondary }],
  });

  toolGroup3D.setToolActive(PanTool.toolName, {
    bindings: [{ mouseButton: ToolsEnums.MouseBindings.Auxiliary }],
  });

  console.log('3D 工具组创建完成');
}

// ============================================================
// 监听体数据加载进度（通过事件，而不是 callback）
// ============================================================
function watchVolumeLoadProgress(volume, totalFrames, token = dataLoadToken) {
  const volumeId = volume.volumeId;
  let lastProgress = -1;
  let errorCount = 0;
  let complete = false;

  const updateProgress = (processed) => {
    if (!isLoadTokenCurrent(token)) return;
    const progress = Math.max(0, Math.min(100, Math.round((processed / totalFrames) * 100)));
    if (progress !== lastProgress) {
      lastProgress = progress;
      setStatus(`加载进度: ${progress}% (${processed}/${totalFrames})${errorCount ? `，失败 ${errorCount} 张` : ''}`);
    }
  };

  const readProcessedFrames = () => {
    const cachedFrames = volume.cachedFrames || volume.loadStatus?.cachedFrames || [];
    const cachedCount = Array.isArray(cachedFrames)
      ? cachedFrames.filter((value) => value !== undefined && value !== null).length
      : 0;

    return Math.max(
      volume.framesProcessed || 0,
      volume.framesLoaded || 0,
      cachedCount
    );
  };

  const stopWatching = () => {
    complete = true;
    clearInterval(progressTimer);
    eventTarget.removeEventListener(Enums.Events.IMAGE_VOLUME_MODIFIED, handleProgress);
    eventTarget.removeEventListener(Enums.Events.IMAGE_VOLUME_LOADING_COMPLETED, handleComplete);
    eventTarget.removeEventListener(Enums.Events.IMAGE_LOAD_ERROR, handleError);
  };

  const handleProgress = (event) => {
    if (!isLoadTokenCurrent(token)) return;
    if (event.detail?.volumeId !== volumeId) return;
    const processed = Math.max(event.detail?.framesProcessed ?? 0, readProcessedFrames());
    updateProgress(processed);
  };

  const handleComplete = (event) => {
    if (!isLoadTokenCurrent(token)) return;
    if (event.detail?.volumeId !== volumeId) return;
    if (complete) return;
    updateProgress(totalFrames);
    stopWatching();
    if (stopVolumeWatch === stopWatching) {
      stopVolumeWatch = null;
    }

    // A large local series can finish decoding before VTK has uploaded every
    // updated frame. Mark the complete texture dirty once, then render from a
    // stable volume instead of relying on hundreds of incremental renders.
    if (typeof volume.invalidate === 'function') {
      volume.invalidate();
    } else {
      volume.modified?.();
    }
    const voiInfo = applyPresetToVolumeViewports(activePreset);
    resetVolumeViewportCameras();
    scheduleFitViewport();
    const layout = document.getElementById('viewportGrid')?.getAttribute('data-layout');
    if (layout === 'mpr' || layout === 'four' || layout === '3d') {
      safeRenderViewports(MPR_VIEWPORT_IDS);
    } else {
      safeRenderViewports([VIEWPORT_IDS.AXIAL]);
    }

    const scalarRange = volume.voxelManager?.getRange?.();
    console.info('Volume loading completed:', {
      volumeId,
      dimensions: volume.dimensions,
      spacing: volume.spacing,
      scalarRange,
      voiInfo,
      volume3DEnabled,
      gpuTier: gpuProfile.tier,
    });
    const voiHint =
      voiInfo?.mode === 'auto' ? `，窗位 ${voiInfo.label}` : '';
    setStatus(
      `加载完成: ${totalFrames}/${totalFrames}${errorCount ? `，失败 ${errorCount} 张` : ''}${voiHint}`,
      errorCount ? 'error' : 'success'
    );
  };

  const handleError = (event) => {
    if (!isLoadTokenCurrent(token)) return;
    if (event.detail?.volumeId && event.detail.volumeId !== volumeId) return;
    errorCount += 1;
    console.warn('DICOM 图像加载失败:', event.detail);
    updateProgress(readProcessedFrames());
  };

  eventTarget.addEventListener(Enums.Events.IMAGE_VOLUME_MODIFIED, handleProgress);
  eventTarget.addEventListener(Enums.Events.IMAGE_VOLUME_LOADING_COMPLETED, handleComplete);
  eventTarget.addEventListener(Enums.Events.IMAGE_LOAD_ERROR, handleError);

  const progressTimer = setInterval(() => {
    if (complete || !isLoadTokenCurrent(token)) {
      if (!isLoadTokenCurrent(token)) stopWatching();
      return;
    }
    const processed = readProcessedFrames();
    updateProgress(processed);
    if (volume.loadStatus?.loaded || processed >= totalFrames) {
      handleComplete({ detail: { volumeId } });
    }
  }, 500);

  updateProgress(readProcessedFrames());

  // 已满载（常见于本地 NIfTI）时立刻收尾，不必干等 interval
  if (volume.loadStatus?.loaded || readProcessedFrames() >= totalFrames) {
    queueMicrotask(() => handleComplete({ detail: { volumeId } }));
  }

  return stopWatching;
}

// ============================================================
// 加载 DICOM 数据
// ============================================================
async function loadDicomData(sortedSeries) {
  setStatus('正在注册图像...');
  const loadToken = beginDataLoad();

  // 1. 注册所有图像文件到 DICOM loader
  const imageIds = [];
  for (const info of sortedSeries) {
    if (info.imageId) {
      imageIds.push(info.imageId);
    } else {
      imageIds.push(cornerstoneDICOMImageLoader.wadouri.fileManager.add(info.file));
    }
  }

  setStatus(`已注册 ${imageIds.length} 张图像，正在准备元数据...`);

  // 2. Cornerstone needs complete metadata (including PixelRepresentation)
  // before volume creation. Load datasets through its own cache API, in small
  // batches, and drop only slices that cannot be read.
  setStatus('正在准备元数据 (0/' + imageIds.length + ')...');
  const dataSetCacheManager = cornerstoneDICOMImageLoader.wadouri.dataSetCacheManager;
  const validImageIds = [];
  for (let i = 0; i < imageIds.length; i += 1) {
    const imageId = imageIds[i];
    try {
      const uri = imageId.startsWith('wadouri:')
        ? imageId.slice('wadouri:'.length)
        : imageId.substring(imageId.indexOf(':') + 1);
      const loader = imageId.startsWith('dicomfile:')
        ? cornerstoneDICOMImageLoader.wadouri.loadFileRequest
        : undefined;
      const loadPromise = dataSetCacheManager.load(uri, loader, imageId);
      // A timeout cannot cancel FileReader. Consume a later rejection from
      // the underlying request so it does not surface as an uncaught error.
      loadPromise.catch(() => {});
      await withTimeout(loadPromise, 15000, `DICOM 元数据读取超时: ${imageId}`);
      validImageIds.push(imageId);
    } catch (error) {
      console.warn('跳过无法读取的 DICOM:', imageId, error);
    }
    setStatus(`元数据准备 ${i + 1}/${imageIds.length}`);
  }
  if (validImageIds.length === 0) {
    throw new Error('无法读取任何 DICOM 元数据');
  }

  if (!isLoadTokenCurrent(loadToken)) return;

  const expanded = expandDicomImageIds(validImageIds);
  const volumeImageIds = expanded.imageIds;
  if (expanded.sliceInfos.length) {
    currentSliceInfos = expanded.sliceInfos;
  }

  setStatus('正在显示单层图...');
  await displayStackOnAxial(volumeImageIds, { planarOnly: volumeImageIds.length <= 1 });
  if (!isLoadTokenCurrent(loadToken)) return;

  hasData = true;
  applyStudyMetaFromSeries(sortedSeries);
  startLayers(currentStudyMeta.seriesDescription || 'DICOM');
  if (expanded.sliceInfos.length) {
    currentSliceInfos = expanded.sliceInfos;
    renderSliceList(0);
  }
  createToolGroups(false);
  bindViewportHudEvents();
  updatePrimaryViewLabel();
  refreshHud();
  log2DRenderBackends();
  setVolume3DPendingUi(false, volumeImageIds.length <= 1 ? '3D 渲染（单张影像）' : '3D 渲染（点击后加载）');

  if (fileInfo) {
    fileInfo.textContent = `${volumeImageIds.length} 张有效切片`;
    fileInfo.title = '';
    delete fileInfo.dataset.niftiScaling;
  }
  if (volumeImageIds.length <= 1) {
    setStatus('已显示单张影像（无法重建 MPR / 3D）。三维序列请打开整个文件夹。', 'success');
  } else {
    setStatus(`已显示单层图（共 ${volumeImageIds.length} 张），点击 MPR 或 3D 后再重建`, 'success');
  }
}

// ============================================================
// 窗宽窗位
// ============================================================
function absoluteUrl(url) {
  if (url == null || url === '') return '';
  const text = String(url);
  if (/^(https?:|blob:|file:|qrc:)/i.test(text)) {
    try { return new URL(text).href; } catch { return text; }
  }
  try {
    const base = (typeof window !== 'undefined' && window.location && window.location.href)
      || 'http://127.0.0.1/';
    return new URL(text, base).href;
  } catch {
    return text;
  }
}

function isNiftiFile(file) {
  return /\.nii(?:\.gz)?$/i.test(file?.name || file?.url || '');
}

function isNpyFile(file) {
  return /\.npy$/i.test(file?.name || file?.url || '');
}

/** FreeSurfer MGZ（= gzip 压缩的 MGH）。不是 NIfTI，需要先转码，见 mghToNiftiBlob。 */
function isMgzFile(file) {
  return /\.mgz$/i.test(file?.name || file?.url || '');
}

function isVolumeFile(file) {
  return isNiftiFile(file) || isNpyFile(file) || isMgzFile(file);
}

function niftiStem(name) {
  return String(name || '')
    .replace(/\.nii(\.gz)?$/i, '')
    .replace(/\.npy$/i, '')
    .replace(/\.mgz$/i, '');
}

function isNiftiMaskName(name) {
  const stem = niftiStem(name).toLowerCase();
  if (/(?:^|[_-])(?:mask|seg|label|labels|labelmap|pred|prediction)(?:[_-]|$)/.test(stem))
    return true;
  return /器官分割|分割标签|分割mask/.test(String(name || ''));
}

function isNiftiMaskFile(file) {
  if (!file) return false;
  if (file.role === 'mask' || file.kind === 'mask' || file.type === 'mask')
    return true;
  const name = file.name || file.relativePath || file.url || '';
  return isVolumeFile(file) && isNiftiMaskName(name);
}

function splitNiftiFiles(files) {
  const list = Array.from(files || []);
  const masks = list.filter(isNiftiMaskFile);
  const images = list.filter((file) => isVolumeFile(file) && !isNiftiMaskFile(file));
  // 宿主把「原图 + 结果」都标成 mask 时（文件名都命中 *_分割），images 会为空；
  // 不提升的话页面会把第一个 mask 当主图加载，再把它自己拆成上千个器官。
  if (images.length === 0 && masks.length > 0) images.push(masks.shift());
  return {
    images,
    masks,
    nifti: list.filter(isNiftiFile),
    volumes: list.filter(isVolumeFile),
  };
}

function uniqueSorted(values) {
  return Array.from(new Set(values.filter((n) => Number.isFinite(n)))).sort((a, b) => a - b);
}

/**
 * 宿主下发的器官名：window.__medclawLabelNames[file.name 或 file.relativePath][labelId]。
 * 内置 RADAR 表只覆盖 RADAR 的 4/…/… 标签；TotalSegmentator 等其它分割的
 * id→名称必须走宿主（原名被内置表错配成「脑」就是这个原因）。
 */
function hostLabelName(file, label) {
  const table = typeof window !== 'undefined' ? window.__medclawLabelNames : null;
  if (!table || typeof table !== 'object') return '';
  const byName = table[String(file?.name || '')];
  const byPath = table[String(file?.relativePath || '')];
  const perFile = byName || byPath;
  if (!perFile || typeof perFile !== 'object') return '';
  const name = perFile[String(label)] ?? perFile[Number(label)];
  return name ? String(name) : '';
}

function radarOrganName(label) {
  const id = Number(label);
  if (!Number.isFinite(id) || id <= 0) return '';
  return RADAR_ORGAN_NAMES[id] || '';
}

/**
 * 内置 RADAR 表只给 RADAR 自己的掩膜用。以前所有标签图都套它，一个脑肿瘤
 * mask（标签 1/2/3）就被叫成「肾上腺/主动脉/竖脊肌」——部位完全对不上。
 */
function radarOrganNameForFile(file, label) {
  const name = String(file?.name || file?.relativePath || '');
  return /radar|器官分割|器官标签|organ/i.test(name) ? radarOrganName(label) : '';
}

function maskNameFromFile(file, label, labelCount) {
  // 宿主（质控.json）或文件条目自带的标签表最可信
  const table = file?.labels;
  if (table && typeof table === 'object') {
    const name = table[String(label)] ?? table[label];
    return name ? String(name) : `标签 ${label}`;
  }
  const hosted = hostLabelName(file, label);
  if (hosted) return hosted;
  const radar = radarOrganNameForFile(file, label);
  if (radar) return radar;
  const stem = niftiStem(file?.name || file?.relativePath || 'mask').replace(/[_-]+/g, ' ').trim();
  if (!stem) return `标签 ${label}`;
  // 单标签掩膜的文件名本身就是一个结构名；多标签又没表时只报文件 + 编号，不猜器官
  return Number(labelCount) === 1 ? stem : `${stem} 标签 ${label}`;
}

function niftiVoxelId(value) {
  const n = Number(value);
  if (!Number.isFinite(n) || n === 0) return 0;
  const rounded = Math.round(n);
  return rounded === 0 ? 0 : rounded;
}

function summarizeLabelVolume(file, nx, ny, nz, pix, data, spatial = {}) {
  const voxelCount = nx * ny * nz;
  if (!data || voxelCount <= 0 || data.length < voxelCount)
    throw new Error('分割 mask 数据不完整');

  const labels = data.length === voxelCount && data.constructor !== Array
    ? data
    : data.subarray
      ? data.subarray(0, voxelCount)
      : data;
  // 兜底：灰度影像的每个灰度值都不同，先看唯一非零值数量，超过 256 判为非标签图，
  // 否则会被逐值拆成几千个「器官」（宿主侧也改了判定，这是第二道防线）。
  const uniqueIds = new Set();
  for (let index = 0; index < labels.length; index += 1) {
    const value = Number(labels[index]);
    if (!(value > 0) || value > 65535) continue;
    uniqueIds.add(value);
    if (uniqueIds.size > 256) break;
  }
  if (uniqueIds.size > 256) {
    const error = new Error(`该文件有 ${uniqueIds.size}+ 种不同取值，看起来是灰度影像而不是标签图`);
    error.__notLabelmap = true;
    throw error;
  }
  const maxId = 65535;
  const packed = labels.BYTES_PER_ELEMENT === 1
    ? labels
    : new Uint16Array(voxelCount);
  const stats = new Map();
  for (let k = 0; k < nz; k += 1) {
    const slice = k * ny * nx;
    for (let j = 0; j < ny; j += 1) {
      const row = slice + j * nx;
      for (let i = 0; i < nx; i += 1) {
        const id = niftiVoxelId(labels[row + i]);
        if (packed !== labels) packed[row + i] = id > 0 && id <= maxId ? id : 0;
        if (id === 0) continue;
        let item = stats.get(id);
        if (!item) {
          item = {
            count: 0,
            sumI: 0,
            sumJ: 0,
            sumK: 0,
            minI: i,
            minJ: j,
            minK: k,
            maxI: i,
            maxJ: j,
            maxK: k,
          };
          stats.set(id, item);
        }
        item.count += 1;
        item.sumI += i;
        item.sumJ += j;
        item.sumK += k;
        if (i < item.minI) item.minI = i;
        if (j < item.minJ) item.minJ = j;
        if (k < item.minK) item.minK = k;
        if (i > item.maxI) item.maxI = i;
        if (j > item.maxJ) item.maxJ = j;
        if (k > item.maxK) item.maxK = k;
      }
    }
  }

  currentLabelmap = {
    nx,
    ny,
    nz,
    pix,
    spacing: spatial.spacing || pix,
    origin: spatial.origin || currentVolume?.origin || [0, 0, 0],
    direction: spatial.direction || currentVolume?.direction || [1, 0, 0, 0, 1, 0, 0, 0, 1],
    labels: packed,
    source: file?.name || 'mask',
  };
  if (currentVolume?.dimensions)
    resampleLabelmapToVolume(currentVolume);

  const ids = uniqueSorted(Array.from(stats.keys()));
  if (!ids.length) {
    return [];
  }

  return ids.map((label) => {
    const item = stats.get(label);
    const centroid = item.count
      ? [item.sumI / item.count, item.sumJ / item.count, item.sumK / item.count]
      : [];
    const bboxIjk = {
      min: [item.minI, item.minJ, item.minK],
      max: [item.maxI, item.maxJ, item.maxK],
    };
    const bboxMm = {
      min: [item.minI * pix[0], item.minJ * pix[1], item.minK * pix[2]],
      max: [item.maxI * pix[0], item.maxJ * pix[1], item.maxK * pix[2]],
    };
    return {
      id: `${file?.name || 'mask'}:${label}`,
      name: maskNameFromFile(file, label, ids.length),
      type: 'labelmap',
      visible: false,
      centroid_ijk: centroid,
      centroid_mm: centroid.length
        ? [centroid[0] * pix[0], centroid[1] * pix[1], centroid[2] * pix[2]]
        : [],
      bbox_ijk: bboxIjk,
      bbox_mm: bboxMm,
      size_mm: {
        dx: Math.abs(bboxMm.max[0] - bboxMm.min[0]),
        dy: Math.abs(bboxMm.max[1] - bboxMm.min[1]),
        dz: Math.abs(bboxMm.max[2] - bboxMm.min[2]),
      },
      slice_index: centroid.length
        ? Math.round(centroid[2])
        : Math.round((bboxIjk.min[2] + bboxIjk.max[2]) / 2),
      label,
      voxel_count: item.count,
    };
  });
}

function niftiSpatialFromHeader(header) {
  const pix = [
    Number(header?.pixDims?.[1]) || 1,
    Number(header?.pixDims?.[2]) || 1,
    Number(header?.pixDims?.[3]) || 1,
  ];
  const origin = [0, 0, 0];
  const direction = [1, 0, 0, 0, 1, 0, 0, 0, 1];
  const affine = header?.affine;
  if (Array.isArray(affine) && affine.length >= 3) {
    // NIfTI affine/sform 是 RAS，Cornerstone 视口世界坐标是 LPS；
    // 与 NIfTI 体数据加载器（rasToLps）保持同一套换算，否则标签图会把
    // 世界坐标按镜像/转置解释，不同网格重采样和 2D 叠加都会错位。
    let converted = null;
    try {
      converted = niftiToLps(header);
    } catch {
      converted = null;
    }
    if (converted) {
      origin[0] = converted[12];
      origin[1] = converted[13];
      origin[2] = converted[14];
      for (let axis = 0; axis < 3; axis += 1) {
        const col = [
          converted[axis * 4],
          converted[axis * 4 + 1],
          converted[axis * 4 + 2],
        ];
        const len = Math.hypot(col[0], col[1], col[2]) || 1;
        direction[axis * 3] = col[0] / len;
        direction[axis * 3 + 1] = col[1] / len;
        direction[axis * 3 + 2] = col[2] / len;
        if (len > 1e-6) pix[axis] = len;
      }
      return { pix, origin, direction };
    }
    const row = (index) => (Array.isArray(affine[index]) ? affine[index] : []);
    origin[0] = Number(row(0)[3]) || 0;
    origin[1] = Number(row(1)[3]) || 0;
    origin[2] = Number(row(2)[3]) || 0;
    for (let axis = 0; axis < 3; axis += 1) {
      const col = [
        Number(row(0)[axis]) || 0,
        Number(row(1)[axis]) || 0,
        Number(row(2)[axis]) || 0,
      ];
      const len = Math.hypot(col[0], col[1], col[2]) || 1;
      direction[axis * 3] = col[0] / len;
      direction[axis * 3 + 1] = col[1] / len;
      direction[axis * 3 + 2] = col[2] / len;
      if (len > 1e-6) pix[axis] = len;
    }
  }
  return { pix, origin, direction };
}

function summarizeNiftiMask(file, header, data) {
  const nx = Number(header?.dims?.[1]) || 0;
  const ny = Number(header?.dims?.[2]) || 0;
  const nz = Number(header?.dims?.[3]) || 1;
  const spatial = niftiSpatialFromHeader(header);
  return summarizeLabelVolume(file, nx, ny, nz, spatial.pix, data, spatial);
}

function niftiTypedArray(datatypeCode, image) {
  switch (datatypeCode) {
    case 2: return new Uint8Array(image);
    case 4: return new Int16Array(image);
    case 8: return new Int32Array(image);
    case 16: return new Float32Array(image);
    case 64: return new Float64Array(image);
    case 256: return new Int8Array(image);
    case 512: return new Uint16Array(image);
    case 768: return new Uint32Array(image);
    default: return new Uint8Array(image);
  }
}

function niftiFileUrl(file) {
  if (!file) return '';
  const raw = file.__medclawSourceUrl || file.url || '';
  if (!raw) return '';
  return absoluteUrl(raw);
}

// 轴对齐 affine 兜底。
// 现象：体数据能解析、层数/元数据都对，但 Axial/MPR/3D 全黑；把 affine 稍微转一点
// （哪怕 1e-6 rad）就正常。cornerstone 5.x 在“切片方向正好是世界轴”时会渲染不出
// 任何像素（只做面内旋转或单轴倾斜都不行，必须是真正的三维旋转）。
// 处理：sform 的 3x3 严格对角时，乘一个绕 (1,1,1)/√3 的 2e-3 rad 旋转。这是等距
// 变换：体素数据、图上距离/角度、层位置都不变，只有世界坐标朝向偏 0.11°
//（200mm 半径处约 0.4mm）。已有旋转的 affine 原样不动。上游修好后可整段删掉。
function nudgeAxisAlignedNiftiAffine(buffer) {
  try {
    if (!buffer || buffer.byteLength < 352 + 12) return false;
    const view = new DataView(buffer);
    // NIfTI-1 magic "n+1\0"，头 348 字节
    if (view.getUint8(344) !== 110 || view.getUint8(345) !== 43
        || view.getUint8(346) !== 49 || view.getUint8(347) !== 0) return false;
    const sformCode = view.getInt16(254, true);
    if (sformCode < 1) return false;   // 只有 sform 才能安全改写
    const rows = [];
    for (let r = 0; r < 3; r += 1) {
      rows.push([
        view.getFloat32(280 + (r * 4) * 4, true),
        view.getFloat32(280 + (r * 4 + 1) * 4, true),
        view.getFloat32(280 + (r * 4 + 2) * 4, true),
      ]);
    }
    let axisAligned = true;
    for (let i = 0; i < 3 && axisAligned; i += 1) {
      for (let j = 0; j < 3; j += 1) {
        if (i !== j && Math.abs(rows[i][j]) > 1e-6) { axisAligned = false; break; }
      }
    }
    if (!axisAligned) return false;

    const theta = 2e-3;
    const c = Math.cos(theta);
    const s = Math.sin(theta) / Math.sqrt(3);
    const u = (1 - c) / 3;
    const R = [
      [c + u, u - s, u + s],
      [u + s, c + u, u - s],
      [u - s, u + s, c + u],
    ];
    for (let i = 0; i < 3; i += 1) {
      const rotated = [0, 0, 0];
      for (let j = 0; j < 3; j += 1) {
        rotated[j] = R[i][0] * rows[0][j] + R[i][1] * rows[1][j] + R[i][2] * rows[2][j];
      }
      console.log('[MedViewer] axis-aligned affine nudged, row', i, rotated.map((v) => v.toFixed(6)).join(','));
      for (let j = 0; j < 3; j += 1) {
        view.setFloat32(280 + (i * 4 + j) * 4, rotated[j], true);
      }
    }
    // qform 优先级更高时，把它降成和 sform 同级，保证上面的 srow 生效
    const qformCode = view.getInt16(252, true);
    if (qformCode > sformCode) view.setInt16(252, 1, true);
    return true;
  } catch (error) {
    console.warn('[MedViewer] affine nudge failed:', error?.message || error);
    return false;
  }
}

// 宿主给的体数据地址一律先整份取回做成 blob，再交给 NIfTI 加载器。
// 原因：加载器解析头信息时会发 Range 请求，而 .nii.gz 是 gzip 流——只取前
// 几百字节是截断的流，解压直接 "unexpected EOF"。整份取回后按本地文件处理。
async function fetchVolumeObjectUrl(url, geometry) {
  const target = absoluteUrl(url || '');
  if (!target) throw new Error('体数据地址为空');
  const response = await fetch(target, { cache: 'no-store' });
  if (!response.ok) throw new Error(`读取影像失败 (${response.status})`);
  let blob = await response.blob();
  // cornerstone 的 NIfTI 加载器用 URL 后缀（.gz）判断要不要解压，而宿主的地址是
  // /api/medical/file?...，它会把 gzip 当裸 NIfTI 读，报 “unexpected EOF”。
  // 这里自己按魔数解压，交给它一个未压缩的 blob（URL 不以 .gz 结尾，正好对应）。
  const magic = new Uint8Array(await blob.slice(0, 2).arrayBuffer());
  let buffer = await blob.arrayBuffer();
  if (magic[0] === 0x1f && magic[1] === 0x8b
      && typeof DecompressionStream !== 'undefined') {
    buffer = await new Response(
      new Blob([buffer]).stream().pipeThrough(new DecompressionStream('gzip'))
    ).arrayBuffer();
  }
  const originalHeader = buffer.slice(0,544);
  if (nudgeAxisAlignedNiftiAffine(buffer)) {
    const reader = NiftiReader.default || NiftiReader;
    geometry.original = niftiToLps(reader.readHeader(originalHeader));
  }
  return URL.createObjectURL(new Blob([buffer], { type: 'application/octet-stream' }));
}

function npyDescrSize(code) {
  if (/^[bBiOuU]1$/.test(code) || code === 'b1') return 1;
  if (/^[iuf]2$/i.test(code)) return 2;
  if (/^[iuf]4$/i.test(code)) return 4;
  if (/^[iuf]8$/i.test(code)) return 8;
  return 0;
}

function npyTypedArray(descr, buffer, byteOffset, count) {
  const hasEndian = descr[0] === '>' || descr[0] === '<' || descr[0] === '=' || descr[0] === '|';
  const endian = hasEndian ? descr[0] : '|';
  const code = hasEndian ? descr.slice(1) : descr;
  const little = endian !== '>';
  const view = new DataView(buffer, byteOffset);
  const read = (index, getter, size) => getter.call(view, index * size, little);
  if (code === 'f4') {
    const out = new Float32Array(count);
    for (let i = 0; i < count; i += 1) out[i] = read(i, DataView.prototype.getFloat32, 4);
    return out;
  }
  if (code === 'f8') {
    const out = new Float32Array(count);
    for (let i = 0; i < count; i += 1) out[i] = read(i, DataView.prototype.getFloat64, 8);
    return out;
  }
  if (code === 'i1' || code === 'b1' || code === 'S1') {
    return Int8Array.from(new Int8Array(buffer, byteOffset, count));
  }
  if (code === 'u1' || code === 'B') {
    return Uint8Array.from(new Uint8Array(buffer, byteOffset, count));
  }
  if (code === 'i2') {
    const out = new Int16Array(count);
    for (let i = 0; i < count; i += 1) out[i] = read(i, DataView.prototype.getInt16, 2);
    return out;
  }
  if (code === 'u2') {
    const out = new Uint16Array(count);
    for (let i = 0; i < count; i += 1) out[i] = read(i, DataView.prototype.getUint16, 2);
    return out;
  }
  if (code === 'i4') {
    const out = new Float32Array(count);
    for (let i = 0; i < count; i += 1) out[i] = read(i, DataView.prototype.getInt32, 4);
    return out;
  }
  if (code === 'u4') {
    const out = new Float32Array(count);
    for (let i = 0; i < count; i += 1) out[i] = read(i, DataView.prototype.getUint32, 4);
    return out;
  }
  throw new Error(`不支持的 npy 类型: ${descr}`);
}

function npyToCOrder(data, shape, fortran) {
  if (!fortran || shape.length < 2) return data;
  const out = data.slice();
  if (shape.length === 2) {
    const [rows, cols] = shape;
    for (let y = 0; y < rows; y += 1) {
      for (let x = 0; x < cols; x += 1)
        out[y * cols + x] = data[y + x * rows];
    }
    return out;
  }
  const [d, h, w] = shape;
  for (let z = 0; z < d; z += 1) {
    for (let y = 0; y < h; y += 1) {
      for (let x = 0; x < w; x += 1)
        out[(z * h + y) * w + x] = data[z + y * d + x * d * h];
    }
  }
  return out;
}

function parseNpyArray(buffer) {
  const bytes = new Uint8Array(buffer);
  if (bytes.length < 10
      || bytes[0] !== 0x93
      || String.fromCharCode(bytes[1], bytes[2], bytes[3], bytes[4], bytes[5]) !== 'NUMPY') {
    throw new Error('不是有效的 NumPy .npy');
  }
  const major = bytes[6];
  let headerLen;
  let headerOffset;
  if (major <= 1) {
    headerLen = bytes[8] | (bytes[9] << 8);
    headerOffset = 10;
  } else {
    headerLen = bytes[8] | (bytes[9] << 8) | (bytes[10] << 16) | (bytes[11] << 24);
    headerOffset = 12;
  }
  const headerBytes = bytes.subarray(headerOffset, headerOffset + headerLen);
  let headerText = '';
  for (let i = 0; i < headerBytes.length; i += 1)
    headerText += String.fromCharCode(headerBytes[i]);
  const descr = /'descr'\s*:\s*'([^']+)'/.exec(headerText)?.[1];
  const fortran = /'fortran_order'\s*:\s*True/.test(headerText);
  const shapeText = /'shape'\s*:\s*\(([^)]*)\)/.exec(headerText)?.[1] || '';
  let shape = shapeText.split(',').map((part) => part.trim()).filter(Boolean).map(Number);
  if (!descr || !shape.length || shape.some((n) => !Number.isFinite(n) || n < 1))
    throw new Error('npy 头信息缺少 shape / descr');
  const count = shape.reduce((product, n) => product * n, 1);
  const itemSize = npyDescrSize(descr.replace(/^[<>|=]/, ''));
  const dataOffset = headerOffset + headerLen;
  if (!itemSize || dataOffset + count * itemSize > bytes.length)
    throw new Error('npy 数据长度与 shape 不符');
  const raw = npyTypedArray(descr, bytes.buffer, bytes.byteOffset + dataOffset, count);
  const ordered = npyToCOrder(raw, shape, fortran);
  while (shape.length > 3 && shape[0] === 1) shape = shape.slice(1);
  if (shape.length === 2) shape = [1, shape[0], shape[1]];
  if (shape.length !== 3)
    throw new Error(`npy 维度应为 [D,H,W]，实际 ${shape.join('×')}`);
  return {
    shape,
    data: ordered,
  };
}

function patchLocalVolumeSlicePositions(volume) {
  const ids = volume?.imageIds;
  if (!ids?.length) return;
  const origin = volume.origin || [0, 0, 0];
  const direction = volume.direction || [1, 0, 0, 0, 1, 0, 0, 0, 1];
  const spacing = volume.spacing || [1, 1, 1];
  const k = direction.slice(6, 9);
  const dz = Number(spacing[2]) || 1;
  const provider = csUtilities?.genericMetadataProvider;
  if (!provider?.add) return;
  ids.forEach((imageId, index) => {
    const plane = metaData.get('imagePlaneModule', imageId) || {};
    provider.add(imageId, {
      type: 'imagePlaneModule',
      metadata: {
        ...plane,
        imagePositionPatient: [
          origin[0] + k[0] * dz * index,
          origin[1] + k[1] * dz * index,
          origin[2] + k[2] * dz * index,
        ],
        imageOrientationPatient: plane.imageOrientationPatient || direction.slice(0, 6),
        rowCosines: plane.rowCosines || direction.slice(0, 3),
        columnCosines: plane.columnCosines || direction.slice(3, 6),
        pixelSpacing: plane.pixelSpacing || [spacing[1], spacing[0]],
        rowPixelSpacing: plane.rowPixelSpacing || spacing[1],
        columnPixelSpacing: plane.columnPixelSpacing || spacing[0],
        frameOfReferenceUID: plane.frameOfReferenceUID
          || volume.metadata?.FrameOfReferenceUID
          || 'npy-overlay',
      },
    });
  });
}

function npyLocalVolumeMetadata(nx, ny, spacing) {
  return {
    BitsAllocated: 32,
    BitsStored: 32,
    SamplesPerPixel: 1,
    HighBit: 31,
    PhotometricInterpretation: 'MONOCHROME2',
    PixelRepresentation: 0,
    Modality: 'OT',
    ImageOrientationPatient: [1, 0, 0, 0, 1, 0],
    PixelSpacing: [spacing[1], spacing[0]],
    FrameOfReferenceUID: 'npy-overlay',
    Columns: nx,
    Rows: ny,
    voiLut: [{ windowWidth: 400, windowCenter: 40 }],
    VOILUTFunction: 'LINEAR',
  };
}

function npyScalarForLocalVolume(data) {
  let source = data;
  if (!(data instanceof Float32Array || data instanceof Uint8Array
      || data instanceof Uint16Array || data instanceof Int16Array)) {
    source = new Float32Array(data.length);
    for (let i = 0; i < data.length; i += 1) source[i] = Number(data[i]) || 0;
  }
  let min = Infinity;
  let max = -Infinity;
  for (let i = 0; i < source.length; i += 1) {
    const value = Number(source[i]);
    if (value < min) min = value;
    if (value > max) max = value;
  }
  // RADAR preprocess stores HU clip [-300,400] as minmax [0,1]. Restore HU so
  // 2D/3D CT windows line up with the organ mask on the same 55-slice grid.
  if (Number.isFinite(min) && Number.isFinite(max) && min >= -0.05 && max <= 1.5) {
    const hu = new Float32Array(source.length);
    for (let i = 0; i < source.length; i += 1)
      hu[i] = Number(source[i]) * 700 - 300;
    return hu;
  }
  return source;
}

async function readFileBuffer(file) {
  const url = niftiFileUrl(file);
  if (url) {
    const response = await fetch(url, { cache: 'no-store' });
    if (!response.ok)
      throw new Error(`读取失败: ${file?.name || url}`);
    return response.arrayBuffer();
  }
  if (typeof file?.arrayBuffer === 'function')
    return file.arrayBuffer();
  throw new Error(`无法读取: ${file?.name || ''}`);
}

function npyGridSize(shape) {
  const nz = Number(shape[0]) || 1;
  const ny = Number(shape[1]) || 1;
  const nx = Number(shape[2]) || 1;
  return { nx, ny, nz, pix: [1, 1, nz > 1 ? 5 : 1] };
}

function asArrayBuffer(input) {
  if (!input) return input;
  if (input instanceof ArrayBuffer) return input;
  if (ArrayBuffer.isView(input)) {
    return input.buffer.slice(input.byteOffset, input.byteOffset + input.byteLength);
  }
  return input;
}

async function decodeNiftiMaskFile(file) {
  const buffer = await readFileBuffer(file);
  const reader = NiftiReader.default || NiftiReader;
  const raw = new Uint8Array(buffer);
  const compressed = raw.length >= 2 && raw[0] === 0x1f && raw[1] === 0x8b;
  const decoded = asArrayBuffer(compressed ? reader.decompress(buffer) : buffer);
  if (!reader.isNIFTI(decoded))
    throw new Error(`${file?.name || 'mask'} 不是有效的 NIfTI`);
  const header = reader.readHeader(decoded);
  const image = reader.readImage(header, decoded);
  const data = niftiTypedArray(header.datatypeCode, asArrayBuffer(image));
  return summarizeNiftiMask(file, header, data);
}

async function decodeNpyMaskFile(file) {
  const parsed = parseNpyArray(await readFileBuffer(file));
  const { nx, ny, nz, pix } = npyGridSize(parsed.shape);
  return summarizeLabelVolume(file, nx, ny, nz, pix, parsed.data);
}

async function decodeMaskFile(file) {
  if (isNpyFile(file))
    return decodeNpyMaskFile(file);
  return decodeNiftiMaskFile(file);
}

async function loadNiftiMaskFiles(files) {
  const list = Array.from(files || []).filter(isNiftiMaskFile);
  if (!list.length) {
    currentLabelmap = null;
    setMaskItems([]);
    return [];
  }
  const items = [];
  for (const file of list) {
    try {
      const summarized = await decodeMaskFile(file);
      items.push(...summarized);
    } catch (error) {
      console.warn('mask 解析失败:', file?.name, error);
      if (error && error.__notLabelmap) setStatus(`已跳过 Mask：${error.message}`, 'error');
    }
  }
  setMaskItems(items);
  return items;
}

function applyLocalVolumeVoi(imageIds) {
  const image = imageIds?.[0] ? cache.getImage(imageIds[0]) : null;
  const min = Number(image?.minPixelValue);
  const max = Number(image?.maxPixelValue);
  if (!Number.isFinite(min) || !Number.isFinite(max)) return;
  const voiRange = { lower: min, upper: Math.max(min + 1e-3, max) };
  lastVoiRange = voiRange;
  const axial = getAxialViewport();
  try {
    axial?.setProperties?.({ voiRange }, currentVolumeId);
    axial?.render?.();
  } catch {
    try {
      axial?.setProperties?.({ voiRange });
      axial?.render?.();
    } catch {
      /* ignore */
    }
  }
}

function waitForVolumeReady(volume, token, timeoutMs = 20000) {
  return new Promise((resolve) => {
    if (!volume) {
      resolve(false);
      return;
    }
    const already = volume.loadStatus?.loaded
      || (Array.isArray(volume.imageIds) && volume.imageIds.length > 0
        && volume.imageIds.every((id) => cache.getImage(id)));
    if (already) {
      resolve(true);
      return;
    }
    let done = false;
    const finish = (ok) => {
      if (done) return;
      done = true;
      eventTarget.removeEventListener(Enums.Events.IMAGE_VOLUME_LOADING_COMPLETED, onComplete);
      eventTarget.removeEventListener(Enums.Events.IMAGE_VOLUME_MODIFIED, onModified);
      clearTimeout(timer);
      clearInterval(poll);
      resolve(ok);
    };
    const onComplete = (event) => {
      if (event.detail?.volumeId && event.detail.volumeId !== volume.volumeId) return;
      finish(true);
    };
    const onModified = (event) => {
      if (event.detail?.volumeId && event.detail.volumeId !== volume.volumeId) return;
      if (volume.loadStatus?.loaded) finish(true);
    };
    eventTarget.addEventListener(Enums.Events.IMAGE_VOLUME_LOADING_COMPLETED, onComplete);
    eventTarget.addEventListener(Enums.Events.IMAGE_VOLUME_MODIFIED, onModified);
    const poll = setInterval(() => {
      if (token && !isLoadTokenCurrent(token)) {
        finish(false);
        return;
      }
      if (volume.loadStatus?.loaded) finish(true);
    }, 80);
    const timer = setTimeout(() => finish(!!volume.loadStatus?.loaded), timeoutMs);
  });
}

async function displayVolumeOnAxial(volumeId, options = {}) {
  const axialEl = document.getElementById('viewport-axial');
  if (!axialEl)
    throw new Error('轴向视口不存在');
  if (!renderingEngine)
    throw new Error(renderingEngineMissingMessage());
  const planarOnly = options.planarOnly === true;
  const volume = cache.getVolume(volumeId) || currentVolume;
  if (volume && !String(volumeId).startsWith('localVolume:')) {
    if (!volume.loadStatus)
      volume.loadStatus = {};
    if (!volume.loadStatus.loaded && !volume.loadStatus.loading)
      volume.load?.();
    setStatus('正在加载原图切片...');
    await waitForVolumeReady(volume, options.loadToken);
    if (!isLoadTokenCurrent(options.loadToken)) return;
  }
  // Both legacy VolumeViewport and PlanarViewport need a live VTK renderer.
  // Fall back before destroying the only usable slice viewport.
  if (!useGpuRendering) return restoreCpuStack('WebGL2 不可用');
  if (gpuProfile.maxTextureSize && volume?.dimensions?.some(n => n > gpuProfile.maxTextureSize)) {
    return restoreCpuStack('超过显卡纹理上限');
  }
  try {
    enableOrthographicAxial();
    await setVolumesForViewports(renderingEngine, volumeInputsFor(volumeId), [VIEWPORT_IDS.AXIAL]);
  } catch (error) {
    if (!isWebGlRenderError(error)) throw error;
    return restoreCpuStack(error);
  }
  applyPresetToVolumeViewports(activePreset);
  try {
    renderingEngine.getViewport(VIEWPORT_IDS.AXIAL)?.resetCamera?.({
      resetPan: true,
      resetZoom: true,
      resetToCenter: true,
      resetRotation: true,
    });
  } catch {
    /* ignore */
  }
  safeRenderViewports([VIEWPORT_IDS.AXIAL]);
  applyGridLayout('single');
  currentViewerLayout = 'single';
  if (planarOnly) {
    document.body.dataset.planarOnly = '1';
    setLayoutButtonsForPlanar(true);
  } else {
    delete document.body.dataset.planarOnly;
    setLayoutButtonsForPlanar(false);
  }
  updatePrimaryViewLabel();
  scheduleFitViewport();
  scheduleMaskOverlay();
}


// ============================================================
// The reference actor owns all tools, MPR navigation and 3D rendering.
function volumeInputsFor(volumeId) {
  return [{ volumeId }];
}

function sliceViewports() {
  return MPR_VIEWPORT_IDS.map(id => renderingEngine?.getViewport(id)).filter(Boolean);
}

function applyReferenceStyle(layer) {
  lastVoiRange = layer.range;
  const interpolationType = layer.interpolate ? Enums.InterpolationType.LINEAR : Enums.InterpolationType.NEAREST;
  voiSyncGuard = true;
  try {
    for (const vp of sliceViewports()) {
      if (vp !== getAxialViewport() && !mprVolumesReady) continue;
      const props = { voiRange: layer.range, interpolationType };
      if (isStackViewport(vp)) vp.setProperties(props);
      else vp.setProperties(props,currentVolumeId);
      vp.render();
    }
  } finally {
    voiSyncGuard = false;
  }
  scheduleAutoVolumeTfRefresh();
}

async function loadOverlayData(file) {
  let buffer = await readFileBuffer(file);
  if (isNpyFile(file)) {
    const parsed = parseNpyArray(buffer);
    const { nx, ny, nz, pix } = npyGridSize(parsed.shape);
    return {
      dimensions: [nx,ny,nz], data: npyScalarForLocalVolume(parsed.data), slope: 1, intercept: 0,
      toIndex: inverse([pix[0],0,0,0, 0,pix[1],0,0, 0,0,pix[2],0, 0,0,0,1]),
    };
  }
  const reader = NiftiReader.default || NiftiReader;
  if (reader.isCompressed(buffer)) buffer = asArrayBuffer(reader.decompress(buffer));
  if (isMgzFile(file)) buffer = asArrayBuffer(mghToNiftiBytes(new Uint8Array(buffer)));
  if (!reader.isNIFTI(buffer)) throw Error('需要 NIfTI、MGZ 或 NPY 体数据');
  const header = reader.readHeader(buffer);
  if (![2,4,8,16,64,256,512,768].includes(header.datatypeCode) || header.dims.slice(4).some(n => n > 1))
    throw Error('叠图仅支持三维标量影像');
  const dimensions = header.dims.slice(1,4);
  const size = header.numBitsPerVoxel / 8;
  const bytes = dimensions.reduce((n,v) => n*v,size);
  const offset = header.vox_offset || (header.sizeof_hdr === 540 ? 544 : 352);
  if (dimensions.some(v => v < 1) || offset < 0 || offset+bytes > buffer.byteLength)
    throw Error('图层体素数据不完整');
  const image = buffer.slice(offset,offset+bytes);
  if (!header.littleEndian && size > 1) {
    const raw = new Uint8Array(image);
    for (let i = 0; i < bytes; i += size) raw.subarray(i,i+size).reverse();
  }
  const slope = Number.isFinite(header.scl_slope) && header.scl_slope || 1;
  return {
    dimensions, data: niftiTypedArray(header.datatypeCode,image), slope,
    intercept: header.scl_slope && Number.isFinite(header.scl_inter) ? header.scl_inter : 0,
    toIndex: inverse(niftiToLps(header)),
  };
}

function startLayers(name,files = []) {
  compareEntries = files;
  const range = getAxialViewport()?.getProperties?.()?.voiRange || lastVoiRange || getPresetVoiRange(PRESETS.soft);
  displayLayers.start(name,range,files,referenceTransform);
  refreshSeriesStrip();
}

function findCompareEntry(path) {
  const source = String(path || '').replaceAll('\\','/').toLowerCase();
  const exact = compareEntries.find(file => file.relativePath && source.endsWith('/'+file.relativePath.replaceAll('\\','/').toLowerCase()));
  if (exact) return exact;
  const base = String(path || '').split(/[\\/]/).pop().toLowerCase();
  if (!base) return null;
  return compareEntries.find((file) => {
    const name = String(file.name || '');
    return name.toLowerCase() === base && !isNiftiMaskName(name);
  }) || compareEntries.find((file) => {
    const name = String(file.name || '').toLowerCase();
    return name && base.endsWith(name) && !isNiftiMaskName(name);
  }) || null;
}

async function fuseSeriesByPath(path) {
  const entry = findCompareEntry(path);
  if (!entry) {
    setStatus('这个序列不在当前会话里，先打开主序列再点叠加', 'error');
    return false;
  }
  await displayLayers.add(entry);
  return true;
}

async function loadNpyFile(file) {
  const loadToken = beginDataLoad();
  setStatus(`正在读取 npy: ${file.name}...`);
  const parsed = parseNpyArray(await readFileBuffer(file));
  if (!isLoadTokenCurrent(loadToken)) return;
  const { nx, ny, nz, pix } = npyGridSize(parsed.shape);
  const scalarData = npyScalarForLocalVolume(parsed.data);
  const volumeId = `${LOCAL_VOLUME_ID_PREFIX}_NPY_${Date.now()}`;
  currentVolumeId = volumeId;
  currentVolume = volumeLoader.createLocalVolume(volumeId, {
    dimensions: [nx, ny, nz],
    spacing: pix,
    origin: [0, 0, 0],
    direction: [1, 0, 0, 0, 1, 0, 0, 0, 1],
    scalarData,
    metadata: npyLocalVolumeMetadata(nx, ny, pix),
    targetBuffer: { type: scalarData.constructor.name },
  });
  currentVolume.autoRenderOnLoad = false;
  if (!currentVolume.loadStatus)
    currentVolume.loadStatus = {};
  currentVolume.loadStatus.loaded = true;
  currentVolume.loadStatus.loading = false;
  patchLocalVolumeSlicePositions(currentVolume);
  const imageIds = currentVolume.imageIds || [];
  if (!imageIds.length)
    throw new Error('npy 中没有可显示的切片');
  pendingStackImageIds = imageIds.slice();
  await displayVolumeOnAxial(volumeId, { planarOnly: imageIds.length <= 1 });
  if (!isLoadTokenCurrent(loadToken)) return;
  applyLocalVolumeVoi(imageIds);
  hasData = true;
  createToolGroups(false);
  bindViewportHudEvents();
  log2DRenderBackends();
  setVolume3DPendingUi(false, imageIds.length <= 1 ? '3D 渲染（单张影像）' : '3D 渲染（点击后加载）');
  if (fileInfo) {
    fileInfo.textContent = `${file.name} · ${imageIds.length} 层`;
    fileInfo.title = 'npy [D,H,W] spacing 1×1×5 mm';
  }
  currentSliceInfos = imageIds.map((_, index) => ({
    instanceNumber: index + 1,
    sopUID: '',
  }));
  currentStudyMeta = {
    patientName: file.name,
    modality: 'NPY',
    seriesDescription: file.name,
    rows: ny,
    columns: nx,
    sliceThickness: String(pix[2]),
  };
  currentDicomTags = [
    { id: 'hdr', keyword: 'filename', value: file.name, vr: 'LO' },
    { id: 'hdr', keyword: 'format', value: 'NumPy npy', vr: 'CS' },
    { id: 'hdr', keyword: 'dimensions', value: `${nx} × ${ny} × ${nz}`, vr: 'US' },
    { id: 'hdr', keyword: 'spacing', value: pix.map((n) => Number(n).toFixed(3)).join(' \\ '), vr: 'DS' },
  ];
  updatePatientChip();
  renderSliceList(0);
  renderTagList();
  refreshHud();
  setStatus(
    imageIds.length <= 1
      ? `已显示 npy 单层图: ${file.name}`
      : `已显示 npy: ${file.name}，共 ${imageIds.length} 层`,
    'success'
  );
}

async function loadVolumeFile(file) {
  if (isNpyFile(file))
    return loadNpyFile(file);
  return loadNiftiFile(file);
}

// ============================================================
// FreeSurfer MGZ → NIfTI
// ------------------------------------------------------------
// MGZ = gzip 压缩的 MGH，头结构（284 字节，大端）与 NIfTI 完全不同，
// NIfTI 加载器读不了，所以在拿到字节后先转成 NIfTI-1 再交给原加载链路：
//   0 version | 4 dims[4] | 20 type | 24 dof | 28 goodRASFlag(i16)
//   30 delta[3] | 42 Mdc[9] | 78 Pxyz_c[3]
// Mdc 存的是方向余弦矩阵的转置；Pxyz_c 是体积中心的 RAS 坐标。
// 换算与 nibabel 的 MGHHeader 一致，已用真实文件对过 affine 与体素。
// ============================================================
const MGH_TYPE_SPEC = {
  0: { bytes: 1, niftiDatatype: 2 },   // MRI_UCHAR
  1: { bytes: 4, niftiDatatype: 8 },   // MRI_INT
  3: { bytes: 4, niftiDatatype: 16 },  // MRI_FLOAT
  4: { bytes: 2, niftiDatatype: 4 },   // MRI_SHORT
};

function readMghHeader(bytes) {
  const view = new DataView(bytes.buffer, bytes.byteOffset, Math.min(284, bytes.byteLength));
  const width = view.getInt32(4);
  const height = view.getInt32(8);
  const depth = view.getInt32(12);
  const nframes = view.getInt32(16) || 1;
  const type = view.getInt32(20);
  const delta = [view.getFloat32(30), view.getFloat32(34), view.getFloat32(38)];
  const mdc = [];
  for (let r = 0; r < 3; r += 1) {
    mdc.push([
      view.getFloat32(42 + r * 12),
      view.getFloat32(46 + r * 12),
      view.getFloat32(50 + r * 12),
    ]);
  }
  return {
    width,
    height,
    depth,
    nframes,
    type,
    spacing: delta.map((v) => (Number.isFinite(v) && v > 0 ? v : 1)),
    mdc,
    pxyzC: [view.getFloat32(78), view.getFloat32(82), view.getFloat32(86)],
  };
}

/** NIfTI 的 srow：voxel→world。D 的列是各轴方向，头里存的是 D 的转置。 */
function mghSrow(h) {
  const D = [
    [h.mdc[0][0], h.mdc[1][0], h.mdc[2][0]],
    [h.mdc[0][1], h.mdc[1][1], h.mdc[2][1]],
    [h.mdc[0][2], h.mdc[1][2], h.mdc[2][2]],
  ];
  const dims = [h.width, h.height, h.depth];
  const rows = [];
  for (let r = 0; r < 3; r += 1) {
    for (let c = 0; c < 3; c += 1) rows.push(D[r][c] * h.spacing[c]);
    let shift = 0;
    for (let c = 0; c < 3; c += 1) shift += D[r][c] * (dims[c] / 2) * h.spacing[c];
    rows.push(h.pxyzC[r] - shift);
  }
  return rows;
}

function mghToNiftiBytes(decompressed) {
  const h = readMghHeader(decompressed);
  const spec = MGH_TYPE_SPEC[h.type];
  if (!spec) throw new Error(`不支持的 MGZ 数据类型: ${h.type}`);
  const frames = h.nframes > 1 ? h.nframes : 1;
  const nvox = h.width * h.height * h.depth * frames;
  const dataOffset = 284;
  if (decompressed.byteLength < dataOffset + nvox * spec.bytes)
    throw new Error('MGZ 数据不完整');

  const out = new Uint8Array(352 + nvox * spec.bytes);
  const view = new DataView(out.buffer);
  view.setInt32(0, 348, true);
  view.setInt16(40, frames > 1 ? 4 : 3, true);
  view.setInt16(42, h.width, true);
  view.setInt16(44, h.height, true);
  view.setInt16(46, h.depth, true);
  view.setInt16(48, frames, true);
  view.setInt16(70, spec.niftiDatatype, true);
  view.setInt16(72, spec.bytes * 8, true);
  view.setFloat32(76, 1, true);
  view.setFloat32(80, h.spacing[0], true);
  view.setFloat32(84, h.spacing[1], true);
  view.setFloat32(88, h.spacing[2], true);
  view.setFloat32(108, 352, true);
  view.setFloat32(112, 1, true);
  view.setInt16(252, frames > 1 ? 9 : 2, true); // mm（有时序维度时再加秒）
  view.setInt16(254, 1, true);                  // sform_code: scanner anat
  const srow = mghSrow(h);
  for (let i = 0; i < 12; i += 1) view.setFloat32(280 + i * 4, srow[i], true);
  out.set([110, 43, 49, 0], 344);               // magic "n+1\\0"

  // MGH 是大端，NIfTI 这里写成小端：逐元素反转
  const src = new DataView(decompressed.buffer, decompressed.byteOffset, decompressed.byteLength);
  const dst = new DataView(out.buffer, 352, nvox * spec.bytes);
  for (let i = 0; i < nvox; i += 1) {
    const off = dataOffset + i * spec.bytes;
    if (spec.bytes === 1) dst.setUint8(i, src.getUint8(off));
    else if (spec.bytes === 2) dst.setInt16(i * 2, src.getInt16(off), true);
    else dst.setInt32(i * 4, src.getInt32(off), true);
  }
  return out;
}

async function mghToNiftiBlob(source) {
  if (typeof DecompressionStream === 'undefined')
    throw new Error('当前浏览器不支持 MGZ 解压，请使用新版客户端');
  setStatus(`正在转换 ${source.name || 'MGZ'}（MGZ → NIfTI）...`);
  const gunzipped = await new Response(
    source.stream().pipeThrough(new DecompressionStream('gzip'))
  ).arrayBuffer();
  const nifti = mghToNiftiBytes(new Uint8Array(gunzipped));
  return new Blob([nifti], { type: 'application/octet-stream' });
}

async function createLocalNiftiUrl(file) {
  if (isMgzFile(file)) {
    // 宿主场景下文件是通过 HTTP 提供的，没有 File 对象，需要先取字节
    const remote = niftiFileUrl(file);
    const source = remote ? await fetch(remote, { cache: 'no-store' }).then((r) => {
      if (!r.ok) throw new Error(`读取 MGZ 失败: ${r.status}`);
      return r.blob();
    }) : file;
    return URL.createObjectURL(await mghToNiftiBlob(source));
  }
  if (!file.name.toLowerCase().endsWith('.gz')) {
    return URL.createObjectURL(file);
  }

  if (typeof DecompressionStream === 'undefined') {
    throw new Error('当前浏览器不支持本地 NII.GZ 解压，请使用最新版 Chrome 或 Edge');
  }

  setStatus(`正在解压 ${file.name}...`);
  const decompressedStream = file.stream().pipeThrough(new DecompressionStream('gzip'));
  const decompressedBlob = await new Response(decompressedStream).blob();
  return URL.createObjectURL(decompressedBlob);
}

async function loadNiftiFile(file) {
  const loadToken = beginDataLoad();
  setStatus(`正在读取 NIfTI: ${file.name}...`);

  // MGZ 必须转码后走 blob。
  const hostUrl = isMgzFile(file) ? '' : niftiFileUrl(file);
  const geometry = {};
  let objectUrl = hostUrl;
  if (objectUrl && /^https?:/i.test(objectUrl)) {
    // 整份取回：加载器解析头信息时会发 Range，gzip 被截断会 “unexpected EOF”
    try {
      objectUrl = await fetchVolumeObjectUrl(objectUrl,geometry);
    } catch (error) {
      console.warn('[MedViewer] 体数据预取失败，回退直连 URL:', error?.message || error);
      objectUrl = hostUrl;
    }
  }
  if (!objectUrl) objectUrl = await createLocalNiftiUrl(file);
  if (!objectUrl) {
    throw new Error(`无法构造 NIfTI 地址: ${file?.name || ''}`);
  }
  if (!isLoadTokenCurrent(loadToken)) {
    if (objectUrl !== hostUrl && String(objectUrl).startsWith('blob:')) URL.revokeObjectURL(objectUrl);
    return;
  }
  if (objectUrl !== hostUrl && String(objectUrl).startsWith('blob:')) currentNiftiObjectUrl = objectUrl;

  try {
    setStatus('正在解析 NIfTI 头信息...');
    const imageIds = await createNiftiImageIdsAndCacheMetadata({ url: objectUrl });
    if (!isLoadTokenCurrent(loadToken)) return;
    if (!imageIds?.length) {
      throw new Error('NIfTI 文件中没有可显示的切片');
    }

    const nifti = metaData.get('niftiHeader',imageIds[0]);
    const matrix = niftiToLps(nifti.header || nifti);
    if (geometry.original) referenceTransform = referenceCorrection(geometry.original,matrix);
    imageIds.forEach((id,k) => {
      const type = 'imagePlaneModule';
      const metadata = { ...metaData.get(type,id), ...planeGeometry(matrix,k) };
      csUtilities.genericMetadataProvider.add(id,{ type, metadata });
    });
    setStatus('正在显示 NIfTI...');
    const volumeId = `${VOLUME_ID_PREFIX}_NIFTI_${Date.now()}`;
    currentVolumeId = volumeId;
    currentVolume = await volumeLoader.createAndCacheVolume(volumeId, { imageIds });
    currentVolume.autoRenderOnLoad = false;
    pendingStackImageIds = imageIds.slice();
    if (!currentVolume.loadStatus)
      currentVolume.loadStatus = {};
    if (!currentVolume.loadStatus.loaded && !currentVolume.loadStatus.loading)
      currentVolume.load?.();
    await displayVolumeOnAxial(volumeId, {
      planarOnly: imageIds.length <= 1,
      loadToken,
    });
    if (!isLoadTokenCurrent(loadToken)) return;

    hasData = true;
    createToolGroups(false);
    bindViewportHudEvents();
    log2DRenderBackends();
    setVolume3DPendingUi(false, imageIds.length <= 1 ? '3D 渲染（单张影像）' : '3D 渲染（点击后加载）');

    if (fileInfo) {
      fileInfo.textContent = `${file.name} · ${imageIds.length} 层`;
      fileInfo.title = `NIfTI 强度缩放: slope ${currentNiftiScaling.slope}, intercept ${currentNiftiScaling.intercept}`;
      fileInfo.dataset.niftiScaling = JSON.stringify(currentNiftiScaling);
    }
    currentSliceInfos = imageIds.map((_, index) => ({
      instanceNumber: index + 1,
      sopUID: '',
    }));
    const header = imageIds[0] ? (metaData.get('niftiHeader', imageIds[0])?.header
      || metaData.get('niftiHeader', imageIds[0]) || {}) : {};
    currentStudyMeta = {
      patientName: file.name,
      modality: 'NIfTI',
      seriesDescription: file.name,
      rows: header.dims?.[2] || '',
      columns: header.dims?.[1] || '',
      sliceThickness: header.pixDims?.[3] ? Number(header.pixDims[3]).toFixed(2) : '',
    };
    currentDicomTags = collectNiftiTags(file, imageIds, null);
    updatePatientChip();
    renderSliceList(0);
    renderTagList();
    refreshHud();
    setStatus(
      imageIds.length <= 1
        ? `已显示 NIfTI 单层图: ${file.name}`
        : `已显示 NIfTI: ${file.name}，共 ${imageIds.length} 层`,
      'success'
    );
  } catch (error) {
    if (objectUrl !== hostUrl && String(objectUrl).startsWith('blob:')) {
      URL.revokeObjectURL(objectUrl);
      if (currentNiftiObjectUrl === objectUrl) {
        currentNiftiObjectUrl = null;
      }
    }
    throw error;
  }
}

function getPresetVoiRange(preset) {
  const { ww, wl } = preset;
  return {
    lower: wl - ww / 2,
    upper: wl + ww / 2,
  };
}

function enabledViewportIds() {
  if (!renderingEngine) return [];
  return [
    VIEWPORT_IDS.AXIAL,
    VIEWPORT_IDS.SAGITTAL,
    VIEWPORT_IDS.CORONAL,
    VIEWPORT_IDS.D3,
  ].filter((viewportId) => renderingEngine.getViewport(viewportId));
}

function resetViewportCamera(viewport) {
  if (!viewport?.resetCamera) return;
  const keepStackRotation = isStackViewport(viewport);
  try {
    viewport.resetCamera({
      resetPan: true,
      resetZoom: true,
      resetToCenter: true,
      resetRotation: !keepStackRotation,
    });
  } catch {
    try {
      viewport.resetCamera();
    } catch {
      /* ignore */
    }
  }
  if (keepStackRotation) applyStackOrientationToMatchMpr(viewport);
}

function resetVolumeViewportCameras() {
  enabledViewportIds().forEach((viewportId) => {
    resetViewportCamera(renderingEngine.getViewport(viewportId));
  });
}

let lastEngineResizeKey = '';
let fitFrame = 0;

// Host timers, ResizeObserver and fullscreen all converge here. A fit request
// for unchanged geometry must never undo a user's zoom, pan or slice selection.
function resizeEngineIfNeeded() {
  if (!renderingEngine) return;
  const grid = document.getElementById('viewportGrid');
  if (!grid?.clientWidth || !grid.clientHeight) return;
  const key = [currentViewerLayout, grid.clientWidth, grid.clientHeight, window.devicePixelRatio].join('|');
  if (key === lastEngineResizeKey) return;
  renderingEngine.resize(true, false);
  lastEngineResizeKey = key;
  ensureVolume3DCanvasCopyMode();
  scheduleHudRefresh();
}

function fitEnabledViewports() {
  try {
    resizeEngineIfNeeded();
  } catch (error) {
    console.warn('fit resize 失败:', error);
    if (isWebGlRenderError(error)) disableVolume3D(error.message || '自适应窗口时 WebGL 异常');
  }
}

function scheduleFitViewport() {
  if (fitFrame) return;
  fitFrame = requestAnimationFrame(() => {
    fitFrame = 0;
    fitEnabledViewports();
  });
}

function hasValidCameraVector(value) {
  return value?.length === 3 && Array.from(value).every(Number.isFinite);
}

function areMprCamerasReady() {
  return [VIEWPORT_IDS.AXIAL, VIEWPORT_IDS.SAGITTAL, VIEWPORT_IDS.CORONAL].every((viewportId) => {
    const viewport = renderingEngine?.getViewport(viewportId);
    const camera = viewport?.getResolvedView?.()?.toICamera?.() || viewport?.getCamera?.();
    return hasValidCameraVector(camera?.position) &&
      hasValidCameraVector(camera?.focalPoint) &&
      hasValidCameraVector(camera?.viewPlaneNormal);
  });
}

async function waitForMprCameras(timeoutMs = 3000) {
  const deadline = performance.now() + timeoutMs;
  while (performance.now() < deadline) {
    if (areMprCamerasReady()) return true;
    await new Promise((resolve) => requestAnimationFrame(resolve));
  }
  return areMprCamerasReady();
}

// ============================================================
// 三视图窗宽窗位同步
// ------------------------------------------------------------
// Cornerstone 的 VOI 是逐视口的：在冠/矢上拖 W/L 只改那一个视口。
// 阅片时三个视图必须用同一组窗宽窗位，所以把源视口的范围广播给另外两个。
// setProperties 会同步触发目标视口的 VOI_MODIFIED，用 guard 防止来回递归。
// ============================================================
let voiSyncGuard = false;
function syncMprVoiRange(sourceViewportId, range) {
  if (voiSyncGuard || !renderingEngine) return;
  if (!range || range.lower == null || range.upper == null) return;
  const targets = [VIEWPORT_IDS.AXIAL, VIEWPORT_IDS.SAGITTAL, VIEWPORT_IDS.CORONAL]
    .filter((viewportId) => viewportId !== sourceViewportId);
  const changed = [];
  voiSyncGuard = true;
  try {
    targets.forEach((viewportId) => {
      const viewport = renderingEngine.getViewport?.(viewportId);
      if (!viewport?.setProperties) return;
      try {
        viewport.setProperties(
          { voiRange: { lower: range.lower, upper: range.upper } },
          currentVolumeId || undefined
        );
        changed.push(viewportId);
      } catch (error) {
        console.warn('同步窗宽窗位失败:', viewportId, error);
      }
    });
  } finally {
    voiSyncGuard = false;
  }
  // Cornerstone already batches renderViewports in a Set for the next frame.
  if (changed.length) safeRenderViewports(changed);
}

function applyPresetToVolumeViewports(presetName) {
  if (!renderingEngine || !currentVolumeId) return;

  const resolved = resolveVoiRange(presetName, currentVolume);
  const ref = displayLayers.reference;
  const voiRange = ref?.custom ? ref.range : resolved.voiRange;
  displayLayers.nativeRange(voiRange);
  if (voiRange) lastVoiRange = voiRange;
  if (resolved.mode === 'auto') {
    console.info('非 CT 动态范围，使用自动窗宽窗位:', resolved.scalar, resolved.label);
  }

  // 预设本来就三视图一起设，关掉同步广播，省掉两轮 setProperties + render
  voiSyncGuard = true;
  try {
    [VIEWPORT_IDS.AXIAL, VIEWPORT_IDS.SAGITTAL, VIEWPORT_IDS.CORONAL].forEach((viewportId) => {
      const viewport = renderingEngine.getViewport(viewportId);
      viewport?.setProperties?.({
        voiRange,
        interpolationType: ref?.interpolate === false ? Enums.InterpolationType.NEAREST : Enums.InterpolationType.LINEAR,
      }, currentVolumeId);
    });
  } finally {
    voiSyncGuard = false;
  }
  return resolved;
}

function log2DRenderBackends() {
  if (!renderingEngine) return;

  const summary = [VIEWPORT_IDS.AXIAL, VIEWPORT_IDS.SAGITTAL, VIEWPORT_IDS.CORONAL].map((viewportId) => {
    const viewport = renderingEngine.getViewport(viewportId);
    const rendering = viewport?.getCurrentPlanarRendering?.();

    return {
      viewportId,
      type: viewport?.type,
      backend: viewport?.getRenderBackend?.(),
      renderMode: rendering?.renderMode,
    };
  });

  console.log('2D MPR render backend:', summary);
}

function applyPresetToViewports(presetName) {
  if (!hasData || !renderingEngine) return;
  activePreset = presetName;
  if (displayLayers.reference) {
    displayLayers.reference.custom = false;
    displayLayers.reference.preset = null;
  }

  const axial = getAxialViewport();
  if (isStackViewport(axial)) {
    const preset = PRESETS[presetName] || PRESETS.soft;
    const voiRange = getPresetVoiRange(preset);
    lastVoiRange = voiRange;
    try {
      axial.setProperties({ voiRange });
      axial.render();
    } catch (error) {
      console.warn('栈视口窗宽设置失败:', error);
    }
    syncPresetButtons(presetName);
    refreshHud();
    setStatus(`窗宽窗位: ${preset.label}`);
    return;
  }

  const resolved = applyPresetToVolumeViewports(presetName);

  safeRenderViewports([
    VIEWPORT_IDS.AXIAL,
    VIEWPORT_IDS.SAGITTAL,
    VIEWPORT_IDS.CORONAL,
  ]);
  if (volume3DEnabled) {
    safeRenderViewports([VIEWPORT_IDS.D3]);
  }
  const label = resolved?.label || PRESETS[presetName]?.label || presetName;
  syncPresetButtons(presetName);
  refreshHud();
  setStatus(
    resolved?.mode === 'auto'
      ? `窗宽窗位: ${label}（分割/标签类数据已自动适配，点「腹部」等仍会按数据范围显示）`
      : `窗宽窗位: ${label}`
  );
}

// ============================================================
// 3D 混合模式
// ============================================================
function getPrimaryVolumeActor(viewport3D) {
  const actors = viewport3D?.getActors?.() || [];
  const match = actors.find((entry) => {
    const id = entry?.uid || entry?.volumeId || '';
    return id && currentVolumeId && String(id).includes(String(currentVolumeId));
  });
  const actorEntry = match || actors[0];
  return actorEntry?.actor || actorEntry;
}

function shiftVolumeOpacityPoints(actor, shift) {
  if (!actor || !shift) return;
  const opacityFunction = actor.getProperty().getScalarOpacity(0);
  const nodes = [];
  for (let index = 0; index < opacityFunction.getSize(); index += 1) {
    const node = [0, 0, 0.5, 0];
    opacityFunction.getNodeValue(index, node);
    node[0] += shift;
    nodes.push(node);
  }
  opacityFunction.removeAllPoints();
  nodes.forEach((node) => opacityFunction.addPoint(...node));
}

function setVolumeRenderingQuality(actor, quality = gpuProfile.quality, options = {}) {
  const mapper = actor?.getMapper?.();
  const imageData = mapper?.getInputData?.();
  const dimensions = imageData?.getDimensions?.();
  const spacing = imageData?.getSpacing?.();
  if (!mapper || !dimensions || !spacing) return;

  // The compatibility path uses float textures instead of norm16. WebGL2
  // alone does not guarantee that R32F supports linear filtering.
  if (!getRenderingCapabilities().floatLinear) {
    actor.getProperty().setInterpolationTypeToNearest();
  }

  // Match vtkOpenGLVolumeMapper's world bounds for oblique acquisitions.
  const bounds = imageData.getBounds?.();
  const diagonal = bounds?.length === 6 && bounds.every(Number.isFinite)
    ? Math.hypot(bounds[1]-bounds[0], bounds[3]-bounds[2], bounds[5]-bounds[4])
    : Math.hypot(...Array.from(dimensions, (n,i) => n*spacing[i]));
  // quality > 1 时加密采样；quality < 1 时拉大步长，显著降低核显压力。
  let sampleDistance = (spacing[0] + spacing[1] + spacing[2]) / 3;
  if (quality > 1) {
    sampleDistance /= 0.5 * quality ** 2;
  } else if (quality > 0 && quality < 1) {
    sampleDistance /= quality; // e.g. 0.5 → 2× 步长；0.25 → 4× 步长
  }
  // 按档位 + 目标 quality 限制每条射线上的最大采样数，避免核显 shader 超时。
  // 静止帧（still）允许比交互帧多采一些样，画面更干净（Slicer 也是交互粗、
  // 松手后用 Still 质量重绘）。
  // 最大采样数只做“别把 shader 跑爆”的上限；交互/静止用同一个上限，
  // 避免 sampleDistance 切到 still 档后 maxSamples 还停在交互档（会截断射线、
  // 3D 变空白并刷 "required steps > maximum" 警告）。
  const maxSamplesCap = gpuProfile.tier === 'high' ? 2200
    : gpuProfile.tier === 'medium' ? 1400
      : 700;

  const maxSamples = Math.min(maxSamplesCap, Math.ceil(diagonal / sampleDistance) + 1);
  sampleDistance = Math.max(sampleDistance, diagonal / Math.max(1, maxSamples - 1));
  mapper.setMaximumSamplesPerRay?.(maxSamples);
  mapper.setSampleDistance?.(sampleDistance);
  // 部分 VTK 版本支持自动调节；有则打开，进一步压峰值
  mapper.setAutoAdjustSampleDistances?.(true);
}

/** 静止帧用的 quality：比交互档更细，但仍在核显能单帧画完的范围内。 */
function stillVolumeQuality() {
  if (gpuProfile.tier === 'high') return 2.2;
  if (gpuProfile.tier === 'medium') return 1.8;
  return 0.7;
}

// ============================================================
// 默认 3D 外观（3D Slicer「不选预设」时的那套）
// ------------------------------------------------------------
// Slicer 开启 Volume Rendering 但没选预设时，会把 2D 的窗宽窗位/阈值抄成
// 灰度颜色函数 + 线性不透明度（见 vtkSlicerVolumeRenderingLogic 的
// SetWindowLevelToVolumeProp / SetThresholdToVolumeProp），可见范围整体作为
// 表面渲染。对配准 b0 这类「背景为 0、FOV 内就是脑」的数据特别合适。
// 我们这里对非 CT 数据默认用它，并且 2D 拖 W/L 后自动跟着重建。
// ============================================================

function volumeLooksLikeCT(volume = currentVolume) {
  const scalar = getVolumeScalarRange(volume);
  if (!scalar) return true;
  const modality = String(currentStudyMeta?.modality || '').toUpperCase();
  return modality === 'CT' || scalar.min <= -200 || (scalar.min < -20 && scalar.max >= 800);
}

function pickDefaultVolumeRenderingPreset(volume = currentVolume) {
  return volumeLooksLikeCT(volume) ? DEFAULT_VOLUME_PRESET : AUTO_VOLUME_PRESET;
}

/// 换新体数据时给一个合适的默认外观；用户在本卷里手动选过就不覆盖。
function ensureDefaultVolumeRenderingPreset() {
  if (!currentVolumeId) return;
  if (volumePresetDefaultForVolumeId === currentVolumeId) return;
  volumePresetDefaultForVolumeId = currentVolumeId;
  volumePresetUserChosen = false;
  activeVolumeRenderingPreset = pickDefaultVolumeRenderingPreset(currentVolume);
  syncVolumePresetSelect();
}

function currentVolumeDisplayVoi() {
  const axial = getAxialViewport();
  try {
    const props = axial?.getProperties?.() || {};
    const range = props.voiRange || props.VOIRange;
    if (range?.lower != null && range?.upper != null) {
      return { lower: range.lower, upper: range.upper };
    }
  } catch {
    /* ignore */
  }
  if (lastVoiRange?.lower != null && lastVoiRange?.upper != null) {
    return { lower: lastVoiRange.lower, upper: lastVoiRange.upper };
  }
  const scalar = getVolumeScalarRange(currentVolume);
  return scalar ? { lower: scalar.min, upper: scalar.max } : null;
}

function applyDefaultVolumeTransferFunction(actor) {
  if (!actor) return false;
  const property = actor.getProperty?.();
  const color = property?.getRGBTransferFunction?.(0);
  const opacity = property?.getScalarOpacity?.(0);
  if (!color || !opacity) return false;
  const voi = currentVolumeDisplayVoi();
  if (!voi || !Number.isFinite(voi.lower) || !Number.isFinite(voi.upper) || !(voi.upper > voi.lower)) {
    return false;
  }
  // 直接跟随 2D 窗宽窗位：黑点=window 下界、白点=window 上界；
  // 不透明度从窗口 35% 处开始、85% 处饱和——噪声被压掉，拖 W/L 3D 会立刻变。
  const lower = voi.lower;
  const upper = voi.upper;
  const span = upper - lower;
  const opacityStart = lower + span * 0.35;
  const opacityFull = lower + span * 0.85;

  color.removeAllPoints?.();
  color.addRGBPoint?.(lower, 0, 0, 0);
  color.addRGBPoint?.(upper, 1, 1, 1);

  opacity.removeAllPoints?.();
  opacity.addPoint?.(opacityStart, 0);
  opacity.addPoint?.(opacityFull, 1);
  opacity.addPoint?.(upper + Math.max(1e-3, span * 0.15), 1);

  property.setUseGradientOpacity?.(0, false);
  property.setInterpolationTypeToLinear?.();
  property.setShade?.(true);
  property.setAmbient?.(0.2);
  property.setDiffuse?.(0.8);
  property.setSpecular?.(0.1);
  property.setSpecularPower?.(10);
  actor.modified?.();
  return true;
}

/// W/L 变化后，如果 3D 外观是「默认」，重建 TF 并补一帧静止高质量。
function scheduleAutoVolumeTfRefresh() {
  if (activeVolumeRenderingPreset !== AUTO_VOLUME_PRESET) return;
  if (!hasData || !renderingEngine || !volume3DEnabled || !volume3dReady) return;
  if (autoVolumeTfTimer) clearTimeout(autoVolumeTfTimer);
  autoVolumeTfTimer = setTimeout(() => {
    autoVolumeTfTimer = 0;
    if (activeVolumeRenderingPreset !== AUTO_VOLUME_PRESET) return;
    const viewport3D = renderingEngine.getViewport(VIEWPORT_IDS.D3);
    const actor = getPrimaryVolumeActor(viewport3D);
    if (!actor) return;
    if (!applyDefaultVolumeTransferFunction(actor)) return;
    if (activeVolumeOpacityShift) shiftVolumeOpacityPoints(actor, activeVolumeOpacityShift);
    if (volumePointerDown) {
      safeRenderViewports([VIEWPORT_IDS.D3]);
      return;
    }
    setVolumeRenderingQuality(actor, stillVolumeQuality(), { still: true });
    volume3DQualityState.still =
      safeRenderViewports([VIEWPORT_IDS.D3], { onWebGlError: 'ignore' }) === true;
  }, 220);
}

function setVolumeOpacityShift(value, announce = true, options = {}) {
  if (!hasData || !renderingEngine || !volume3DEnabled) return;
  const nextShift = Math.max(-1000, Math.min(1000, Number(value) || 0));
  const viewport3D = renderingEngine.getViewport(VIEWPORT_IDS.D3);
  const actor = getPrimaryVolumeActor(viewport3D);
  if (!actor) return;

  // Slider only shifts the original CT transfer function, never the organ mask.
  if (nextShift === activeVolumeOpacityShift) {
    if (announce) setStatus(`3D 密度偏移: ${nextShift} HU`);
    return;
  }
  shiftVolumeOpacityPoints(actor, nextShift - activeVolumeOpacityShift);
  activeVolumeOpacityShift = nextShift;
  if (volumeShiftInput) volumeShiftInput.value = String(nextShift);
  if (volumeShiftValue) volumeShiftValue.value = String(nextShift);
  // 初始化降质重试时不要立刻拆除 3D
  if (!options.skipRender) {
    safeRenderViewports([VIEWPORT_IDS.D3], {
      onWebGlError: options.softRender ? 'throw' : 'disable3d',
    });
  }

  if (announce) {
    setStatus(`3D 密度偏移: ${nextShift} HU`);
  }
}

function syncVolumePresetSelect() {
  if (volumePresetSelect && VOLUME_RENDERING_PRESETS[activeVolumeRenderingPreset])
    volumePresetSelect.value = activeVolumeRenderingPreset;
  if (volumeBlendModeSelect && hasBlendMode(activeBlendMode))
    volumeBlendModeSelect.value = activeBlendMode;
  updateVolumePresetGridActive();
}

function volumePresetThumbUrl(name) {
  // 页面地址是 /cornerstone3d/index.html（宿主）或 /（本地 dist），相对路径都对
  return `presets/${name}.png`;
}

function populateVolumePresetControls() {
  const allPresets = [
    { name: AUTO_VOLUME_PRESET, label: AUTO_VOLUME_PRESET_LABEL },
  ].concat(VOLUME_PRESETS);
  if (volumePresetSelect && volumePresetSelect.options.length !== allPresets.length) {
    volumePresetSelect.innerHTML = '';
    allPresets.forEach((preset) => {
      const option = document.createElement('option');
      option.value = preset.name;
      option.textContent = preset.label;
      option.title = preset.name;
      volumePresetSelect.appendChild(option);
    });
  }
  if (volumeBlendModeSelect && volumeBlendModeSelect.options.length === 0) {
    [['composite', '合成'], ['mip', 'MIP'], ['minip', 'MinIP']].forEach(([value, text]) => {
      const option = document.createElement('option');
      option.value = value;
      option.textContent = text;
      volumeBlendModeSelect.appendChild(option);
    });
  }
  syncVolumePresetSelect();
}

function ensureVolumePresetPanel() {
  if (volumePresetPanel) return volumePresetPanel;
  const host = document.getElementById('container-3d');
  if (!host) return null;
  const panel = document.createElement('div');
  panel.id = 'volumePresetPanel';
  panel.className = 'volume-preset-panel';
  panel.hidden = true;

  const head = document.createElement('div');
  head.className = 'volume-preset-panel-head';
  const title = document.createElement('span');
  title.textContent = '3D 外观预设';
  const close = document.createElement('button');
  close.type = 'button';
  close.className = 'volume-preset-panel-close';
  close.title = '关闭';
  close.textContent = '×';
  close.addEventListener('click', () => setVolumePresetPanelOpen(false));
  head.appendChild(title);
  head.appendChild(close);
  panel.appendChild(head);

  const tabs = document.createElement('div');
  tabs.className = 'volume-categories';
  head.insertBefore(tabs,close);
  const grid = document.createElement('div');
  grid.className = 'volume-preset-grid';
  const gridPresets = [
    { name: AUTO_VOLUME_PRESET, label: AUTO_VOLUME_PRESET_LABEL, auto: true },
  ].concat(VOLUME_PRESETS);
  const categories = {
    '常用': ['Auto','CT-AAA2','CT-Bone','CT-Cardiac','CT-Lung','CT-Chest-Vessels','MR-Default','CT-MIP'],
    'CT 组织': ['CT-AAA','CT-AAA2','CT-Chest-Contrast-Enhanced','CT-Fat','CT-Lung','CT-Air','CT-Muscle','CT-Soft-Tissue','CT-MIP','CT-X-ray'],
    '心血管': gridPresets.filter(p => /Cardiac|Vessels|Arteries|Vasculature/.test(p.name)).map(p=>p.name),
    '骨骼': gridPresets.filter(p => /Bone|Skull/.test(p.name)).map(p=>p.name),
    'MR / 其他': gridPresets.filter(p => /^(MR|DTI|US)/.test(p.name)).map(p=>p.name),
    '全部': gridPresets.map(p=>p.name),
  };
  for (const [label,keys] of Object.entries(categories)) {
    const tab = document.createElement('button');
    tab.textContent = label;
    tab.type = 'button';
    tab.dataset.category = label;
    tab.onclick = () => {
      for (const b of tabs.children) b.setAttribute('aria-pressed',String(b === tab));
      for (const card of grid.children) {
        const index = keys.indexOf(card.dataset.preset);
        card.hidden = index < 0;
        card.style.order = index;
      }
      // Fit nine vascular previews on one row and balance ten tissue previews.
      grid.dataset.count = String(keys.length);
      grid.scrollTop = 0;
    };
    tabs.append(tab);
  }
  gridPresets.forEach((preset) => {
    const card = document.createElement('button');
    card.type = 'button';
    card.className = 'volume-preset-card';
    card.dataset.preset = preset.name;
    card.title = preset.auto ? preset.label : `${preset.name} · ${preset.label}`;
    const thumb = document.createElement('img');
    thumb.className = 'volume-preset-thumb';
    thumb.alt = preset.name;
    thumb.src = volumePresetThumbUrl(preset.name);
    thumb.draggable = false;
    card.appendChild(thumb);
    const name = document.createElement('span');
    name.className = 'volume-preset-name';
    name.textContent = preset.auto ? '跟随窗宽窗位' : preset.label;
    card.appendChild(name);
    card.setAttribute('aria-label',card.title);
    card.addEventListener('click', () => {
      setVolumeRenderingPresetFromUi(preset.name);
      updateVolumePresetGridActive();
    });
    grid.appendChild(card);
  });
  panel.appendChild(grid);
  tabs.firstElementChild.click();
  host.appendChild(panel);
  volumePresetPanel = panel;
  updateVolumePresetGridActive();
  return panel;
}

function updateVolumePresetGridActive() {
  if (!volumePresetPanel) return;
  volumePresetPanel.querySelectorAll('.volume-preset-card').forEach((card) => {
    const selected = card.dataset.preset === activeVolumeRenderingPreset;
    card.classList.toggle('active',selected);
    card.setAttribute('aria-pressed',String(selected));
  });
}

function setVolumePresetPanelOpen(open) {
  const next = !!open;
  const panel = ensureVolumePresetPanel();
  if (!panel) return;
  volumePresetPanelOpen = next;
  panel.hidden = !next;
  if (volumePresetGridButton) volumePresetGridButton.classList.toggle('active', next);
  if (next) {
    updateVolumePresetGridActive();
    const active = panel.querySelector('.volume-preset-card.active');
    if (active?.hidden) panel.querySelector('[data-category="全部"]').click();
    if (active) active.parentNode.scrollTop = Math.max(0,active.offsetTop-4);
  }
}

function toggleVolumePresetPanel() {
  setVolumePresetPanelOpen(!volumePresetPanelOpen);
}

function parsePresetNumbers(value) {
  return String(value || '')
    .trim()
    .split(/\s+/)
    .map((part) => Number(part))
    .filter((part) => Number.isFinite(part));
}

/**
 * 把 Slicer / VTK 的 volume property preset 写进 actor。
 * colorTransfer / scalarOpacity 字符串第一个数是数值个数，其后是
 * (标量, r, g, b) / (标量, alpha) 点；坐标就是标量本身（CT 即 HU），不做平移。
 * 颜色和不透明度用同一套坐标——和 3D Slicer 选预设一致（Shift=0）。
 */
function applyVolumePresetToActor(actor, preset) {
  if (!actor || !preset) return false;
  const property = actor.getProperty?.();
  if (!property) return false;
  const color = property.getRGBTransferFunction?.(0);
  const opacity = property.getScalarOpacity?.(0);
  if (!color || !opacity) return false;

  const ct = parsePresetNumbers(preset.colorTransfer);
  color.removeAllPoints?.();
  for (let i = 1; i + 3 < ct.length; i += 4) {
    color.addRGBPoint?.(ct[i], ct[i + 1], ct[i + 2], ct[i + 3]);
  }
  const so = parsePresetNumbers(preset.scalarOpacity);
  opacity.removeAllPoints?.();
  for (let i = 1; i + 1 < so.length; i += 2) {
    opacity.addPoint?.(so[i], so[i + 1]);
  }

  // vtk.js 只有梯度不透明度的 min/max 两端；Slicer 有几个预设是 3~5 个点，
  // 取首尾两点保留「从最小值起 / 到最大值止」的语义。
  const go = parsePresetNumbers(preset.gradientOpacity).slice(1);
  const pairs = [];
  for (let i = 0; i + 1 < go.length; i += 2) pairs.push([go[i], go[i + 1]]);
  if (pairs.length && property.setUseGradientOpacity) {
    const first = pairs[0];
    const last = pairs[pairs.length - 1];
    property.setUseGradientOpacity(0, true);
    property.setGradientOpacityMinimumValue?.(0, first[0]);
    property.setGradientOpacityMinimumOpacity?.(0, first[1]);
    property.setGradientOpacityMaximumValue?.(0, Math.max(last[0], first[0]));
    property.setGradientOpacityMaximumOpacity?.(0, last[1]);
  } else {
    property.setUseGradientOpacity?.(0, false);
  }

  if (preset.interpolation === '1') property.setInterpolationTypeToFastLinear?.();
  else property.setInterpolationTypeToLinear?.();

  property.setShade?.(preset.shade === '1');
  property.setAmbient?.(Number(preset.ambient) || 0);
  property.setDiffuse?.(Number(preset.diffuse) || 0);
  property.setSpecular?.(Number(preset.specular) || 0);
  property.setSpecularPower?.(Number(preset.specularPower) || 0);
  actor.modified?.();
  return true;
}

function hasBlendMode(mode) {
  return typeof mode === 'string' && Object.prototype.hasOwnProperty.call(BLEND_MODES, mode);
}

function applyVolumeBlendModeToViewport(viewport3D, mode) {
  if (!viewport3D) return false;
  const blend = hasBlendMode(mode) ? BLEND_MODES[mode] : BLEND_MODES.composite;
  // VolumeViewport3D.setBlendMode 是空实现（return null），直接设 mapper
  const actor = getPrimaryVolumeActor(viewport3D);
  const mapper = actor?.getMapper?.();
  if (!mapper?.setBlendMode) return false;
  mapper.setBlendMode(blend);
  actor.modified?.();
  return true;
}

// ==== 3D 标准视角 / 背景 / 静止帧质量 ====

function volumeWorldBounds(volume) {
  const dims = Array.from(volume?.dimensions || []).map(Number);
  if (dims.length < 3 || dims.some((d) => !Number.isFinite(d) || d < 1)) return null;
  const origin = volume.origin || [0, 0, 0];
  const direction = volume.direction || [1, 0, 0, 0, 1, 0, 0, 0, 1];
  const spacing = volume.spacing || [1, 1, 1];
  const min = [Infinity, Infinity, Infinity];
  const max = [-Infinity, -Infinity, -Infinity];
  [0, dims[0] - 1].forEach((i) => {
    [0, dims[1] - 1].forEach((j) => {
      [0, dims[2] - 1].forEach((k) => {
        const p = ijkToWorldAt(i, j, k, origin, direction, spacing);
        for (let a = 0; a < 3; a += 1) {
          if (p[a] < min[a]) min[a] = p[a];
          if (p[a] > max[a]) max[a] = p[a];
        }
      });
    });
  });
  if (!Number.isFinite(min[0])) return null;
  const center = [0, 1, 2].map((a) => (min[a] + max[a]) / 2);
  const radius = 0.5 * Math.hypot(max[0] - min[0], max[1] - min[1], max[2] - min[2]);
  return { min, max, center, radius };
}

/**
 * Cornerstone 把离屏 GL 画面 drawImage 到 3D 视口的 2D 画布上。
 * 画布设置了 width/height 后 2D context 的状态会重置（globalCompositeOperation
 * 回到 source-over）；全屏/改布局一 resize，后面每帧的 copy 就退化成叠加，
 * 旋转 3D 时会留下“一串脑”的残影（2026-12-15 用户截图）。
 * 这里给 context 的 drawImage 打一次补丁，每次拷贝前强制 copy——context 对象
 * 在 canvas resize 后仍是同一个，补丁不会丢。
 */
function ensureVolume3DCanvasCopyMode() {
  const d3El = document.getElementById('viewport-3d');
  const canvas = d3El?.querySelector?.('canvas');
  if (!canvas) return;
  let ctx = null;
  try {
    ctx = canvas.getContext('2d');
  } catch {
    return;
  }
  if (!ctx) return;
  if (typeof ctx.drawImage === 'function' && !ctx.__medclawCopyPatched) {
    const originalDrawImage = ctx.drawImage;
    ctx.drawImage = function patchedDrawImage(...args) {
      try {
        this.globalCompositeOperation = 'copy';
      } catch {
        /* ignore */
      }
      return originalDrawImage.apply(this, args);
    };
    ctx.__medclawCopyPatched = true;
  }
  try {
    if (ctx.globalCompositeOperation !== 'copy') {
      ctx.globalCompositeOperation = 'copy';
    }
  } catch {
    /* ignore */
  }
}

function applyVolume3DBackground() {
  const viewport3D = renderingEngine?.getViewport?.(VIEWPORT_IDS.D3);
  const renderer = viewport3D?.getRenderer?.();
  if (renderer) {
    try {
      // vtk.js Renderer 只有纯色背景：把清屏 alpha 设 0（OpenGL 的 clearColor
      // 带 alpha），3D 视口画布就能透出下面的 CSS 渐变。
      renderer.setBackground?.(0, 0, 0, 0);
    } catch {
      /* ignore */
    }
  }
  const d3El = document.getElementById('viewport-3d');
  if (!d3El) return;
  try {
    // 通用 Volume3D 视口构造时会给 element 写 inline background:#000，
    // 会盖住 CSS 渐变；这里清掉让它走 #viewport-3d 的 linear-gradient。
    d3El.style.background = '';
  } catch {
    /* ignore */
  }
  ensureVolume3DCanvasCopyMode();
}

/**
 * 3D Slicer 风格的标准视角：站在患者正前方略偏上、头朝上，并 fit 整个体。
 * Cornerstone 世界坐标是 LPS：-Y = 前（Anterior），+Z = 上（Superior）。
 */
function applyStandardVolume3DCamera(viewport3D) {
  if (!viewport3D?.setCamera) return false;
  const bounds = volumeWorldBounds(currentVolume);
  if (!bounds) return false;
  try {
    const dir = [0, -0.94, 0.34]; // focal → camera（现像相机方向）＝ 前方 + 略微上方
    const len = Math.hypot(dir[0], dir[1], dir[2]) || 1;
    const normal = [dir[0] / len, dir[1] / len, dir[2] / len];
    const distance = Math.max(bounds.radius * 4, 10);
    const focal = bounds.center;
    viewport3D.setCamera({
      focalPoint: focal,
      position: [
        focal[0] + normal[0] * distance,
        focal[1] + normal[1] * distance,
        focal[2] + normal[2] * distance,
      ],
      viewUp: [0, 0, 1],
      viewPlaneNormal: normal,
    });
    viewport3D.resetCamera?.({ resetPan: true, resetZoom: true, resetToCenter: true });
    applyVolume3DBackground();
    return true;
  } catch (error) {
    console.warn('3D 标准视角失败:', error);
    return false;
  }
}

function setVolume3DInteractiveQuality() {
  if (!volume3DQualityState.still) return;
  const viewport3D = renderingEngine?.getViewport?.(VIEWPORT_IDS.D3);
  const actor = getPrimaryVolumeActor(viewport3D);
  if (!actor) return;
  try {
    setVolumeRenderingQuality(actor, volume3DInteractiveQuality || gpuProfile.quality);
    volume3DQualityState.still = false;
  } catch (error) {
    console.warn('恢复 3D 交互档质量失败:', error);
  }
}

let volumeQualityBoundElements = null;
let volumePointerDown = false;

function bindVolume3DQualityEvents(viewport3D) {
  const el = viewport3D?.element;
  if (!el) return;
  if (!volumeQualityBoundElements) volumeQualityBoundElements = new WeakSet();
  if (volumeQualityBoundElements.has(el)) return;
  volumeQualityBoundElements.add(el);
  trackListener(el, 'pointerdown', () => { volumePointerDown = true; }, true);
  const finish = () => {
    if (!volumePointerDown) return;
    volumePointerDown = false;
    if (!volume3DQualityState.still) scheduleVolume3DStillRefine();
  };
  trackListener(window, 'pointerup', finish, true);
  trackListener(window, 'pointercancel', finish, true);
  trackListener(window, 'blur', finish);
  trackListener(el, Enums.Events.CAMERA_MODIFIED, () => {
    ensureVolume3DCanvasCopyMode();
    // Programmatic fits and resets are not gestures. A slow drag may pause
    // longer than the settle timer without actually releasing the pointer.
    if (!volumePointerDown) return;
    clearTimeout(volume3DStillTimer);
    setVolume3DInteractiveQuality();
  });
}

function scheduleVolume3DStillRefine(delay = 180) {
  if (volume3DStillTimer) clearTimeout(volume3DStillTimer);
  volume3DStillTimer = setTimeout(() => {
    volume3DStillTimer = 0;
    if (!volumePointerDown && !volume3DQualityState.still) refineVolume3DStill();
  }, delay);
}

function refineVolume3DStill() {
  if (!volume3DEnabled || !hasData || !renderingEngine) return;
  if (currentViewerLayout !== 'four' && currentViewerLayout !== '3d') return;
  const container = document.getElementById('container-3d');
  if (container && container.offsetParent === null) return;
  const viewport3D = renderingEngine.getViewport(VIEWPORT_IDS.D3);
  const actor = getPrimaryVolumeActor(viewport3D);
  if (!actor) return;
  try {
    setVolumeRenderingQuality(actor, stillVolumeQuality(), { still: true });
    const rendered = safeRenderViewports([VIEWPORT_IDS.D3], { onWebGlError: 'ignore' });
    volume3DQualityState.still = rendered === true;
  } catch (error) {
    console.warn('3D 静止帧高质量渲染失败:', error);
    volume3DQualityState.still = false;
  }
}

/// 3D 外观下拉框。四视图里的 3D 视口是点击后才挂载的，所以先把选择记到
/// activeVolumeRenderingPreset，等 setupVolume3DViewport 挂完会按它应用。
function setVolumeRenderingPresetFromUi(name) {
  const presetConfig = VOLUME_RENDERING_PRESETS[name];
  if (!presetConfig) return;
  volumePresetUserChosen = true;
  activeVolumeRenderingPreset = name;
  syncVolumePresetSelect();
  const viewport3D = renderingEngine?.getViewport?.(VIEWPORT_IDS.D3);
  if (!hasData || !renderingEngine || !volume3DEnabled || !viewport3D) {
    setStatus(`3D 外观：${presetConfig.label}（切到「MPR + 3D」后生效）`);
    return;
  }
  applyVolumeRenderingPreset(name, true);
}

function setVolumeBlendModeFromUi(mode) {
  if (!hasBlendMode(mode)) return;
  activeBlendMode = mode;
  if (volumeBlendModeSelect) volumeBlendModeSelect.value = mode;
  if (!hasData || !renderingEngine || !volume3DEnabled) return;
  const viewport3D = renderingEngine.getViewport(VIEWPORT_IDS.D3);
  if (!viewport3D) return;
  if (!applyVolumeBlendModeToViewport(viewport3D, mode)) return;
  safeRenderViewports([VIEWPORT_IDS.D3], { onWebGlError: 'ignore' });
  if (mode === 'mip') setStatus('3D 混合模式：最大密度投影 (MIP)');
  else if (mode === 'minip') setStatus('3D 混合模式：最小密度投影 (MinIP)');
  else setStatus('3D 混合模式：合成');
}

async function applyVolumeRenderingPreset(
  presetName,
  announce = true,
  quality = volume3DInteractiveQuality || gpuProfile.quality,
  options = {}
) {
  const presetConfig = VOLUME_RENDERING_PRESETS[presetName];
  const presetDef = VOLUME_PRESET_MAP[presetName];
  const isAuto = presetName === AUTO_VOLUME_PRESET;
  if (!hasData || !renderingEngine || !presetConfig || (!presetDef && !isAuto) || !volume3DEnabled) return;

  const viewport3D = renderingEngine.getViewport(VIEWPORT_IDS.D3);
  if (!viewport3D) return;
  const softRender = !!options.softRender;
  const skipRender = !!options.skipRender;

  try {
    activeVolumeRenderingPreset = presetName;
    syncVolumePresetSelect();
    const actor = getPrimaryVolumeActor(viewport3D);
    resetMaskVolumeDim();
    activeVolumeOpacityShift = 0;
    if (actor && currentVolumeLooksLikeLabelmap()) {
      // 原图本身即分割标签图时，3D 同样走面绘制，不再画体渲染转移函数。
      if (volumeShiftInput) volumeShiftInput.value = '0';
      if (volumeShiftValue) volumeShiftValue.value = '0';
    } else if (actor && isLocalNpyVolume()) {
      applyAbdomenOverlayVolumeTf(actor);
      if (volumeShiftInput) volumeShiftInput.value = '0';
      if (volumeShiftValue) volumeShiftValue.value = '0';
    } else if (actor) {
      if (isAuto) {
        // 3D Slicer「不选预设」时的默认外观：灰度 + 跟随 2D 窗宽窗位的线性不透明度
        applyDefaultVolumeTransferFunction(actor);
      } else {
        // 直接写 Slicer presets.xml 的 color/opacity/gradient/shading 全套，
        // 不做偏移（Slicer 预设在 Shift=0 才是设计效果）。
        applyVolumePresetToActor(actor, presetDef);
      }
      if (volumeShiftInput) volumeShiftInput.value = '0';
      if (volumeShiftValue) volumeShiftValue.value = '0';
    }
    const useStill = !skipRender && !softRender && !volumePointerDown;
    if (actor) {
      setVolumeRenderingQuality(actor, useStill ? stillVolumeQuality() : quality);
      applyVolumeBlendModeToViewport(viewport3D, activeBlendMode);
    }
    volume3DQualityState.still = useStill;
    if (!skipRender) {
      safeRenderViewports([VIEWPORT_IDS.D3], {
        onWebGlError: softRender ? 'throw' : 'disable3d',
      });
      if (!softRender && !useStill) scheduleVolume3DStillRefine();
    }
    syncMaskSurfaces();

    if (announce) {
      setStatus(`3D 外观：${presetConfig.label}（${presetName}）`);
    }
  } catch (error) {
    console.warn('应用 3D 预设失败:', error);
    if (softRender) {
      throw error;
    }
    if (isWebGlRenderError(error)) {
      disableVolume3D(error.message || '应用 3D 预设时 WebGL 异常');
    }
  }
}

function setBlendMode(mode) {
  if (!hasData || !renderingEngine || !volume3DEnabled) return;
  if (hasBlendMode(mode)) activeBlendMode = mode;
  if (volumeBlendModeSelect && hasBlendMode(activeBlendMode))
    volumeBlendModeSelect.value = activeBlendMode;
  const viewport3D = renderingEngine.getViewport(VIEWPORT_IDS.D3);
  if (!viewport3D) return;
  try {
    applyVolumeBlendModeToViewport(viewport3D, activeBlendMode);
    safeRenderViewports([VIEWPORT_IDS.D3]);
  } catch (error) {
    console.warn('应用 3D 混合模式失败:', error);
    if (isWebGlRenderError(error)) {
      disableVolume3D(error.message || '应用 3D 混合模式时 WebGL 异常');
    }
  }
}

// ============================================================
// 重置
// ============================================================
// 清除所有测量标注（距离 / 角度）。复位视图时一并清掉，
// 否则画过的测量线会留在视口里。
function clearAllMeasurements() {
  let removedCount = 0;
  try {
    const annotations = csAnnotation.state.getAllAnnotations() || [];
    removedCount = annotations.length;
    if (removedCount > 0) {
      csAnnotation.state.removeAllAnnotations();
    }
  } catch (error) {
    console.warn('清除测量标注失败:', error);
    return 0;
  }
  if (removedCount > 0) {
    // removeAllAnnotations 会触发 ANNOTATION_REMOVED，标注渲染层自己删 SVG；
    // 这里再补一次渲染，避免某些视口残留到下一帧。
    try { safeRenderViewports(); } catch { /* ignore */ }
  }
  return removedCount;
}

function resetViews() {
  if (!renderingEngine || !hasData) return;

  const clearedMeasurements = clearAllMeasurements();

  const axial = getAxialViewport();
  if (isStackViewport(axial)) {
    resetViewportCamera(axial);
    applyPresetToViewports(activePreset || 'soft');
    try { axial.render(); } catch { /* ignore */ }
    refreshHud();
    if (clearedMeasurements > 0) {
      setStatus(`视图已重置，已清除 ${clearedMeasurements} 个测量标注`);
    }
    return;
  }

  const toolGroup2D = ToolGroupManager.getToolGroup(TOOL_GROUP_2D);
  const crosshairsInstance = toolGroup2D?.getToolInstance(CrosshairsTool.toolName);
  if (crosshairsEnabled && crosshairsInstance) {
    // CrosshairsTool resets all linked MPR cameras and its center in one pass.
    crosshairsInstance.resetCrosshairs();
  } else {
    resetVolumeViewportCameras();
  }

  if (volume3DEnabled) {
    const viewport3D = renderingEngine.getViewport(VIEWPORT_IDS.D3);
    try {
      // 复位视图连 3D 也回到标准患者视角（正前略偏上、头朝上）并 fit
      if (!applyStandardVolume3DCamera(viewport3D)) viewport3D?.resetCamera?.();
    } catch (error) {
      console.warn('3D 相机重置失败:', error);
    }
  }

  applyPresetToViewports('soft');
  setStatus(clearedMeasurements > 0
    ? `视图已重置，已清除 ${clearedMeasurements} 个测量标注`
    : '视图已重置');
}

// ============================================================
// 十字线开关
// ============================================================
let crosshairsEnabled = false;
function toggleCrosshairs() {
  setActiveMouseTool(activeMouseTool === 'cross' ? 'pan' : 'cross');
}

// ============================================================
// 窗口 resize 处理
// ============================================================
function handleResize() {
  ensureVolume3DCanvasCopyMode();
  fitEnabledViewports();
}

function releaseStuckPointer() {
  const opts = { bubbles: true, cancelable: true, view: window };
  try { window.dispatchEvent(new PointerEvent('pointerup', opts)); } catch { /* ignore */ }
  try { window.dispatchEvent(new MouseEvent('mouseup', opts)); } catch { /* ignore */ }
  try { window.dispatchEvent(new MouseEvent('mouseleave', opts)); } catch { /* ignore */ }
}

let resumeInteractionTimer = 0;
function resumeInteraction(reason = '') {
  if (resumeInteractionTimer) {
    clearTimeout(resumeInteractionTimer);
  }
  resumeInteractionTimer = setTimeout(() => {
    resumeInteractionTimer = 0;
    resumeInteractionNow(reason);
  }, 80);
}

function resumeInteractionNow(reason = '') {
  if (typeof document !== 'undefined' && document.hidden) return;
  if (!hasData || !renderingEngine) return;
  releaseStuckPointer();
  try {
    setActiveMouseTool(activeMouseTool || 'wwwc');
  } catch (error) {
    console.warn('唤醒后重绑工具失败:', error);
  }
  try {
    resizeEngineIfNeeded();
  } catch (error) {
    console.warn('唤醒后 resize 失败:', error);
    if (isWebGlRenderError(error)) {
      disableVolume3D(error.message || '唤醒后 WebGL 异常');
      return;
    }
  }
  const rendered = safeRenderViewports();
  if (!rendered && hasData && currentVolumeId) {
    recoverMprRendering(reason || '唤醒后交互恢复').catch((error) => {
      console.error('唤醒后恢复失败:', error);
    });
    return;
  }
  scheduleSourcePreview();
  refreshHud();
}

function bindIdleResume() {
  const onWake = (event) => {
    if (event?.type === 'visibilitychange' && document.hidden) return;
    resumeInteraction(event?.type || 'wake');
  };
  trackListener(document, 'visibilitychange', onWake);
  trackListener(window, 'pageshow', onWake);
  trackListener(window, 'focus', onWake);
  trackListener(window, 'pointerup', () => {}, { capture: true });
  const bindCanvasLost = (canvas) => {
    if (!canvas || canvas.dataset.medclawLostBound === '1') return;
    canvas.dataset.medclawLostBound = '1';
    canvas.addEventListener('webglcontextlost', (event) => {
      event.preventDefault?.();
      console.warn('WebGL 上下文丢失', canvas.id || canvas.className);
      resumeInteraction('webglcontextlost');
    }, false);
    canvas.addEventListener('webglcontextrestored', () => {
      resumeInteraction('webglcontextrestored');
    }, false);
  };
  const scanCanvases = () => {
    document.querySelectorAll('.viewport-element canvas, canvas').forEach(bindCanvasLost);
  };
  scanCanvases();
  const observer = new MutationObserver(scanCanvases);
  observer.observe(document.body, { childList: true, subtree: true });
  domCleanups.push(() => observer.disconnect());
}

// ============================================================
// 解析 + 排序 DICOM 文件（并行批量读完整文件）
// ============================================================
async function sortDicomFiles(files) {
  const dicomParser = (await import('dicom-parser')).default;
  const fileArray = Array.from(files);
  // Keep the FileReader fan-out small. Chromium can leave a large batch of
  // local FileReaders pending when hundreds of CT slices are opened at once.
  const BATCH = 10;
  const allInfos = [];

  for (let i = 0; i < fileArray.length; i += BATCH) {
    const batch = fileArray.slice(i, i + BATCH);

    const batchResults = await Promise.all(
      batch.map(async (file) => {
        try {
          // Sorting only needs the DICOM header. Reading the complete pixel
          // payload here blocks the main thread on large slices; Cornerstone's
          // image loader will retrieve the full file when the volume is ready.
          const arrayBuffer = await readFileAsArrayBuffer(file.slice(0, 256 * 1024));
          const byteArray = new Uint8Array(arrayBuffer);
          // Stop at Pixel Data: headers are complete long before the payload.
          const dataset = dicomParser.parseDicom(byteArray, {
            untilTag: 'x7fe00010',
          });

          const seriesUID = getTagValue(dataset, 'x0020000e', `unknown_${file.name}`);
          const instanceNumber = parseInt(getTagValue(dataset, 'x00200013', '0'), 10) || 0;
          const sliceLocation = parseFloat(getTagValue(dataset, 'x00201041', 'NaN'));
          const imagePosition = getTagValue(dataset, 'x00200032', '');
          const imageOrientation = getTagValue(dataset, 'x00200037', '');
          const sopUID = getTagValue(dataset, 'x00080018', '');
          const tags = collectDicomTags(dataset);

          let positionValue = sliceLocation;
          if (isNaN(positionValue) && imagePosition) {
            const posParts = imagePosition.split('\\').map(Number);
            const orientParts = imageOrientation ? imageOrientation.split('\\').map(Number) : [1, 0, 0, 0, 1, 0];
            if (posParts.length >= 3 && orientParts.length >= 6) {
              const normal = [
                orientParts[1] * orientParts[5] - orientParts[2] * orientParts[4],
                orientParts[2] * orientParts[3] - orientParts[0] * orientParts[5],
                orientParts[0] * orientParts[4] - orientParts[1] * orientParts[3],
              ];
              positionValue = posParts[0] * normal[0] + posParts[1] * normal[1] + posParts[2] * normal[2];
            }
          }
          if (isNaN(positionValue)) positionValue = instanceNumber;

          return {
            file,
            seriesUID,
            instanceNumber,
            positionValue,
            sopUID,
            tags,
            patientName: getTagValue(dataset, 'x00100010', ''),
            patientSex: getTagValue(dataset, 'x00100040', ''),
            patientAge: getTagValue(dataset, 'x00101010', ''),
            modality: getTagValue(dataset, 'x00080060', ''),
            studyDate: getTagValue(dataset, 'x00080020', ''),
            studyDescription: getTagValue(dataset, 'x00081030', ''),
            seriesDescription: getTagValue(dataset, 'x0008103e', ''),
            protocolName: getTagValue(dataset, 'x00181030', ''),
            accessionNumber: getTagValue(dataset, 'x00080050', ''),
            seriesNumber: getTagValue(dataset, 'x00200011', ''),
            sliceThickness: getTagValue(dataset, 'x00180050', ''),
            rows: getTagValue(dataset, 'x00280010', ''),
            columns: getTagValue(dataset, 'x00280011', ''),
            imageOrientation,
          };
        } catch (err) {
          const msg = err?.message || err?.toString() || 'unknown error';
          console.warn(`无法解析 ${file.name}: ${msg}`);
          return null;
        }
      })
    );

    allInfos.push(...batchResults.filter(Boolean));
    setStatus(`解析进度: ${Math.min(i + BATCH, fileArray.length)}/${fileArray.length}`);
  }

  if (allInfos.length === 0) return [];

  // 按 seriesUID 分组
  const groups = {};
  for (const info of allInfos) {
    if (!groups[info.seriesUID]) groups[info.seriesUID] = [];
    groups[info.seriesUID].push(info);
  }

  // 取文件最多的系列，按 positionValue 排序
  const bestSeries = Object.values(groups).sort((a, b) => b.length - a.length)[0];
  bestSeries.sort((a, b) => a.positionValue - b.positionValue);

  return bestSeries;
}

// ============================================================
// 文件选择处理（支持文件选择器 + 文件夹选择器）
// ============================================================
async function loadFromHostEntries(entries) {
  const list = Array.isArray(entries) ? entries : [];
  if (!list.length) throw new Error('没有可读取的影像文件');
  currentLabelmap = null;
  setMaskItems([]);
  if (list.some((entry) => isVolumeFile({ name: entry.name || entry.url || '' }))) {
    const files = list.map((entry) => ({
      name: entry.name || entry.url || 'volume',
      relativePath: entry.relativePath,
      url: entry.url,
      role: entry.role || (isNiftiMaskName(entry.name || '') ? 'mask' : 'image'),
      __medclawSourceUrl: absoluteUrl(entry.url),
      // 宿主（ViewerHost）按掩膜文件对号下发的标签表，别在这里丢掉
      labels: entry.labels,
    }));
    const { images: volumeImages, masks: volumeMasks } = splitNiftiFiles(files);
    const volumeFile = volumeImages[0] || volumeMasks[0];
    if (!volumeFile) throw new Error('没有可显示的原图或分割文件');
    const loading = loadVolumeFile(volumeFile);
    const token = dataLoadToken;
    await loading;
    if (!isLoadTokenCurrent(token)) return;
    startLayers(volumeFile.name,volumeImages.slice(1));
    const extraMasks = volumeMasks.filter((file) => file !== volumeFile);
    const maskFiles = extraMasks.length ? extraMasks : (isNiftiMaskFile(volumeFile) ? [volumeFile] : []);
    if (maskFiles.length) {
      setStatus('正在按体素 ID 拆分器官 Mask...');
      const loadedMasks = await loadNiftiMaskFiles(maskFiles);
      if (currentVolume)
        resampleLabelmapToVolume(currentVolume);
      const layers = currentVolume?.dimensions?.[2]
        || currentSliceInfos.length
        || currentLabelmap?.nz;
      if (loadedMasks.length)
        setStatus(
          `已识别 ${loadedMasks.length} 个器官，与原图同网格 ${layers} 层`,
          'success'
        );
      scheduleMaskOverlay();
    }
    return;
  }
  const cacheManager = cornerstoneDICOMImageLoader.wadouri.dataSetCacheManager;
  const infos = [];
  for (let i = 0; i < list.length; i += 1) {
    const entry = list[i];
    const url = absoluteUrl(entry.url);
    const imageId = `wadouri:${url}`;
    setStatus(`正在读取影像 ${i + 1}/${list.length}...`);
    try {
      const loadPromise = cacheManager.load(url, undefined, imageId);
      loadPromise.catch(() => {});
      await withTimeout(loadPromise, 30000, `读取超时: ${entry.name || url}`);
      const dataSet = cacheManager.get(url);
      if (!dataSet) continue;
      const instanceNumber = parseInt(getTagValue(dataSet, 'x00200013', '0'), 10) || (i + 1);
      const sliceLocation = parseFloat(getTagValue(dataSet, 'x00201041', 'NaN'));
      infos.push({
        imageId,
        file: { name: entry.name || `image-${i}.dcm` },
        seriesUID: getTagValue(dataSet, 'x0020000e', `unknown_${i}`),
        instanceNumber,
        positionValue: Number.isNaN(sliceLocation) ? instanceNumber : sliceLocation,
        sopUID: getTagValue(dataSet, 'x00080018', ''),
        tags: collectDicomTags(dataSet),
        patientName: getTagValue(dataSet, 'x00100010', ''),
        patientSex: getTagValue(dataSet, 'x00100040', ''),
        patientAge: getTagValue(dataSet, 'x00101010', ''),
        modality: getTagValue(dataSet, 'x00080060', ''),
        studyDate: getTagValue(dataSet, 'x00080020', ''),
        studyDescription: getTagValue(dataSet, 'x00081030', ''),
        seriesDescription: getTagValue(dataSet, 'x0008103e', ''),
        protocolName: getTagValue(dataSet, 'x00181030', ''),
        accessionNumber: getTagValue(dataSet, 'x00080050', ''),
        seriesNumber: getTagValue(dataSet, 'x00200011', ''),
        sliceThickness: getTagValue(dataSet, 'x00180050', ''),
        rows: getTagValue(dataSet, 'x00280010', ''),
        columns: getTagValue(dataSet, 'x00280011', ''),
        imageOrientation: getTagValue(dataSet, 'x00200037', ''),
      });
    } catch (error) {
      console.warn('主机影像读取失败:', entry, error);
    }
  }
  if (!infos.length) throw new Error('无法读取任何 DICOM 元数据');
  const groups = {};
  for (const info of infos) {
    if (!groups[info.seriesUID]) groups[info.seriesUID] = [];
    groups[info.seriesUID].push(info);
  }
  const bestSeries = Object.values(groups).sort((a, b) => b.length - a.length)[0];
  bestSeries.sort((a, b) => a.positionValue - b.positionValue);
  await loadDicomData(bestSeries);
}

window.__medclawLoadFromHostEntries = (entries) =>
  loadFromHostEntries(entries).catch((error) => {
    console.error(error);
    setStatus(error?.message || String(error), 'error');
    throw error;
  });

async function handleFileSelect(event) {
  const input = event?.target;
  const files = input?.files;
  if (!files || files.length === 0) return;

  const selectedFiles = Array.from(files);
  const { images: volumeImages, masks: volumeMasks, volumes: volumeFiles } = splitNiftiFiles(selectedFiles);
  currentLabelmap = null;
  setMaskItems([]);

  setStatus(`正在解析 ${files.length} 个文件...`);
  if (fileInfo) fileInfo.textContent = `${files.length} 个文件`;

  try {
    if (volumeFiles.length > 0) {
      const volumeFile = volumeImages[0] || volumeMasks[0];
      if (!volumeFile) {
        throw new Error('没有可显示的原图或分割文件');
      }
      const loading = loadVolumeFile(volumeFile);
      const token = dataLoadToken;
      await loading;
      if (!isLoadTokenCurrent(token)) return;
      startLayers(volumeFile.name,volumeImages.slice(1));
      const maskFiles = volumeMasks.filter((file) => file !== volumeFile);
      const extraMasks = maskFiles.length ? maskFiles : (isNiftiMaskFile(volumeFile) ? [volumeFile] : []);
      if (extraMasks.length) {
        setStatus('正在按体素 ID 拆分器官 Mask...');
        const loadedMasks = await loadNiftiMaskFiles(extraMasks);
        if (loadedMasks.length)
          setStatus(`已识别 ${loadedMasks.length} 个器官（相同体素 ID 为同一器官）`, 'success');
        else
          setStatus('已加载原图，但未找到非零器官 ID', 'error');
      }
      return;
    }

    const sortedSeries = await sortDicomFiles(files);
    if (sortedSeries.length === 0) {
      setStatus('错误: 无法解析任何DICOM文件', 'error');
      return;
    }

    if (fileInfo) fileInfo.textContent = `${sortedSeries.length} 张有效切片`;
    setStatus(`找到系列，共 ${sortedSeries.length} 层`);

    await loadDicomData(sortedSeries);
  } catch (err) {
    console.error('加载失败:', err);
    setStatus(`加载失败: ${err.message}`, 'error');
    if (fileInfo) fileInfo.textContent = '加载出错';
  } finally {
    // 允许再次选择/拖入同一个文件触发 change
    if (input) input.value = '';
  }
}

// ============================================================
// 事件绑定
// ============================================================
// ============================================================
// 侧栏抽屉（右侧影像元数据 / 窄宿主左侧图像栏）
// ------------------------------------------------------------
// 右侧 DICOM Tags / NIfTI 元数据默认收起，用顶栏「元数据」按钮或全屏工具栏
// 里的 #btnMetadata 打开为浮层抽屉，不再常驻占掉视口宽度。
// ============================================================
function setDrawer(side) {
  const current = document.body.dataset.drawer || '';
  const next = side && side !== current ? side : '';
  if (next) document.body.dataset.drawer = next;
  else delete document.body.dataset.drawer;
  for (const key of ['left', 'right']) {
    document.getElementById('toggle-' + key)?.setAttribute('aria-expanded', String(next === key));
  }
  const metaButton = document.getElementById('btnMetadata');
  if (metaButton) {
    metaButton.setAttribute('aria-expanded', String(next === 'right'));
    metaButton.classList.toggle('active', next === 'right');
  }
  if (next === 'right') {
    renderTagList(document.getElementById('tagFilter')?.value || '');
  }
  scheduleSourcePreview();
}

function toggleDrawer(side) {
  setDrawer(document.body.dataset.drawer === side ? '' : side);
}

function bindEvents() {
  if (!fileInput) {
    throw new Error('未找到 #fileInput，无法绑定导入事件（请确认页面已包含导入控件）');
  }

  // 文件选择
  trackListener(fileInput, 'change', handleFileSelect);

  // 文件夹选择（webkitdirectory）
  const folderInput =
    (rootEl && rootEl.querySelector?.('#folderInput')) ||
    document.getElementById('folderInput');
  if (folderInput) {
    trackListener(folderInput, 'change', handleFileSelect);
  }

  // 窗宽窗位预设按钮
  const presetRoot = rootEl || document;
  presetRoot.querySelectorAll('.preset-btn').forEach((btn) => {
    trackListener(btn, 'click', () => {
      const preset = btn.dataset.preset;
      if (preset && PRESETS[preset]) applyPresetToViewports(preset);
    });
  });

  // Range controls can emit several inputs before one frame. Apply only the
  // latest shift, and flush on change so keyboard and pointer release agree.
  let shiftFrame = 0;
  trackListener(volumeShiftInput, 'input', () => {
    if (shiftFrame) return;
    shiftFrame = requestAnimationFrame(() => {
      shiftFrame = 0;
      setVolumeOpacityShift(volumeShiftInput.value, false);
    });
  });
  trackListener(volumeShiftInput, 'change', () => {
    cancelAnimationFrame(shiftFrame);
    shiftFrame = 0;
    setVolumeOpacityShift(volumeShiftInput.value);
  });
  domCleanups.push(() => cancelAnimationFrame(shiftFrame));
  populateVolumePresetControls();
  if (volumePresetSelect) {
    trackListener(volumePresetSelect, 'change', () =>
      setVolumeRenderingPresetFromUi(volumePresetSelect.value));
  }
  if (volumeBlendModeSelect) {
    trackListener(volumeBlendModeSelect, 'change', () =>
      setVolumeBlendModeFromUi(volumeBlendModeSelect.value));
  }
  if (volumePresetGridButton) {
    trackListener(volumePresetGridButton, 'click', (event) => {
      event.stopPropagation();
      toggleVolumePresetPanel();
    });
  }
  // 点面板外区域收起缩略图面板（点按钮/面板内部不关）
  trackListener(document, 'pointerdown', (event) => {
    if (!volumePresetPanelOpen || !event.target?.closest) return;
    if (event.target.closest('#volumePresetPanel, #volumePresetGridBtn')) return;
    setVolumePresetPanelOpen(false);
  });

  trackListener(btnReset, 'click', resetViews);

  if (btnFullscreen) {
    trackListener(btnFullscreen, 'click', toggleViewerFullscreen);
  }
  trackListener(document, 'keydown', (event) => {
    if (event.key !== 'Escape') return;
    if (document.body.dataset.drawer) {
      event.preventDefault();
      setDrawer('');
      return;
    }
    if (displayLayers.close()) {
      event.preventDefault();
      return;
    }
    if (volumePresetPanelOpen) {
      event.preventDefault();
      setVolumePresetPanelOpen(false);
      return;
    }
    if (!isViewerFullscreen()) return;
    event.preventDefault();
    setViewerFullscreen(false);
  });

  const toolbarRoot = (rootEl && rootEl.querySelector?.('#toolbar')) || document.getElementById('toolbar');
  toolbarRoot?.querySelectorAll?.('[data-tool]')?.forEach((btn) => {
    trackListener(btn, 'click', () => setActiveMouseTool(btn.getAttribute('data-tool')));
  });

  ensureMaskColorPopover();
  const maskList = document.getElementById('maskList');
  if (maskList) {
    trackListener(maskList, 'click', (event) => {
      const actionEl = event.target?.closest?.('[data-mask-action]');
      const card = event.target?.closest?.('.mask-card');
      if (!card) return;
      const id = card.dataset.maskId;
      const action = actionEl?.getAttribute?.('data-mask-action');
      if (action === 'visible') {
        event.stopPropagation();
        setMaskVisible(id, actionEl.checked);
        return;
      }
      if (action === 'pick-color') {
        event.preventDefault();
        event.stopPropagation();
        showMaskColorPopover(actionEl, id);
        return;
      }
      if (action === 'apply-color' || action === 'opacity' || action === 'noop') {
        event.stopPropagation();
        return;
      }
      hideMaskColorPopover();
      jumpToMask(id);
    });
    trackListener(maskList, 'change', (event) => {
      const actionEl = event.target?.closest?.('[data-mask-action]');
      const card = event.target?.closest?.('.mask-card');
      if (!actionEl || !card) return;
      event.stopPropagation();
      const id = card.dataset.maskId;
      const action = actionEl.getAttribute('data-mask-action');
      if (action === 'visible') setMaskVisible(id, actionEl.checked);
      if (action === 'opacity') setMaskOpacity(id, actionEl.value, false);
    });
    trackListener(maskList, 'input', (event) => {
      const actionEl = event.target?.closest?.('[data-mask-action="opacity"]');
      const card = event.target?.closest?.('.mask-card');
      if (!actionEl || !card) return;
      event.stopPropagation();
      setMaskOpacity(card.dataset.maskId, actionEl.value, false);
    });
  }
  trackListener(document, 'click', (event) => {
    if (event.target?.closest?.('.mask-color-popover') || event.target?.closest?.('[data-mask-action="pick-color"]')) {
      return;
    }
    hideMaskColorPopover();
  });
  const showAll = document.getElementById('maskShowAll');
  if (showAll) {
    trackListener(showAll, 'change', () => setAllMasksVisible(showAll.checked));
  }
  renderMaskList();

  const tagFilter = document.getElementById('tagFilter');
  if (tagFilter) {
    trackListener(tagFilter, 'input', () => renderTagList(tagFilter.value));
  }
  const tagList = document.getElementById('tagList');
  if (tagList) {
    trackListener(tagList, 'dblclick', (event) => {
      const row = event.target?.closest?.('.tagrow');
      if (!row || row.dataset.tagIndex == null) return;
      const kw = document.getElementById('tagFilter')?.value || '';
      const visible = currentDicomTags.filter((tag) => {
        if (!String(kw).trim()) return true;
        const needle = String(kw).trim().toLowerCase();
        return `${tag.id} ${tag.keyword} ${tag.value}`.toLowerCase().includes(needle);
      });
      openTagDetail(visible[Number(row.dataset.tagIndex)]);
    });
  }

  trackListener(document.getElementById('btnCinePrev'), 'click', () => {
    const axial = getAxialViewport();
    jumpToSlice(currentSliceIndex(axial) - 1);
  });
  trackListener(document.getElementById('btnCineNext'), 'click', () => {
    const axial = getAxialViewport();
    jumpToSlice(currentSliceIndex(axial) + 1);
  });
  trackListener(document.getElementById('btnCinePlay'), 'click', toggleCine);
  trackListener(document.getElementById('btnCineLoop'), 'click', (event) => {
    cineLoop = !cineLoop;
    event.currentTarget.classList.toggle('active', cineLoop);
    event.currentTarget.setAttribute('aria-checked', cineLoop ? 'true' : 'false');
  });
  const fpsInput = document.getElementById('cineFpsInput');
  trackListener(fpsInput, 'change', applyCineFps);
  trackListener(fpsInput, 'blur', applyCineFps);
  trackListener(fpsInput, 'keydown', (event) => {
    if (event.key === 'Enter') {
      event.preventDefault();
      applyCineFps();
      event.currentTarget.blur();
    }
  });

  document.querySelectorAll('.viewport-container').forEach((vp) => {
    trackListener(vp, 'click', () => {
      document.querySelectorAll('.viewport-container').forEach((el) => el.classList.remove('active-vp'));
      vp.classList.add('active-vp');
    });
  });

  trackListener(document.getElementById('viewport-3d'), Enums.Events.IMAGE_RENDERED, onMaskSurfaceRendered);
  window.__medclawRequestLayout = setViewerLayout;
  window.__medclawVolume3DState = () => {
    const viewport3D = renderingEngine?.getViewport?.(VIEWPORT_IDS.D3);
    const actor = getPrimaryVolumeActor(viewport3D);
    const mapper = actor?.getMapper?.();
    const property = actor?.getProperty?.();
    const camera = viewport3D?.getCamera?.() || viewport3D?.getVtkActiveCamera?.()?.get?.();
    const colorFun = property?.getRGBTransferFunction?.(0);
    const opacityFun = property?.getScalarOpacity?.(0);
    return {
      enabled: volume3DEnabled,
      viewport: !!viewport3D,
      preset: activeVolumeRenderingPreset,
      blendMode: activeBlendMode,
      still: volume3DQualityState.still,
      interactiveQuality: volume3DInteractiveQuality,
      sampleDistance: mapper?.getSampleDistance?.(),
      maxSamplesPerRay: mapper?.getMaximumSamplesPerRay?.(),
      colorRange: colorFun?.getRange?.(),
      opacityRange: opacityFun?.getRange?.(),
      colorPoints: colorFun?.getSize?.(),
      opacityPoints: opacityFun?.getSize?.(),
      shade: property?.getShade?.(),
      camera: camera
        ? {
          position: camera.position,
          focalPoint: camera.focalPoint,
          viewUp: camera.viewUp,
          viewPlaneNormal: camera.viewPlaneNormal,
        }
        : null,
    };
  };
  window.__medclawRenderingDiagnostics = () => ({
    version: 'viewer-20261215',
    tier: gpuProfile.tier,
    maxTextureSize: gpuProfile.maxTextureSize,
    max3DTextureSize: gpuProfile.max3DTextureSize,
    dpr: window.devicePixelRatio,
    userAgent: navigator.userAgent,
    useGpuRendering,
    renderer: gpuProfile?.renderer,
    viewports: (renderingEngine?.getViewports?.() || []).map(viewport => ({
      id: viewport.id,
      type: viewport.type,
      cpu: viewport.useCPURendering,
      camera: viewport.getCamera?.(),
      canvas: [viewport.canvas?.width, viewport.canvas?.height],
      actors: Array.from(viewport.getActors?.() || []).map(({ uid, actor }) => ({
        uid,
        visible: actor?.getVisibility?.(),
        dimensions: actor?.getMapper?.()?.getInputData?.()?.getDimensions?.(),
        scalarRange: actor?.getMapper?.()?.getInputData?.()?.getPointData?.()?.getScalars?.()?.getRange?.(),
        colorRange: actor?.getProperty?.()?.getRGBTransferFunction?.(0)?.getRange?.(),
        opacityRange: actor?.getProperty?.()?.getScalarOpacity?.(0)?.getRange?.(),
      })),
    })),
  });
  if (typeof window.__medclawSetLayout !== 'function') {
    window.__medclawSetLayout = setViewerLayout;
    document.querySelectorAll('[data-medclaw-layout]').forEach((button) => {
      trackListener(button, 'click', () => setViewerLayout(button.getAttribute('data-medclaw-layout')));
    });
  }
  window.__medclawOnLayoutChanged = (layout) => {
    const next = layout || document.getElementById('viewportGrid')?.getAttribute('data-layout') || 'single';
    applyViewerLayout(next).then(() => scheduleFitViewport());
  };
  window.__medclawToggleFullscreen = toggleViewerFullscreen;
  window.__medclawSetFullscreen = (on) => setViewerFullscreen(!!on, { silent: true });
  window.__medclawIsFullscreen = isViewerFullscreen;
  window.__medclawSetVolumePreset = (name) => {
    setVolumeRenderingPresetFromUi(String(name || ''));
    return activeVolumeRenderingPreset;
  };
  window.__medclawSetVolumeBlendMode = (mode) => {
    setVolumeBlendModeFromUi(String(mode || ''));
    return activeBlendMode;
  };
  window.__medclawVolumePresetNames = () =>
    [AUTO_VOLUME_PRESET].concat(VOLUME_PRESETS.map((preset) => preset.name));
  window.__medclawVolumePresetPanelOpen = (open) => {
    setVolumePresetPanelOpen(!!open);
    return volumePresetPanelOpen;
  };
  window.__medclawFitViewport = scheduleFitViewport;
  window.__medclawResumeInteraction = () => resumeInteraction('host');
  window.__medclawSetCompare = (spec = {}) => displayLayers.setCompare(spec);
  window.__medclawFuseSeries = (path) => {
    void fuseSeriesByPath(path);
    return { ok: true };
  };
  // 序列条用：只有当前会话 manifest 里真有这份体数据时才显示「叠加」
  window.__medclawCanFuseSeries = (path) => !!findCompareEntry(path);
  window.__medclawClearCompare = () => {
    displayLayers.clear();
    return { ok: true };
  };
  window.__medclawSetOverlay = (spec) => {
    setMaskItems(spec);
    return currentMasks.length;
  };
  window.__medclawFocusLesion = (id) => {
    if (id == null) {
      const firstVisible = currentMasks.find((mask) => mask.visible) || currentMasks[0];
      if (firstVisible) jumpToMask(firstVisible.id);
      return;
    }
    jumpToMask(id);
  };

  // 侧栏抽屉：右侧元数据用顶栏「元数据」/全屏工具栏 #btnMetadata 打开或关闭；
  // 左侧图像栏只在窄宿主里用 #toggle-left 打开。
  for (const side of ['left', 'right']) {
    trackListener(document.getElementById('toggle-' + side), 'click', () => toggleDrawer(side));
  }
  trackListener(document.getElementById('btnMetadata'), 'click', () => toggleDrawer('right'));
  trackListener(document.getElementById('close-tag-panel'), 'click', () => setDrawer(''));
  // 点抽屉以外区域收起（只关面板，不拦截视口工具事件）
  trackListener(document, 'pointerdown', (event) => {
    if (document.body.dataset.drawer !== 'right') return;
    const target = event.target;
    if (!target?.closest) return;
    if (target.closest('.main > .right, #toggle-right, #btnMetadata')) return;
    setDrawer('');
  });
  // Moving a window between monitors can change DPR without resizing its CSS box.
  let pixelQuery;
  function followDpr() {
    pixelQuery?.removeEventListener('change', followDpr);
    pixelQuery = window.matchMedia('(resolution: ' + window.devicePixelRatio + 'dppx)');
    pixelQuery.addEventListener('change', followDpr);
    scheduleFitViewport();
  }
  followDpr();
  domCleanups.push(() => pixelQuery.removeEventListener('change', followDpr));

  const axialFitEl = document.getElementById('container-axial')
    || document.getElementById('viewport-axial');
  if (axialFitEl && typeof ResizeObserver !== 'undefined') {
    let lastFitKey = '';
    const observer = new ResizeObserver(() => {
      const key = `${axialFitEl.clientWidth}x${axialFitEl.clientHeight}`;
      if (key === lastFitKey || axialFitEl.clientWidth < 64 || axialFitEl.clientHeight < 64) return;
      lastFitKey = key;
      clearTimeout(window._resizeTimer);
      window._resizeTimer = setTimeout(handleResize, 80);
    });
    observer.observe(axialFitEl);
    domCleanups.push(() => observer.disconnect());
  }

  bindViewportHudEvents();
  bindIdleResume();
  eventTarget.addEventListener(Enums.Events.CAMERA_MODIFIED, () => scheduleHudRefresh());
  eventTarget.addEventListener(Enums.Events.VOI_MODIFIED, (event) => {
    const range = event?.detail?.range || event?.detail?.voiRange;
    if (range?.lower != null && range?.upper != null) {
      lastVoiRange = range;
    }
    scheduleHudRefresh();
  });

  // 窗口大小调整
  trackListener(window, 'resize', () => {
    clearTimeout(window._resizeTimer);
    window._resizeTimer = setTimeout(handleResize, 150);
  });

  // 拖拽文件
  trackListener(document, 'dragover', (e) => {
    e.preventDefault();
    e.stopPropagation();
  });
  trackListener(document, 'drop', (e) => {
    e.preventDefault();
    e.stopPropagation();
    const droppedFiles = e.dataTransfer?.files;
    if (!fileInput || !droppedFiles || droppedFiles.length === 0) return;
    const dt = new DataTransfer();
    for (const file of droppedFiles) dt.items.add(file);
    fileInput.files = dt.files;
    fileInput.dispatchEvent(new Event('change', { bubbles: true }));
  });

  // 全局错误捕获：VTK 在核显上 volumePass 时 setContext(null) 会变成未捕获异常。
  // 必须立刻拆除 3D actor，否则后续每一帧 render 都会再抛一次。
  window.addEventListener('error', (e) => {
    const err = e.error || e.message;
    if (isWebGlRenderError(err)) {
      e.preventDefault?.();
      console.error('全局 WebGL/VTK 错误（已降级关闭 3D）:', err);
      disableVolume3D(
        typeof err === 'string' ? err : err?.message || '页面脚本 WebGL 错误'
      );
      safeRenderViewports(MPR_VIEWPORT_IDS);
      return;
    }
    console.error('全局错误:', err);
  });
  window.addEventListener('unhandledrejection', (e) => {
    // Cornerstone dispatches a number of asynchronous loader events. Surface
    // the actual rejection instead of leaving DevTools with only
    // `triggerEvent.js:10` and an opaque "Uncaught" entry.
    e.preventDefault();
    const reason = e.reason;
    const message = reason?.stack || reason?.message || String(reason);
    if (isWebGlRenderError(reason) || isWebGlRenderError(message)) {
      console.error('未处理的 WebGL Promise 拒绝（已降级关闭 3D）:', reason);
      disableVolume3D(reason?.message || message);
      safeRenderViewports(MPR_VIEWPORT_IDS);
      return;
    }
    console.error('未处理的 Promise 拒绝:', reason);
    setStatus(`异步加载错误: ${summarizeRenderError(message)}`, 'error');
  });
}

// ============================================================
// 「重定向影像」桥接（宿主 redirect.js 调用）
// ------------------------------------------------------------
// 宿主页面脚本 redirect.js 只认 window.__medclawRedirect 的
// getState / probe / applyOrientation / resetOrientation。
// 原先是手打进 bundle 的（引用压缩后的变量名 yye/Pye/Pc…），
// 这里用源码变量重写；重新构建后不必再跑 tests/patch-viewer-redirect.py。
// ============================================================
const REDIRECT_AXIS_KEYS = ['SAGITTAL', 'CORONAL', 'AXIAL'];
const REDIRECT_VIEWPORTS = {
  axial: VIEWPORT_IDS.AXIAL,
  sagittal: VIEWPORT_IDS.SAGITTAL,
  coronal: VIEWPORT_IDS.CORONAL,
};

function copyVector(values) {
  return values ? Array.prototype.slice.call(values) : null;
}

function redirectCameraOf(viewportId) {
  const viewport = renderingEngine?.getViewport?.(viewportId);
  if (!viewport || !viewport.getCamera) return null;
  const camera = viewport.getCamera();
  return {
    normal: copyVector(camera.viewPlaneNormal),
    up: copyVector(camera.viewUp),
    focal: copyVector(camera.focalPoint),
    position: copyVector(camera.position),
    parallelScale: camera.parallelScale,
  };
}

function redirectGetState() {
  if (!currentVolume) return null;
  return {
    volumeId: currentVolumeId,
    dims: copyVector(currentVolume.dimensions),
    spacing: copyVector(currentVolume.spacing),
    origin: copyVector(currentVolume.origin),
    direction: copyVector(currentVolume.direction),
    cameras: {
      axial: redirectCameraOf(VIEWPORT_IDS.AXIAL),
      sagittal: redirectCameraOf(VIEWPORT_IDS.SAGITTAL),
      coronal: redirectCameraOf(VIEWPORT_IDS.CORONAL),
    },
    mask: currentLabelmap ? { nx: currentLabelmap.nx, ny: currentLabelmap.ny, nz: currentLabelmap.nz } : null,
  };
}

function redirectProbe() {
  return {
    engine: !!renderingEngine,
    volume: !!currentVolume,
    dims: currentVolume ? copyVector(currentVolume.dimensions) : null,
    spacing: currentVolume ? copyVector(currentVolume.spacing) : null,
    direction: currentVolume ? copyVector(currentVolume.direction) : null,
  };
}

// spec: { views: { axial: { axis: 0|1|2, flipUp: bool }, ... } }
// axis 是该视口法线指向的原始体素轴：0=x, 1=y, 2=z
function redirectApplyOrientation(spec) {
  if (!renderingEngine || !currentVolume) return { ok: false, error: 'no volume' };
  const views = (spec && spec.views) || {};
  const result = { ok: true, applied: {} };
  Object.keys(views).forEach((name) => {
    const viewportId = REDIRECT_VIEWPORTS[name];
    if (!viewportId) return;
    const viewport = renderingEngine.getViewport(viewportId);
    if (!viewport || !viewport.setOrientation) return;
    const config = views[name] || {};
    const axis = Math.max(0, Math.min(2, Number(config.axis) | 0));
    const orientKey = REDIRECT_AXIS_KEYS[axis];
    try {
      viewport.setOrientation(Enums.OrientationAxis[orientKey]);
    } catch (error) {
      result.ok = false;
      result.error = 'setOrientation ' + name + ': ' + error;
      return;
    }
    try {
      viewport.resetCamera({ resetPan: true, resetZoom: true, resetToCenter: true });
    } catch (error) {
      /* ignore */
    }
    if (config.flipUp) {
      try {
        const camera = viewport.getCamera();
        const up = camera.viewUp || [0, 1, 0];
        viewport.setCamera({ viewUp: [-up[0], -up[1], -up[2]] });
      } catch (error) {
        console.warn('[MedViewer] flip failed', name, error);
      }
    }
    try {
      viewport.render();
    } catch (error) {
      /* ignore */
    }
    result.applied[name] = { axis, orient: orientKey, flipUp: !!config.flipUp };
  });
  return result;
}

function redirectResetOrientation() {
  return redirectApplyOrientation({
    views: {
      axial: { axis: 2, flipUp: false },
      sagittal: { axis: 0, flipUp: false },
      coronal: { axis: 1, flipUp: false },
    },
  });
}

function installRedirectBridge() {
  window.__medclawRedirect = {
    available: true,
    getState: redirectGetState,
    probe: redirectProbe,
    applyOrientation: redirectApplyOrientation,
    resetOrientation: redirectResetOrientation,
  };
  console.log('[MedViewer] redirect bridge ready');
}

// ============================================================
// 主入口
// ============================================================
async function main() {
  // 独立页面：把 DOM 控件绑到 document（SDK mount 路径会传入容器 root）
  rootEl = document.body;
  installSeriesStrip();
  displayLayers = createDisplayLayers({
    getViewports: sliceViewports, load: loadOverlayData, applyReference: applyReferenceStyle,
    refresh: scheduleHudRefresh, status: setStatus, presets: PRESETS,
  });
  installRedirectBridge();
  bindDom(rootEl);
  setStatus('正在初始化 Cornerstone3D...');

  try {
    await initCornerstone();
    createViewports();
    bindEvents();
    trackListener(window, 'beforeunload', () => {
      if (currentNiftiObjectUrl) {
        URL.revokeObjectURL(currentNiftiObjectUrl);
      }
    });

    safeRenderViewports();
    handleResize();
    const tierLabel =
      gpuProfile.tier === 'high' ? '高性能' : gpuProfile.tier === 'medium' ? '均衡' : '省显存';
    const modeLabel = useGpuRendering
      ? `${tierLabel} / ${gpuProfile.renderer || 'GPU'}`
      : 'CPU 切片 / 3D 按需加载';
    setStatus(`就绪 - 请导入 DICOM 序列或 NII/NII.GZ（渲染档位: ${modeLabel}）`);
    console.log('Cornerstone3D 四视图应用启动完成!');
  } catch (err) {
    console.error('初始化失败:', err);
    setStatus(formatInitFailure(err), 'error');
  }
}

// 启动应用
Promise.resolve().then(main);
