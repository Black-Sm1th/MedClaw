// ============================================================
// Mask 3D 面绘制（Surface Rendering）
// ------------------------------------------------------------
// 把二值分割体素场提取成三角网格（Marching Cubes），再做两级平滑：
//   1) 体域高斯预平滑：在毫米空间各向同性抹平体素台阶（staircase）；
//   2) 网格 Taubin 平滑：λ/μ 交替迭代，去掉三角化锯齿且几乎不收缩。
// 每个器官一张独立网格，颜色 / 不透明度 / 显隐仍由 Mask 卡片控制。
// ============================================================

import vtkActor from '@kitware/vtk.js/Rendering/Core/Actor';
import vtkDataArray from '@kitware/vtk.js/Common/Core/DataArray';
import vtkImageData from '@kitware/vtk.js/Common/DataModel/ImageData';
import vtkImageMarchingCubes from '@kitware/vtk.js/Filters/General/ImageMarchingCubes';
import vtkMapper from '@kitware/vtk.js/Rendering/Core/Mapper';
import vtkPolyData from '@kitware/vtk.js/Common/DataModel/PolyData';

export const MASK_SURFACE_SETTINGS = {
  /** 体域高斯平滑 σ（毫米）：越大表面越圆润，细节也越少。 */
  preBlurMm: 1.1,
  /** Taubin 迭代次数（一次 λ + 一次 μ 记 2 次）。 */
  meshIterations: 22,
  taubinLambda: 0.5,
  taubinMu: -0.53,
  /** 二值场等值面阈值；场取值 0..255，0.5 对应 127.5。 */
  isoRatio: 0.5,
  /** 采样网格最长边上限，超过则按块抽样，用于控制建网格耗时/内存。 */
  maxSampledEdge: 176,
  /** 单次同步调用里最多构建的网格数，其余排队，避免界面长时间无响应。 */
  syncBuildLimit: 2,
};

const DEFAULT_DIRECTION = [1, 0, 0, 0, 1, 0, 0, 0, 1];

function numericArray(value, fallback) {
  if (!Array.isArray(value) || value.length < 3) return fallback.slice();
  const out = [
    Number(value[0]) || fallback[0],
    Number(value[1]) || fallback[1],
    Number(value[2]) || fallback[2],
  ];
  return out.every((n) => Number.isFinite(n)) ? out : fallback.slice();
}

function directionOf(value) {
  if (!Array.isArray(value) || value.length < 9) return DEFAULT_DIRECTION.slice();
  const out = value.slice(0, 9).map((n) => Number(n) || 0);
  return out.some((n) => n !== 0) ? out : DEFAULT_DIRECTION.slice();
}

// ============================================================
// 分块抽样 + 高斯平滑
// ============================================================

/**
 * 把标签体素场按块降采样成二值场：块内命中该标签即为 255。
 * 用「块内任意命中」而不是最近邻，保证细长结构不会在降采样时整体消失。
 * 越界索引按边缘复制读取，这样贴住扫描边界的器官表面保持开放，不会被补一个盖子。
 */
function buildBinaryField(grid, labelId, stride, origin, dims) {
  const { data, nx, ny, nz } = grid;
  const [dnx, dny, dnz] = dims;
  const [oa, ob, oc] = origin;
  const field = new Uint8Array(dnx * dny * dnz);
  let index = 0;
  for (let c = 0; c < dnz; c += 1) {
    const kBase = (oc + c) * stride;
    for (let b = 0; b < dny; b += 1) {
      const jBase = (ob + b) * stride;
      for (let a = 0; a < dnx; a += 1, index += 1) {
        const iBase = (oa + a) * stride;
        let hit = 0;
        for (let kk = 0; kk < stride && !hit; kk += 1) {
          const k = Math.min(nz - 1, Math.max(0, kBase + kk));
          for (let jj = 0; jj < stride && !hit; jj += 1) {
            const j = Math.min(ny - 1, Math.max(0, jBase + jj));
            const row = (k * ny + j) * nx;
            for (let ii = 0; ii < stride; ii += 1) {
              const i = Math.min(nx - 1, Math.max(0, iBase + ii));
              if (Math.round(Number(data[row + i])) === labelId) {
                hit = 1;
                break;
              }
            }
          }
        }
        field[index] = hit ? 255 : 0;
      }
    }
  }
  return field;
}

function gaussianWeights(sigma) {
  const radius = Math.max(1, Math.ceil(sigma * 2.5));
  const weights = new Float32Array(radius * 2 + 1);
  const denom = 2 * sigma * sigma;
  let sum = 0;
  for (let i = -radius; i <= radius; i += 1) {
    const w = Math.exp(-(i * i) / denom);
    weights[i + radius] = w;
    sum += w;
  }
  for (let i = 0; i < weights.length; i += 1) weights[i] /= sum;
  return { weights, radius };
}

function blurAlongAxis(src, dst, dims, axis, weights, radius) {
  const [nx, ny, nz] = dims;
  if (axis === 0) {
    for (let k = 0; k < nz; k += 1) {
      for (let j = 0; j < ny; j += 1) {
        const row = (k * ny + j) * nx;
        for (let i = 0; i < nx; i += 1) {
          let acc = 0;
          for (let t = -radius; t <= radius; t += 1) {
            let ii = i + t;
            if (ii < 0) ii = 0;
            else if (ii >= nx) ii = nx - 1;
            acc += weights[t + radius] * src[row + ii];
          }
          dst[row + i] = acc;
        }
      }
    }
    return;
  }
  if (axis === 1) {
    for (let k = 0; k < nz; k += 1) {
      for (let j = 0; j < ny; j += 1) {
        const row = (k * ny + j) * nx;
        for (let i = 0; i < nx; i += 1) {
          let acc = 0;
          for (let t = -radius; t <= radius; t += 1) {
            let jj = j + t;
            if (jj < 0) jj = 0;
            else if (jj >= ny) jj = ny - 1;
            acc += weights[t + radius] * src[(k * ny + jj) * nx + i];
          }
          dst[row + i] = acc;
        }
      }
    }
    return;
  }
  for (let k = 0; k < nz; k += 1) {
    for (let j = 0; j < ny; j += 1) {
      const row = (k * ny + j) * nx;
      for (let i = 0; i < nx; i += 1) {
        let acc = 0;
        for (let t = -radius; t <= radius; t += 1) {
          let kk = k + t;
          if (kk < 0) kk = 0;
          else if (kk >= nz) kk = nz - 1;
          acc += weights[t + radius] * src[(kk * ny + j) * nx + i];
        }
        dst[row + i] = acc;
      }
    }
  }
}

/**
 * 体域高斯预平滑：σ 以毫米给出，按采样后的体素尺寸逐轴换算，
 * 各向异性体素（层厚 5mm 之类）下也能得到各向同性光滑的表面。
 */
function smoothBinaryField(field, dims, spacingMm, blurMm) {
  const axis0 = gaussianWeights(Math.max(0.35, blurMm / Math.max(1e-3, spacingMm[0])));
  const axis1 = gaussianWeights(Math.max(0.35, blurMm / Math.max(1e-3, spacingMm[1])));
  const axis2 = gaussianWeights(Math.max(0.35, blurMm / Math.max(1e-3, spacingMm[2])));
  const scratchA = new Float32Array(field.length);
  const scratchB = new Float32Array(field.length);
  blurAlongAxis(field, scratchA, dims, 0, axis0.weights, axis0.radius);
  blurAlongAxis(scratchA, scratchB, dims, 1, axis1.weights, axis1.radius);
  blurAlongAxis(scratchB, scratchA, dims, 2, axis2.weights, axis2.radius);
  return scratchA;
}

// ============================================================
// 网格平滑（Taubin）
// ============================================================

/** 由多边形索引建立 CSR 一邻域邻接表。Marching Cubes 打开 mergePoints 后顶点是共享的。 */
function buildAdjacency(numPoints, polys) {
  const degree = new Uint32Array(numPoints);
  let cursor = 0;
  while (cursor < polys.length) {
    const count = polys[cursor];
    if (count < 2) {
      cursor += count + 1;
      continue;
    }
    for (let e = 0; e < count; e += 1) {
      const a = polys[cursor + 1 + e];
      const b = polys[cursor + 1 + ((e + 1) % count)];
      degree[a] += 1;
      degree[b] += 1;
    }
    cursor += count + 1;
  }
  const offsets = new Uint32Array(numPoints + 1);
  for (let i = 0; i < numPoints; i += 1) offsets[i + 1] = offsets[i] + degree[i];
  const indices = new Uint32Array(offsets[numPoints]);
  const fill = offsets.slice(0, numPoints);
  cursor = 0;
  while (cursor < polys.length) {
    const count = polys[cursor];
    if (count >= 2) {
      for (let e = 0; e < count; e += 1) {
        const a = polys[cursor + 1 + e];
        const b = polys[cursor + 1 + ((e + 1) % count)];
        indices[fill[a]] = b;
        fill[a] += 1;
        indices[fill[b]] = a;
        fill[b] += 1;
      }
    }
    cursor += count + 1;
  }
  return { offsets, indices };
}

function laplacianPass(points, adjacency, factor) {
  const numPoints = points.length / 3;
  const { offsets, indices } = adjacency;
  const next = new Float32Array(points.length);
  for (let v = 0; v < numPoints; v += 1) {
    const start = offsets[v];
    const end = offsets[v + 1];
    const p = v * 3;
    if (end === start) {
      next[p] = points[p];
      next[p + 1] = points[p + 1];
      next[p + 2] = points[p + 2];
      continue;
    }
    let sx = 0;
    let sy = 0;
    let sz = 0;
    for (let e = start; e < end; e += 1) {
      const q = indices[e] * 3;
      sx += points[q];
      sy += points[q + 1];
      sz += points[q + 2];
    }
    const inv = 1 / (end - start);
    next[p] = points[p] + factor * (sx * inv - points[p]);
    next[p + 1] = points[p + 1] + factor * (sy * inv - points[p + 1]);
    next[p + 2] = points[p + 2] + factor * (sz * inv - points[p + 2]);
  }
  return next;
}

/** Taubin 平滑：λ / μ 交替，正负权重抵消体积收缩。 */
function taubinSmooth(points, polys, iterations, lambda, mu) {
  if (iterations <= 0 || !polys.length) return points;
  const adjacency = buildAdjacency(points.length / 3, polys);
  let current = points;
  for (let i = 0; i < iterations; i += 1) {
    current = laplacianPass(current, adjacency, i % 2 === 0 ? lambda : mu);
  }
  return current;
}

/** 面积加权顶点法线；平滑后必须重算，否则光照会保留旧的台阶阴影。 */
function computeVertexNormals(points, polys) {
  const normals = new Float32Array(points.length);
  let cursor = 0;
  while (cursor < polys.length) {
    const count = polys[cursor];
    for (let t = 1; t + 1 < count; t += 1) {
      const ia = polys[cursor + 1] * 3;
      const ib = polys[cursor + 1 + t] * 3;
      const ic = polys[cursor + 1 + t + 1] * 3;
      const ux = points[ib] - points[ia];
      const uy = points[ib + 1] - points[ia + 1];
      const uz = points[ib + 2] - points[ia + 2];
      const vx = points[ic] - points[ia];
      const vy = points[ic + 1] - points[ia + 1];
      const vz = points[ic + 2] - points[ia + 2];
      // 未归一化的叉积长度正比于三角形面积，天然得到面积加权。
      const nx = uy * vz - uz * vy;
      const ny = uz * vx - ux * vz;
      const nz = ux * vy - uy * vx;
      normals[ia] += nx;
      normals[ia + 1] += ny;
      normals[ia + 2] += nz;
      normals[ib] += nx;
      normals[ib + 1] += ny;
      normals[ib + 2] += nz;
      normals[ic] += nx;
      normals[ic + 1] += ny;
      normals[ic + 2] += nz;
    }
    cursor += count + 1;
  }
  for (let i = 0; i < normals.length; i += 3) {
    const len = Math.hypot(normals[i], normals[i + 1], normals[i + 2]);
    if (len > 1e-9) {
      normals[i] /= len;
      normals[i + 1] /= len;
      normals[i + 2] /= len;
    } else {
      normals[i] = 0;
      normals[i + 1] = 0;
      normals[i + 2] = 1;
    }
  }
  return normals;
}

/** 局部物理坐标（毫米，未加方向矩阵）→ 世界坐标，约定与 ijkToWorldAt 一致。 */
function toWorldCoordinates(points, direction, origin) {
  const m = directionOf(direction);
  const o = numericArray(origin, [0, 0, 0]);
  for (let i = 0; i < points.length; i += 3) {
    const x = points[i];
    const y = points[i + 1];
    const z = points[i + 2];
    points[i] = o[0] + m[0] * x + m[3] * y + m[6] * z;
    points[i + 1] = o[1] + m[1] * x + m[4] * y + m[7] * z;
    points[i + 2] = o[2] + m[2] * x + m[5] * y + m[8] * z;
  }
  return points;
}

// ============================================================
// 单标签 → 网格
// ============================================================

function buildLabelSurface(grid, labelId, bounds, settings) {
  const spacing = numericArray(grid.spacing, [1, 1, 1]);
  const blurMm = Math.max(0, Number(settings.preBlurMm) || 0);
  // 抽样步长按裁剪盒最长边推导，保证等值面提取的体素数在预算内。
  const span = Math.max(
    bounds.maxI - bounds.minI,
    bounds.maxJ - bounds.minJ,
    bounds.maxK - bounds.minK
  ) + 1;
  const stride = Math.max(1, Math.ceil(span / settings.maxSampledEdge));
  const sampleSpacing = [spacing[0] * stride, spacing[1] * stride, spacing[2] * stride];
  const blurRadius = blurMm > 0
    ? Math.max(...sampleSpacing.map((s) => Math.ceil((blurMm / Math.max(1e-3, s)) * 2.5)))
    : 0;
  const margin = blurRadius + 2;

  const sizeX = Math.ceil(grid.nx / stride);
  const sizeY = Math.ceil(grid.ny / stride);
  const sizeZ = Math.ceil(grid.nz / stride);
  const a0 = Math.max(0, Math.floor(bounds.minI / stride) - margin);
  const b0 = Math.max(0, Math.floor(bounds.minJ / stride) - margin);
  const c0 = Math.max(0, Math.floor(bounds.minK / stride) - margin);
  const a1 = Math.min(sizeX - 1, Math.floor(bounds.maxI / stride) + margin);
  const b1 = Math.min(sizeY - 1, Math.floor(bounds.maxJ / stride) + margin);
  const c1 = Math.min(sizeZ - 1, Math.floor(bounds.maxK / stride) + margin);
  const dims = [a1 - a0 + 1, b1 - b0 + 1, c1 - c0 + 1];
  if (dims.some((d) => d < 3)) return null;

  const binary = buildBinaryField(grid, labelId, stride, [a0, b0, c0], dims);
  const field = blurMm > 0 ? smoothBinaryField(binary, dims, sampleSpacing, blurMm) : binary;

  const image = vtkImageData.newInstance();
  image.setDimensions(dims[0], dims[1], dims[2]);
  image.setSpacing(sampleSpacing[0], sampleSpacing[1], sampleSpacing[2]);
  // 抽样体素代表原始 stride³ 块的中心，落位时补上半个块的偏移。
  const half = (stride - 1) / 2;
  image.setOrigin(
    (a0 * stride + half) * spacing[0],
    (b0 * stride + half) * spacing[1],
    (c0 * stride + half) * spacing[2]
  );
  const scalars = vtkDataArray.newInstance({ name: 'maskField', numberOfComponents: 1, values: field });
  image.getPointData().setScalars(scalars);

  const cubes = vtkImageMarchingCubes.newInstance({
    contourValue: 255 * settings.isoRatio,
    computeNormals: false,
    mergePoints: true,
  });
  cubes.setInputData(image);
  cubes.update();
  const decoded = cubes.getOutputData();
  const rawPoints = decoded?.getPoints?.()?.getData?.();
  const polys = decoded?.getPolys?.()?.getData?.();
  if (!rawPoints || !polys || !polys.length) return null;
  if (rawPoints.length / 3 < 12) return null;

  const iterations = Math.max(0, Math.round(settings.meshIterations * (stride === 1 ? 1 : 0.6)));
  const smoothed = taubinSmooth(
    rawPoints,
    polys,
    iterations,
    settings.taubinLambda,
    settings.taubinMu
  );
  const points = toWorldCoordinates(smoothed, grid.direction, grid.origin);
  const normals = computeVertexNormals(points, polys);

  return { points, polys, normals, pointCount: points.length / 3, cellCount: polys.length };
}

/**
 * 单趟扫描统计每个标签的体素包围盒。
 * 放在建网格之前做一次，之后每个器官只处理自己的裁剪盒，
 * 避免「每个器官都扫一遍整卷」。
 */
function collectLabelBounds(grid, stride) {
  const { data, nx, ny, nz } = grid;
  const bounds = new Map();
  for (let k = 0; k < nz; k += stride) {
    const kRow = k * ny * nx;
    for (let j = 0; j < ny; j += stride) {
      const jRow = kRow + j * nx;
      for (let i = 0; i < nx; i += stride) {
        const value = data[jRow + i];
        if (!value) continue;
        const id = Math.round(Number(value));
        if (id <= 0) continue;
        const hit = bounds.get(id);
        if (!hit) {
          bounds.set(id, { minI: i, maxI: i, minJ: j, maxJ: j, minK: k, maxK: k });
          continue;
        }
        if (i < hit.minI) hit.minI = i;
        else if (i > hit.maxI) hit.maxI = i;
        if (j < hit.minJ) hit.minJ = j;
        else if (j > hit.maxJ) hit.maxJ = j;
        if (k < hit.minK) hit.minK = k;
        else if (k > hit.maxK) hit.maxK = k;
      }
    }
  }
  // 抽样扫描会漏掉块内偏移，向外扩一步保证裁剪盒覆盖真实包围盒。
  bounds.forEach((hit) => {
    hit.minI = Math.max(0, hit.minI - stride);
    hit.minJ = Math.max(0, hit.minJ - stride);
    hit.minK = Math.max(0, hit.minK - stride);
    hit.maxI = Math.min(nx - 1, hit.maxI + stride);
    hit.maxJ = Math.min(ny - 1, hit.maxJ + stride);
    hit.maxK = Math.min(nz - 1, hit.maxK + stride);
  });
  return bounds;
}

// ============================================================
// 表面图层：缓存网格，只更新材质
// ============================================================

const SURFACE_PROPERTY = {
  ambient: 0.24,
  diffuse: 0.76,
  specular: 0.16,
  specularPower: 26,
};

/**
 * 每个标签固定一个 actor：新增 actor 的那一帧 vtk.js 只建渲染节点、不绘制它，
 * 后续重建只替换 mapper 的输入几何，就不再需要额外一帧。
 */
function createSurfaceActor() {
  const polyData = vtkPolyData.newInstance();
  const mapper = vtkMapper.newInstance();
  mapper.setInputData(polyData);
  // 每张网格只有一个标签，颜色直接由 property 决定，不需要标量映射。
  mapper.setScalarVisibility(false);
  mapper.setInterpolateScalarsBeforeMapping(false);

  const actor = vtkActor.newInstance();
  actor.setMapper(mapper);
  const property = actor.getProperty();
  property.setInterpolationToGouraud();
  property.setAmbient(SURFACE_PROPERTY.ambient);
  property.setDiffuse(SURFACE_PROPERTY.diffuse);
  property.setSpecular(SURFACE_PROPERTY.specular);
  property.setSpecularPower(SURFACE_PROPERTY.specularPower);
  actor.setVisibility(false);
  return { actor, mapper, polyData };
}

function applySurfaceGeometry(entry, surface) {
  const { polyData } = entry;
  polyData.getPoints().setData(surface.points, 3);
  polyData.getPolys().setData(surface.polys);
  polyData.getPointData().setNormals(
    vtkDataArray.newInstance({ name: 'Normals', numberOfComponents: 3, values: surface.normals })
  );
  polyData.modified();
}

function applySurfaceAppearance(entry, colorEntry) {
  const rgb = colorEntry.rgb.map((value) => Math.max(0, Math.min(1, (Number(value) || 0) / 255)));
  const opacity = Math.max(0, Math.min(1, Number(colorEntry.opacity) || 0));
  const property = entry.actor.getProperty();
  property.setColor(rgb);
  property.setOpacity(opacity);
  // 完全透明时隐藏 actor，省掉一次半透明排序与光栅化。
  entry.actor.setVisibility(opacity > 0.01);
  entry.actor.modified();
}

export function createMaskSurfaceLayer(options = {}) {
  const settings = { ...MASK_SURFACE_SETTINGS, ...(options.settings || {}) };
  const getGrid = options.getGrid || (() => null);
  const getColors = options.getColors || (() => new Map());
  const getContext = options.getContext || (() => null);
  const onBuild = options.onBuild;
  const onLog = options.onLog || (() => {});

  const entries = new Map(); // label -> { actor, mapper, polyData }
  let renderer = null;
  let signature = '';
  let bounds = null;
  let queued = [];
  let queueTimer = 0;

  function context() {
    try {
      return getContext() || null;
    } catch (error) {
      onLog(`3D 视口不可用: ${error?.message || error}`);
      return null;
    }
  }

  function detach(label) {
    const entry = entries.get(label);
    if (!entry) return false;
    entries.delete(label);
    try {
      renderer?.removeActor?.(entry.actor);
    } catch {
      /* ignore */
    }
    try {
      entry.actor.delete?.();
    } catch {
      /* ignore */
    }
    return true;
  }

  function clearQueue() {
    queued = [];
    if (queueTimer) {
      clearTimeout(queueTimer);
      queueTimer = 0;
    }
  }

  function dispose() {
    clearQueue();
    Array.from(entries.keys()).forEach(detach);
    bounds = null;
    signature = '';
  }

  /** 网格不再有效（换卷 / 重新采样 mask）时必须调用，强制下次重建。 */
  function invalidate() {
    dispose();
    renderer = null;
  }

  function currentGrid() {
    try {
      const grid = getGrid();
      if (!grid || !grid.data || !grid.nx || !grid.ny || !grid.nz) return null;
      return grid;
    } catch (error) {
      onLog(`Mask 网格读取失败: ${error?.message || error}`);
      return null;
    }
  }

  /** 首次需要时建 actor 并挂到 renderer，之后一直复用（只换几何/材质）。 */
  function ensureEntry(label) {
    const existing = entries.get(label);
    if (existing) return existing;
    const entry = createSurfaceActor();
    entries.set(label, entry);
    try {
      renderer?.addActor?.(entry.actor);
      return entry;
    } catch (error) {
      onLog(`器官 ${label} 表面挂载失败: ${error?.message || error}`);
      entries.delete(label);
      return null;
    }
  }

  function buildOne(grid, label, colorEntry) {
    // 抽样扫描理论上可能漏掉极细的标签，兜底用整卷范围，只慢不错。
    const hit = bounds?.get(label) || {
      minI: 0,
      minJ: 0,
      minK: 0,
      maxI: grid.nx - 1,
      maxJ: grid.ny - 1,
      maxK: grid.nz - 1,
    };
    const started = Date.now();
    let surface = null;
    try {
      surface = buildLabelSurface(grid, label, hit, settings);
    } catch (error) {
      onLog(`器官 ${label} 表面生成失败: ${error?.message || error}`);
      return false;
    }
    if (!surface) return false;
    const entry = ensureEntry(label);
    if (!entry) return false;
    applySurfaceGeometry(entry, surface);
    applySurfaceAppearance(entry, colorEntry);
    if (onBuild) {
      try {
        onBuild({
          label,
          name: colorEntry.name,
          pointCount: surface.pointCount,
          cellCount: surface.cellCount,
          ms: Date.now() - started,
          queued: queued.length,
        });
      } catch {
        /* ignore */
      }
    }
    return true;
  }

  function pumpQueue() {
    if (queueTimer || !queued.length) return;
    // 用 setTimeout 而不是 rAF：后台/离屏页面里 rAF 会被节流甚至停摆。
    queueTimer = setTimeout(() => {
      queueTimer = 0;
      const ctx = context();
      if (!ctx) {
        clearQueue();
        return;
      }
      const grid = currentGrid();
      if (!grid) {
        clearQueue();
        return;
      }
      const colors = getColors() || new Map();
      const label = queued.shift();
      if (label != null && colors.has(label) && !entries.has(label)) {
        buildOne(grid, label, colors.get(label));
        try {
          ctx.render?.();
        } catch {
          /* ignore */
        }
      }
      pumpQueue();
    }, 0);
  }

  /**
   * 同步 3D 表面：网格缓存在 entries 里，颜色/不透明度/显隐只是改材质，
   * 所以拖动不透明度滑块不会触发重建。
   */
  function sync() {
    const ctx = context();
    if (!ctx || !ctx.renderer) return entries.size;
    const grid = currentGrid();
    if (!grid) {
      if (entries.size) {
        dispose();
        renderer = null;
      }
      return 0;
    }
    if (ctx.renderer !== renderer) {
      // 视口重建后 renderer 可能换新，已建好的网格要重新挂上去。
      renderer = ctx.renderer;
      entries.forEach((entry) => {
        try {
          renderer.addActor(entry.actor);
        } catch {
          /* ignore */
        }
      });
    }
    const nextSignature = String(grid.signature || `${grid.nx}x${grid.ny}x${grid.nz}`);
    if (nextSignature !== signature) {
      clearQueue();
      Array.from(entries.keys()).forEach(detach);
      bounds = null;
      signature = nextSignature;
    }
    // Cornerstone 在换卷/重置时会 removeAllViewProps，缓存的网格要重新挂回去。
    if (ctx.contains) {
      entries.forEach((entry) => {
        if (ctx.contains(entry.actor)) return;
        try {
          renderer.addActor(entry.actor);
        } catch {
          /* ignore */
        }
      });
    }
    if (!bounds) bounds = collectLabelBounds(grid, Math.max(1, Math.ceil(Math.max(grid.nx, grid.ny, grid.nz) / 256)));

    const colors = getColors() || new Map();
    // 隐藏的标签只关可见性，actor 与网格都留着：重新显示时既不用重建，也不会
    // 因为重新挂 actor 白白多等一帧。
    entries.forEach((entry, label) => {
      if (colors.has(label)) return;
      if (!entry.actor.getVisibility?.()) return;
      entry.actor.setVisibility(false);
      entry.actor.modified();
    });

    const pending = [];
    colors.forEach((entry, label) => {
      const cached = entries.get(label);
      if (cached) {
        applySurfaceAppearance(cached, entry);
        return;
      }
      pending.push(label);
    });
    const immediate = pending.slice(0, Math.max(1, settings.syncBuildLimit));
    immediate.forEach((label) => buildOne(grid, label, colors.get(label)));
    queued = pending.slice(immediate.length);
    pumpQueue();
    return entries.size;
  }

  function stats() {
    let points = 0;
    let surfaces = 0;
    let visible = 0;
    entries.forEach((entry) => {
      surfaces += 1;
      if (entry.actor.getVisibility?.()) visible += 1;
      points += entry.polyData?.getPoints?.()?.getNumberOfPoints?.() || 0;
    });
    return { surfaces, visible, points, queued: queued.length };
  }

  function debugPeek() {
    const props = renderer?.getViewProps?.() || [];
    const list = [];
    entries.forEach((entry, label) => {
      list.push({
        label,
        inProps: props.includes(entry.actor),
        visible: entry.actor.getVisibility?.(),
        opacity: entry.actor.getProperty?.()?.getOpacity?.(),
        color: entry.actor.getProperty?.()?.getColor?.(),
        points: entry.polyData?.getPoints?.()?.getNumberOfPoints?.(),
        bounds: entry.actor.getBounds?.(),
      });
    });
    return { propCount: props.length, entries: list };
  }
  return { sync, invalidate, dispose, stats, debugPeek };
}
