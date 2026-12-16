import { installLutPicker } from './lut-picker.js';
import { paintSlice, projection, referenceClip, lookupTables, sampleRange } from './layer-sampling.js';

const styles = [
  ['soft','CT 软组织'], ['lung','CT 肺窗'], ['bone','CT 骨窗'],
  ['brain','CT 脑窗'], ['t1','MR T1',1320,700], ['t2','MR T2',1850,780],
  ['hot','热金属'], ['rainbow','彩虹'], ['jet','Jet'],
];

const el = id => document.getElementById(id);
const format = value => String(Number(value.toPrecision(6)));
function windowLevel(range) {
  return { width: range.upper-range.lower, center: (range.upper+range.lower)/2 };
}
function fromWindow(width, center) {
  return { lower: center-width/2, upper: center+width/2 };
}
function release(layer) {
  for (const v of layer.views.values()) v.canvas.remove();
  layer.views.clear();
}

// Only the reference is a Cornerstone actor. Overlay canvases share its projected
// slice and sit below Cornerstone annotations, masks and the HUD.
export function createDisplayLayers({ getViewports, load, applyReference, refresh, status, presets }) {
  let layers = [], entries = [], reference, active, correction;
  let pending = new Set();
  let serial = 0;
  const panel = document.createElement('section');
  panel.id = 'layerPanel';
  panel.hidden = true;
  panel.innerHTML = `
    <header>图层 <button id="open2d">2D 样式</button></header>
    <div id="imageLayers"></div>
    <select id="addLayer" aria-label="添加叠图"></select>
    <input type="file" id="layerFile" accept=".nii,.nii.gz,.mgz,.npy" hidden>
    <div id="layerHint"></div>
    <div id="layerNotice" role="status"></div>`;
  document.querySelector('.left .series-head').after(panel);
  const popup = document.createElement('section');
  popup.id = 'style2d';
  popup.hidden = true;
  popup.innerHTML = `
    <header>2D 显示样式<button id="close2d" aria-label="关闭 2D 样式">×</button></header>
    <select id="styleTarget" aria-label="当前图层"></select>
    <div class="style-grid"></div>
    <div class="style-pair">
      <label>窗宽<input id="layerWW" type="number" step="any" min="0"></label>
      <label>窗位<input id="layerWL" type="number" step="any"></label>
    </div>
    <div class="lut-control">
      <span>颜色表 · ${Object.keys(lookupTables).length}</span>
      <select id="layerLut" hidden aria-label="颜色表"></select>
      <button id="chooseLut" aria-label="选择颜色表" aria-expanded="false"></button>
      <label><input type="checkbox" id="layerLinear">线性插值</label>
    </div>
    <div class="style-opacity"><label><input type="checkbox" id="layerVisible">显示</label>
      <input type="range" id="layerOpacity" min="0" max="100" aria-label="不透明度"><output></output></div>`;
  document.querySelector('.viewport-area').append(popup);
  // sRGB component tables colour the reference's native grayscale output only.
  const defs = document.createElementNS('http://www.w3.org/2000/svg','svg');
  defs.style.cssText = 'position:absolute;width:0;height:0;pointer-events:none';
  const picker = installLutPicker(popup);
  document.body.append(defs);
  function referenceFilter(lut) {
    if (lut === 'grey') return '';
    if (!el('layer-'+lut)) {
      const { bytes } = lookupTables[lut];
      const channels = ['R','G','B'].map((c,i) => {
        const values = Array.from({length:256},(_,j) => (bytes[j*4+i]/255).toFixed(5));
        return `<feFunc${c} type="discrete" tableValues="${values.join(' ')}"/>`;
      });
      defs.insertAdjacentHTML('beforeend',`<filter id="layer-${lut}" color-interpolation-filters="sRGB"><feComponentTransfer>${channels.join('')}</feComponentTransfer></filter>`);
    }
    return 'url(#layer-'+lut+')';
  }

  function draw(vp) {
    const native = vp?.canvas;
    if (!reference || !native?.parentElement) return;
    native.style.opacity = String(reference.visible ? reference.opacity : 0);
    native.style.filter = referenceFilter(reference.lut);
    native.style.clipPath = layers[0] !== reference || reference.lut !== 'grey' ? referenceClip(vp) : '';
    if (layers.length === 1) return;
    let plane;
    // Walk backwards so the native canvas is never moved or replaced.
    let next = native.nextSibling;
    while (next?.classList?.contains('fusion-slice')) next = next.nextSibling;
    for (let i = layers.length-1; i >= 0; i--) {
      const layer = layers[i];
      if (layer === reference) { next = native; continue; }
      let view = layer.views.get(vp.id);
      if (!view) {
        const canvas = document.createElement('canvas');
        canvas.className = 'fusion-slice';
        canvas.dataset.layer = layer.id;
        view = { canvas };
        layer.views.set(vp.id,view);
      }
      const canvas = view.canvas;
      if (canvas.parentNode !== native.parentNode || canvas.nextSibling !== next)
        native.parentNode.insertBefore(canvas,next);
      next = canvas;
      canvas.style.opacity = String(layer.visible ? layer.opacity : 0);
      if (!layer.visible || !layer.opacity) continue;
      try {
        plane ||= projection(vp,correction);
        canvas.hidden = !plane;
        if (plane) paintSlice(layer,view,plane);
      } catch (error) {
        canvas.hidden = true;
        if (!view.failed) console.warn('图层投影暂不可用',error);
        view.failed = true;
      }
    }
  }
  function redraw() {
    getViewports().forEach(draw);
    refresh();
  }
  function open(on) {
    picker.close();
    popup.hidden = !on || !active;
    el('btnStyle2d').classList.toggle('active',!popup.hidden);
    el('btnStyle2d').setAttribute('aria-expanded',String(!popup.hidden));
    if (!popup.hidden) syncFields();
  }
  function syncFields() {
    if (!active) return;
    const { width, center } = windowLevel(active.range);
    el('layerWW').value = format(width);
    el('layerWL').value = format(center);
    el('styleTarget').value = active.id;
    picker.show(active.lut);
    el('layerLinear').checked = active.interpolate;
    el('layerVisible').checked = active.visible;
    el('layerOpacity').value = Math.round(active.opacity*100);
    popup.querySelector('output').textContent = el('layerOpacity').value+'%';
    popup.querySelectorAll('[data-style]').forEach(b => b.classList.toggle('active',b.dataset.style === active.preset));
  }
  function change(layer, props) {
    Object.assign(layer,props);
    if (props.range || props.lut || 'interpolate' in props) layer.preset = props.preset;
    if (layer === reference && (props.range || 'interpolate' in props)) {
      if (props.range) reference.custom = true;
      applyReference(reference);
    }
    const row = el('imageLayers').querySelector('[data-layer="'+layer.id+'"]');
    row.querySelector('input[type=checkbox]').checked = layer.visible;
    row.querySelector('input[type=range]').value = Math.round(layer.opacity*100);
    row.querySelector('output').textContent = Math.round(layer.opacity*100)+'%';
    updateHint();
    syncFields();
    redraw();
  }
  function select(layer) {
    active = layer;
    for (const row of el('imageLayers').children)
      row.classList.toggle('selected',row.dataset.layer === layer.id);
    syncFields();
    refresh();
  }
  function remove(layer) {
    if (layer === reference) return;
    release(layer);
    layers = layers.filter(l => l !== layer);
    if (active === layer) active = reference;
    render();
  }
  function render() {
    panel.hidden = !reference;
    el('btnStyle2d').disabled = !reference;
    const list = el('imageLayers'), target = el('styleTarget'), add = el('addLayer');
    list.replaceChildren();
    target.replaceChildren();
    add.replaceChildren(new Option(pending.size ? '正在读取叠图…' : '＋ 添加叠图',''));
    entries.forEach((f,i) => {
      if (!pending.has(f) && !layers.some(l => l.file === f)) add.add(new Option(f.name,String(i)));
    });
    add.add(new Option('从本地文件添加…','local'));
    layers.forEach((layer,i) => {
      const row = document.createElement('div');
      row.className = 'image-layer';
      row.dataset.layer = layer.id;
      const role = i ? '叠图 '+i : '底图';
      target.add(new Option(role+' · '+layer.name,layer.id));
      row.innerHTML = `
        <div><input type="checkbox" aria-label="显示图层">
          <button class="layer-title"></button><button class="delete-layer" title="移除图层">×</button></div>
        <div><button class="layer-role"></button><input type="range" min="0" max="100" aria-label="不透明度"><output></output></div>`;
      const title = row.querySelector('.layer-title');
      title.textContent = layer.name;
      title.title = layer.name+' · 编辑 2D 样式'+(layer === reference ? ' · 空间参考' : '');
      title.onclick = () => { select(layer); open(true); };
      const del = row.querySelector('.delete-layer');
      del.hidden = layer === reference;
      del.onclick = () => remove(layer);
      const roleBtn = row.querySelector('.layer-role');
      roleBtn.textContent = i ? '设底图' : '底图';
      roleBtn.disabled = !i;
      roleBtn.title = '只交换 2D 顺序，各层不透明度保持不变。3D 和测量使用原序列';
      roleBtn.onclick = () => {
        [layers[0],layers[i]] = [layer,layers[0]];
        active = layer;
        render();
        status('已交换 2D 顺序，若上层遮住底图，请调低上层不透明度','success');
      };
      const vis = row.querySelector('input[type=checkbox]');
      vis.checked = layer.visible;
      vis.onchange = () => change(layer,{ visible: vis.checked });
      const slider = row.querySelector('input[type=range]');
      slider.value = Math.round(layer.opacity*100);
      slider.oninput = () => change(layer,{ opacity: slider.value/100 });
      row.querySelector('output').textContent = slider.value+'%';
      row.onclick = () => { if (row.isConnected) select(layer); };
      if (i > 1) {
        const back = document.createElement('button');
        back.title = '向底图移动一层';
        back.textContent = '↑';
        back.onclick = () => {
          [layers[i-1],layers[i]] = [layer,layers[i-1]];
          active = layer;
          render();
        };
        del.before(back);
      }
      list.append(row);
    });
    if (active) { select(active); redraw(); }
    updateHint();
  }
  function updateHint() {
    const covered = layers.slice(1).some(l => l.visible && l.opacity === 1);
    el('layerHint').textContent = covered ? '上层不透明度为 100%，调低可见底图' : '';
  }
  async function add(file) {
    if (!reference || !file || pending.has(file)) return;
    const old = layers.find(l => l.file === file);
    if (old) return remove(old);
    const task = pending;
    task.add(file);
    el('layerNotice').textContent = '';
    render();
    try {
      const volume = await load(file);
      if (pending !== task) return;
      const range = sampleRange(volume.data,volume.slope,volume.intercept);
      active = { id: String(++serial), file, name: file.name, volume, views: new Map(),
        visible: true, opacity: .45, range, lut: layers.length % 2 ? 'hot' : 'jet', interpolate: true };
      layers.push(active);
      status('已叠加 '+file.name+' · 按物理坐标显示，未执行配准','success');
    } catch (err) {
      if (pending !== task) return;
      el('layerNotice').textContent = '叠图失败 · '+err.message;
      status(el('layerNotice').textContent,'error');
    } finally {
      if (pending === task) { task.delete(file); render(); }
    }
  }
  el('addLayer').onchange = e => {
    const value = e.target.value;
    e.target.value = '';
    if (value === 'local') el('layerFile').click();
    else if (value) void add(entries[Number(value)]);
  };
  el('layerFile').onchange = e => {
    const file = e.target.files[0];
    e.target.value = '';
    if (file) { entries.push(file); void add(file); }
  };
  el('btnStyle2d').onclick = el('open2d').onclick = () => open(popup.hidden);
  el('close2d').onclick = () => open(false);
  el('styleTarget').onchange = e => select(layers.find(l => l.id === e.target.value));
  el('layerLut').onchange = e => change(active,{ lut: e.target.value });
  el('layerLinear').onchange = e => change(active,{ interpolate: e.target.checked });
  el('layerVisible').onchange = e => change(active,{ visible: e.target.checked });
  el('layerOpacity').oninput = e => change(active,{ opacity: e.target.value/100 });
  el('layerWW').onchange = el('layerWL').onchange = () => {
    const width = el('layerWW').valueAsNumber, center = el('layerWL').valueAsNumber;
    if (width > 0 && Number.isFinite(width+Math.abs(center))) change(active,{ range: fromWindow(width,center) });
    else syncFields();
  };
  for (const [key,label,w,c] of styles) {
    const button = document.createElement('button');
    button.dataset.style = key;
    const width = presets[key]?.ww || w, center = presets[key]?.wl ?? c;
    button.title = width ? 'W '+width+' / L '+center : '保留窗宽窗位';
    button.innerHTML = `<img src="presets/2D-${key}.png" alt="" draggable="false">${label}`;
    button.onclick = () => change(active,{
      ...(width ? { range: fromWindow(width,center) } : {}),
      lut: width ? 'grey' : key, interpolate: true, preset: key,
    });
    popup.querySelector('.style-grid').append(button);
  }
  return {
    draw, add,
    close() { if (popup.hidden) return false; if (picker.close()) return true; open(false); return true; },
    reset() {
      pending = new Set();
      layers.forEach(release);
      layers = []; entries = [];
      active = reference = correction = null;
      getViewports().forEach(v => {
        if (v?.canvas) { v.canvas.style.opacity = ''; v.canvas.style.filter = ''; v.canvas.style.clipPath = ''; }
      });
      open(false);
      el('layerNotice').textContent = '';
      render();
    },
    start(name,range,files = [],transform) {
      correction = transform;
      entries = files;
      active = reference = { id: 'reference', name, range, visible: true, opacity: 1,
        lut: 'grey', interpolate: true, views: new Map() };
      layers = [reference];
      render();
      if (files.length) void add(files[0]);
    },
    get reference() { return reference; },
    get overlayWindow() {
      if (!active || active === reference) return null;
      const { width, center } = windowLevel(active.range);
      return { width: +width.toFixed(2), center: +center.toFixed(2) };
    },
    drag([x,y],size) {
      if (!active) return false;
      if (active === reference) { active.custom = true; return false; }
      const { width, center } = windowLevel(active.range);
      const step = width*2/Math.max(size,1);
      change(active,{ range: fromWindow(Math.max(.00001,width+x*step),center+y*step) });
      return true;
    },
    nativeRange(range,manual = false) {
      if (!reference || !range || range.upper <= range.lower) return;
      if (manual && reference.custom) reference.preset = null;
      reference.range = range;
      if (active === reference) syncFields();
    },
    setCompare(spec) {
      const layer = active && active !== reference ? active : layers.find(l => l !== reference);
      if (!layer) return { ok: false, visible: false, opacity: .45, name: '' };
      const props = {};
      if ('visible' in spec) props.visible = !!spec.visible;
      if (Number.isFinite(Number(spec.opacity))) props.opacity = Math.min(1, Math.max(0,Number(spec.opacity)));
      change(layer,props);
      return { ok: true, visible: layer.visible, opacity: layer.opacity, name: layer.name };
    },
    clear() {
      pending = new Set();
      layers.forEach(release);
      active = reference;
      layers = reference ? [reference] : [];
      render();
    },
  };
}
