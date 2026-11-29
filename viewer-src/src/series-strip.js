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

  item.addEventListener('click', (event) => {
    event.preventDefault();
    event.stopPropagation();
    if (path === activePath) return;
    postToHost({ type: 'select', path });
  });

  return item;
}

export function installSeriesStrip() {
  window.__medclawSetSeriesStrip = (items, activePath) => {
    const strip = document.getElementById(STRIP_ID);
    const track = document.getElementById(TRACK_ID);
    if (!strip || !track) return { ok: false };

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
    return { ok: true, count: track.children.length };
  };
}
