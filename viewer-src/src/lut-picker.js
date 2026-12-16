import { lookupTables } from './layer-sampling.js';

const groups = ['全部','基础','科学','功能','单色','冷暖','分类'];
const aliases = {
  grey:'灰阶 灰度', invertedgrey:'反灰 反相', hot:'热金属', iron:'铁色',
  rainbow:'彩虹', fullrainbow:'全彩虹', reverserainbow:'反向彩虹', ocean:'海洋', desert:'沙漠',
  labels:'标签', red:'红', green:'绿', blue:'蓝', yellow:'黄', magenta:'品红', cyan:'青',
  inferno:'地狱火', magma:'岩浆', plasma:'等离子', abdomencolors:'腹部', genericanatomycolors:'解剖',
};

// Draw the exact 256 entries. The same bytes feed the compositor.
function swatch(table) {
  const bar = document.createElement('canvas');
  bar.width = 256;
  bar.height = 1;
  bar.setAttribute('aria-hidden','true');
  bar.getContext('2d').putImageData(new ImageData(table.bytes,256,1),0,0);
  return bar;
}

export function installLutPicker(popup) {
  const select = popup.querySelector('#layerLut');
  const button = popup.querySelector('#chooseLut');
  const chooser = document.createElement('section');
  chooser.id = 'lutChooser';
  chooser.hidden = true;
  chooser.innerHTML = `
    <header><button type="button" id="backLut">‹ 返回</button>颜色表 <span></span></header>
    <input type="search" aria-label="搜索颜色表" placeholder="搜索名称、灰阶、彩虹、Warm…">
    <nav></nav><div class="lut-list"></div>
    <small>颜色表仅改变图像显示，不修改 Mask 标签。</small>`;
  popup.append(chooser);
  const list = chooser.querySelector('.lut-list');
  const input = chooser.querySelector('input');
  let group = groups[0];
  const rows = [];
  function filter() {
    const q = input.value.trim().toLowerCase();
    let count = 0;
    for (const {table,row} of rows) {
      row.hidden = (group !== '全部' && table.group !== group) || !table.keywords.includes(q);
      if (!row.hidden) count++;
    }
    chooser.querySelector('header span').textContent = count+' / '+rows.length;
    chooser.querySelectorAll('nav button').forEach(b => b.setAttribute('aria-pressed',String(b.textContent === group)));
    list.classList.toggle('empty',!count);
    list.scrollTop = 0;
  }
  function close() {
    if (chooser.hidden) return false;
    chooser.hidden = true;
    popup.classList.remove('choosing-lut');
    button.setAttribute('aria-expanded','false');
    button.focus({preventScroll:true});
    return true;
  }
  for (const g of groups) {
    const b = document.createElement('button');
    b.textContent = g;
    b.onclick = () => { group = g; filter(); };
    chooser.querySelector('nav').append(b);
  }
  for (const g of groups.slice(1)) {
    for (const [id,table] of Object.entries(lookupTables)) {
      if (table.group !== g) continue;
      select.add(new Option(table.name,id));
      const row = document.createElement('button');
      row.dataset.lut = id;
      row.append(swatch(table),document.createTextNode(table.name));
      row.onclick = () => {
        select.value = id;
        select.dispatchEvent(new Event('change',{bubbles:true}));
        close();
      };
      table.keywords = [id,g,aliases[id],id.startsWith('warm')?'暖色':id.startsWith('cool')?'冷色':''].join(' ');
      list.append(row);
      rows.push({table,row});
    }
  }
  button.onclick = () => {
    input.value = '';
    group = '全部';
    chooser.hidden = false;
    popup.classList.add('choosing-lut');
    button.setAttribute('aria-expanded','true');
    filter();
    input.focus();
    list.querySelector('[aria-pressed=true]')?.scrollIntoView({block:'nearest'});
  };
  chooser.querySelector('#backLut').onclick = close;
  input.oninput = filter;
  chooser.onkeydown = e => {
    if (e.key === 'Escape') { e.preventDefault(); e.stopPropagation(); close(); }
    if (e.key === 'Enter' && e.target === input) {
      e.preventDefault();
      list.querySelector('button:not([hidden])')?.click();
    }
    if (e.key === 'ArrowDown' || e.key === 'ArrowUp') {
      e.preventDefault();
      const visible = rows.filter(r => !r.row.hidden).map(r => r.row);
      const i = visible.indexOf(e.target);
      visible[i<0 ? 0 : i+(e.key==='ArrowDown'?1:-1)]?.focus();
    }
  };
  return {
    close,
    show(id) {
      select.value = id;
      if (button.dataset.lut === id) return;
      const table = lookupTables[id];
      button.dataset.lut = id;
      const label = document.createElement('span');
      label.textContent = table.name;
      button.replaceChildren(swatch(table),label);
      button.title = table.name+' · 共 '+rows.length+' 种颜色表';
      for (const {row} of rows) row.setAttribute('aria-pressed',String(row.dataset.lut === id));
    },
  };
}
