/**
 * VTK OpenGL RenderWindow 在 getContext() 返回 null 时仍会执行:
 *   return new Proxy(result, handler)
 * 从而抛出:
 *   "Cannot create proxy with a non-object as target or handler"
 *
 * 在部分电脑上（核显、远程桌面、浏览器未开硬件加速、WebGL 上下文配额耗尽、
 * powerPreference: high-performance 失败）很容易踩中。
 *
 * 本补丁：
 * 1. 按 default → low-power → high-performance 顺序重试创建上下文
 * 2. 失败时返回 null，绝不 Proxy(null)
 * 3. 包装 Proxy 时若失败则退回原始 WebGL 上下文
 */
import vtkOpenGLRenderWindow from '@kitware/vtk.js/Rendering/OpenGL/RenderWindow.js';
import vtkShaderProgram from '@kitware/vtk.js/Rendering/OpenGL/ShaderProgram.js';
import { createContextProxyHandler } from '@kitware/vtk.js/Rendering/OpenGL/RenderWindow/ContextProxy.js';

const CONTEXT_OPTION_ATTEMPTS = [
  { preserveDrawingBuffer: false, depth: true, alpha: true, powerPreference: 'default' },
  { preserveDrawingBuffer: false, depth: true, alpha: true, powerPreference: 'low-power' },
  { preserveDrawingBuffer: false, depth: true, alpha: true, powerPreference: 'high-performance' },
  { preserveDrawingBuffer: true, depth: true, alpha: true },
  { depth: true, alpha: true },
  {},
];

let installed = false;
const probedGlContexts = [];

function loseGl(gl) {
  try {
    gl?.getExtension?.('WEBGL_lose_context')?.loseContext?.();
  } catch {
    /* ignore */
  }
}

export function releaseProbedWebGlContexts() {
  while (probedGlContexts.length) {
    loseGl(probedGlContexts.pop());
  }
}

function tryGetContext(canvas, options) {
  if (!canvas || typeof canvas.getContext !== 'function') return null;
  try {
    if (typeof WebGL2RenderingContext !== 'undefined') {
      const gl2 = canvas.getContext('webgl2', options);
      if (gl2) return { gl: gl2, webgl2: true };
    }
    const gl =
      canvas.getContext('webgl', options) ||
      canvas.getContext('experimental-webgl', options);
    if (gl) return { gl, webgl2: false };
  } catch {
    /* some drivers throw instead of returning null */
  }
  return null;
}

/**
 * 只建 1 个 8×8 探测上下文，同时读 renderer / webgl2 / MAX_3D_TEXTURE_SIZE。
 * 不要在这里 loseContext：Intel 核显上 lose 任意 context 可能把整块 GPU 重置，
 * 导致随后正式引擎一创建就 CONTEXT_LOST。调用方在页面退出时再 release。
 *
 * 若必须把配额让给正式引擎，由调用方在建引擎前显式 releaseProbedWebGlContexts()。
 */
export function probeWebGlCapacity() {
  releaseProbedWebGlContexts();

  const canvas = document.createElement('canvas');
  canvas.width = 8;
  canvas.height = 8;

  let got = null;
  for (const opts of CONTEXT_OPTION_ATTEMPTS) {
    got = tryGetContext(canvas, opts);
    if (got) break;
  }

  if (!got) {
    return { ok: false, maxContexts: 0, webgl2: false, renderer: '', max3DTextureSize: 0 };
  }

  probedGlContexts.push(got.gl);

  let renderer = '';
  let max3DTextureSize = 0;
  try {
    const debugInfo = got.gl.getExtension('WEBGL_debug_renderer_info');
    const name = debugInfo
      ? got.gl.getParameter(debugInfo.UNMASKED_RENDERER_WEBGL)
      : got.gl.getParameter(got.gl.RENDERER);
    renderer = typeof name === 'string' ? name : '';
  } catch {
    renderer = '';
  }
  try {
    if (got.webgl2 && typeof got.gl.MAX_3D_TEXTURE_SIZE === 'number') {
      max3DTextureSize = Number(got.gl.getParameter(got.gl.MAX_3D_TEXTURE_SIZE)) || 0;
    }
  } catch {
    max3DTextureSize = 0;
  }

  return {
    ok: true,
    // 不再用「连建 2 个再 lose」去测上限；核显按 renderer 分档即可。
    maxContexts: 1,
    webgl2: got.webgl2,
    renderer,
    max3DTextureSize,
  };
}

/**
 * 正式视口起来后，禁止再给 4×4 / 8×8 探测 canvas 建 WebGL。
 * VTK/Cornerstone 的能力探测会新建第 2 个 context，Intel 核显上会把正在用的
 * MPR context 一起弄丢。
 */
export function installTinyCanvasWebGlGuard() {
  if (HTMLCanvasElement.prototype.__cs3dTinyGuard) return;
  const original = HTMLCanvasElement.prototype.getContext;
  HTMLCanvasElement.prototype.getContext = function guardedGetContext(type, attrs) {
    const kind = String(type || '').toLowerCase();
    if (
      kind.includes('webgl') &&
      this.width <= 8 &&
      this.height <= 8 &&
      typeof window !== 'undefined' &&
      window.__cs3dHasLiveViewport
    ) {
      return null;
    }
    return original.call(this, type, attrs);
  };
  HTMLCanvasElement.prototype.__cs3dTinyGuard = true;
}

export function installVtkWebGlPatch() {
  if (installed) return;
  installed = true;

  const originalExtend = vtkOpenGLRenderWindow?.extend;
  if (typeof originalExtend !== 'function') {
    console.warn('[vtk-webgl-patch] 未找到 vtkOpenGLRenderWindow.extend，跳过补丁');
    return;
  }

  vtkOpenGLRenderWindow.extend = function patchedExtend(publicAPI, model, initialValues) {
    originalExtend(publicAPI, model, initialValues);

    publicAPI.get3DContext = (options) => {
      const attempts = options
        ? [options, ...CONTEXT_OPTION_ATTEMPTS]
        : CONTEXT_OPTION_ATTEMPTS;

      model.webgl2 = false;
      let result = null;

      for (const opts of attempts) {
        const got = tryGetContext(model.canvas, opts);
        if (got) {
          result = got.gl;
          model.webgl2 = got.webgl2;
          break;
        }
      }

      if (!result) {
        // 绝不能 new Proxy(null) —— 那正是局域网其它电脑上的初始化失败原因
        console.error(
          '[vtk-webgl-patch] 无法创建 WebGL2 上下文（体绘制需要 WebGL2）。'
          + '请开启浏览器硬件加速，关闭占用 GPU 的其它标签页后刷新。'
        );
        return null;
      }

      try {
        // 仅当 target 为对象时才 Proxy；createContextProxyHandler 内部还会对
        // getParameter/depthMask 二次 Proxy，方法缺失时退回原上下文
        const handler = createContextProxyHandler();
        const safeHandler = {
          get(gl, prop, receiver) {
            try {
              return handler.get(gl, prop, receiver);
            } catch (inner) {
              let value = Reflect.get(gl, prop, gl);
              if (typeof value === 'function') value = value.bind(gl);
              console.warn('[vtk-webgl-patch] 属性代理失败，回退原方法:', prop, inner);
              return value;
            }
          },
        };
        return new Proxy(result, safeHandler);
      } catch (error) {
        console.warn('[vtk-webgl-patch] Proxy 包装失败，使用原始 WebGL 上下文:', error);
        return result;
      }
    };
  };

  // Qt WebEngine / ANGLE 下 shader 的属性位置不一定按 attribute 0 约定分配，
  // 体绘制会出现整块黑或 INVALID_OPERATION。link 之前把 vertexDC / vertexMC
  // 固定绑定到 location 0（与线上 bundle 里的补丁一致）。
  try {
    const originalShaderExtend = vtkShaderProgram?.extend;
    if (typeof originalShaderExtend === 'function' && !vtkShaderProgram.__medclawAttribPatch) {
      vtkShaderProgram.__medclawAttribPatch = true;
      vtkShaderProgram.extend = function patchedShaderExtend(publicAPI, model, initialValues) {
        originalShaderExtend(publicAPI, model, initialValues);
        const originalLink = publicAPI.link;
        if (typeof originalLink !== 'function') return;
        publicAPI.link = function patchedLink(...args) {
          try {
            if (!model.linked && model.handle && model.vertexShader) {
              const source = String(model.vertexShader.getSource?.() || '');
              const match = source.match(/(?:attribute|in)\s+vec[234]\s+(vertexDC|vertexMC)/);
              if (match && model.context) {
                model.context.bindAttribLocation(model.handle, 0, match[1]);
              }
            }
          } catch (error) {
            console.warn('[vtk-webgl-patch] shader 属性位置补丁失败:', error);
          }
          return originalLink.apply(publicAPI, args);
        };
      };
    }
  } catch (error) {
    console.warn('[vtk-webgl-patch] 无法安装 shader 属性位置补丁:', error);
  }

  console.log('[vtk-webgl-patch] 已安装 WebGL 上下文安全补丁');
}
