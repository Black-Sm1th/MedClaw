/**
 * 阅片台顶部「序列缩略图条」的页面侧实现。
 *
 * 宿主（viewer-host-qt/qml/MedicalImageView.qml）通过
 *   window.__medclawSetSeriesStrip(items, activePath)
 * 下发 [{ path, name, thumb }]；用户点条目 / 点「×」时，页面用
 *   console.log('MEDCLAW_MEDVIEW:' + JSON.stringify({ type, path }))
 * 回传给宿主（宿主解析 console 里的 MEDCLAW_MEDVIEW: 前缀）。
 *
 * 这段逻辑 2026-11-18 是手打进 bundle 的（build/ 被清空后 src 里没有了），
 * 这里按 bundle 里的行为原样补回：active 态、缩略图/占位、hover 才显示的「×」、
 * 删除时先加 strip-item-removing 再通知宿主（由宿主决定后续切换）。
 */

const STRIP_ID = 'seriesStrip';
const TRACK_ID = 'seriesStripTrack';
const VIEWER_PROTOCOL = 'MEDCLAW_MEDVIEW:';

function postToHost(payload) {
  console.log(VIEWER_PROTOCOL + JSON.stringify(payload));
}

function fileNameOf(path) {
  return String(path || '').split(/[\\/]/).pop() || '';
}

function buildItem(entry, activePath) {
  const path = String(entry && entry.path || '');
  if (!path) return null;

  const item = document.createElement('button');
  item.type = 'button';
  item.className = 'strip-item' + (path === activePath ? ' active' : '');
  item.title = String(entry && entry.name || path);

  const thumb = document.createElement('span');
  thumb.className = 'strip-thumb';
  const thumbSrc = String(entry && entry.thumb || '');
  if (thumbSrc) {
    const img = document.createElement('img');
    img.src = thumbSrc;
    thumb.appendChild(img);
  } else {
    thumb.textContent = '▣';
  }

  const label = document.createElement('span');
  label.className = 'strip-name';
  label.textContent = String(entry && entry.name || fileNameOf(path));

  item.appendChild(thumb);
  item.appendChild(label);

  const del = document.createElement('span');
  del.className = 'strip-del';
  del.title = '从列表移除';
  del.textContent = '×';
  del.setAttribute('role', 'button');
  del.addEventListener('click', (event) => {
    event.preventDefault();
    event.stopPropagation();
    postToHost({ type: 'remove', path });
    item.classList.add('strip-item-removing');
  });
  item.appendChild(del);

  const canFuse = typeof window !== 'undefined'
    && typeof window.__medclawCanFuseSeries === 'function'
    && window.__medclawCanFuseSeries(path);
  if (path !== activePath && canFuse) {
    const cmp = document.createElement('span');
    cmp.className = 'strip-cmp';
    cmp.title = '切换此序列的 2D 叠加';
    cmp.textContent = '叠加';
    cmp.setAttribute('role', 'button');
    cmp.addEventListener('click', (event) => {
      event.preventDefault();
      event.stopPropagation();
      if (typeof window !== 'undefined' && typeof window.__medclawFuseSeries === 'function') {
        window.__medclawFuseSeries(path);
      } else {
        postToHost({ type: 'fuse', path });
      }
    });
    item.appendChild(cmp);
  }

  item.addEventListener('click', (event) => {
    event.preventDefault();
    event.stopPropagation();
    if (path === activePath) return;
    postToHost({ type: 'select', path });
  });

  return item;
}

/**
 * 自定义横向滚动条：Qt WebEngine / headless Chromium 用的是 overlay
 * scrollbar（不滚动时不占位、看不见），序列多了就找不到「怎么回去看之前的」。
 * 这里在缩略图条底部画一条常驻的滚动条，可拖动、可点击跳转。
 */
function ensureScrollbar(strip, track) {
  let bar = strip.querySelector('.series-strip-scrollbar');
  if (!bar) {
    bar = document.createElement('div');
    bar.className = 'series-strip-scrollbar';
    const thumb = document.createElement('div');
    thumb.className = 'series-strip-thumb';
    bar.appendChild(thumb);
    strip.appendChild(bar);

    const maxLeft = () => Math.max(0, track.scrollWidth - track.clientWidth);
    const sync = () => {
      const max = maxLeft();
      if (max <= 0) {
        bar.style.display = 'none';
        return;
      }
      bar.style.display = 'block';
      const viewWidth = track.clientWidth;
      const thumbWidth = Math.max(28, Math.round(viewWidth * viewWidth / track.scrollWidth));
      thumb.style.width = thumbWidth + 'px';
      const travel = Math.max(0, viewWidth - thumbWidth);
      thumb.style.transform = `translateX(${Math.round(travel * (track.scrollLeft / max))}px)`;
    };

    let dragging = false;
    let dragStartX = 0;
    let dragStartLeft = 0;
    thumb.addEventListener('pointerdown', (event) => {
      dragging = true;
      dragStartX = event.clientX;
      dragStartLeft = track.scrollLeft;
      try { thumb.setPointerCapture(event.pointerId); } catch { /* ignore */ }
      event.preventDefault();
      event.stopPropagation();
    });
    thumb.addEventListener('pointermove', (event) => {
      if (!dragging) return;
      const max = maxLeft();
      const travel = Math.max(0, track.clientWidth - thumb.getBoundingClientRect().width);
      if (travel <= 0 || max <= 0) return;
      track.scrollLeft = Math.max(0, Math.min(max,
        dragStartLeft + ((event.clientX - dragStartX) * max) / travel));
    });
    const endDrag = (event) => {
      if (!dragging) return;
      dragging = false;
      try { thumb.releasePointerCapture(event.pointerId); } catch { /* ignore */ }
    };
    thumb.addEventListener('pointerup', endDrag);
    thumb.addEventListener('pointercancel', endDrag);
    // 点轨道空白处：跳到对应比例
    bar.addEventListener('pointerdown', (event) => {
      if (event.target === thumb) return;
      const rect = bar.getBoundingClientRect();
      if (rect.width <= 0) return;
      const ratio = Math.max(0, Math.min(1, (event.clientX - rect.left) / rect.width));
      track.scrollLeft = maxLeft() * ratio;
      event.preventDefault();
    });

    track.addEventListener('scroll', sync, { passive: true });
    window.addEventListener('resize', sync);
    bar.__medclawSync = sync;
  }
  if (bar.__medclawSync) bar.__medclawSync();
  return bar;
}

let refresh = null;
export function refreshSeriesStrip() { refresh?.(); }

export function installSeriesStrip() {
  // 缩略图条是横向滚动：鼠标只有竖向滚轮时，把滚轮转成横向滚动，
  // 否则序列一多只能拖滚动条。
  const track = document.getElementById(TRACK_ID);
  if (track && !track.dataset.wheelBound) {
    track.dataset.wheelBound = '1';
    track.addEventListener('wheel', (event) => {
      const max = track.scrollWidth - track.clientWidth;
      if (max <= 0) return;
      const delta = Math.abs(event.deltaY) >= Math.abs(event.deltaX) ? event.deltaY : event.deltaX;
      if (!delta) return;
      event.preventDefault();
      track.scrollLeft = Math.max(0, Math.min(max, track.scrollLeft + delta));
    }, { passive: false });
  }

  window.__medclawSetSeriesStrip = (items, activePath) => {
    const strip = document.getElementById(STRIP_ID);
    const track = document.getElementById(TRACK_ID);
    if (!strip || !track) return { ok: false };

    refresh = () => window.__medclawSetSeriesStrip(items,activePath);
    const list = Array.isArray(items) ? items : [];
    if (list.length === 0) {
      strip.hidden = true;
      track.innerHTML = '';
      document.body.classList.remove('has-series-strip');
      return { ok: true, count: 0 };
    }

    strip.hidden = false;
    document.body.classList.add('has-series-strip');
    track.innerHTML = '';

    const active = String(activePath || '');
    list.forEach((entry) => {
      const item = buildItem(entry, active);
      if (item) track.appendChild(item);
    });

    const current = track.querySelector('.strip-item.active');
    if (current && current.scrollIntoView) {
      current.scrollIntoView({ block: 'nearest', inline: 'nearest' });
    }
    ensureScrollbar(strip, track);
    return { ok: true, count: track.children.length };
  };
}
