// 直接执行 main.qml 中的工作区逻辑，模拟会话切换、首条消息和后台重载。
const fs = require('node:fs');
const path = require('node:path');
const assert = require('node:assert/strict');
const vm = require('node:vm');
const qml = fs.readFileSync(path.resolve(__dirname, '../main.qml'), 'utf8').replace(/\r\n/g, '\n');

function extract(name) {
  const start = qml.indexOf('                function ' + name + '(');
  const end = qml.indexOf('\n                }\n', start);
  assert.ok(start >= 0 && end > start, 'missing QML function ' + name);
  return qml.slice(start, end + '\n                }'.length);
}

const code = [
  'currentSidebarSessionKey', 'beginSidebarSessionSwitch', 'finishSidebarSessionLoad',
  'setSessionInputs', 'restoreSessionInputs', 'appendSessionInputs', 'removeSplitRoot',
  'enterSplitWorkspace', 'exitSplit', 'ensureWorkspace', 'officeTabKey', 'findOfficeTab',
  'activateOfficeTab', 'nextOfficeTabIndex', 'closeOfficeTabNow', 'medicalPathKey',
  'rememberMedicalPath', 'forgetMedicalPath', 'seriesStripItems', 'syncReaderSeriesStrip',
  'doSendMessage',
].map(extract).join('\n');

function workspace() {
  const records = new Map();
  const tabs = [];
  const cancelled = [];
  const strips = [];
  const draftSwitches = [];
  const noop = () => {};
  const ui = {
    wsClient: {
      currentViewSessionKey: '', currentTaskSessionKey: '', connectionState: 3,
      prepareTaskWorkspace: () => 'C:/work', setPendingCollaborationAgents: noop,
      currentSessionInputFiles() { return records.get(this.currentViewSessionKey) || []; },
      replaceCurrentSessionInputFiles(files) {
        assert.ok(this.currentViewSessionKey);
        records.set(this.currentViewSessionKey, JSON.parse(JSON.stringify(files)));
        return true;
      },
    },
    officeTabs: {
      get count() { return tabs.length; }, get: i => tabs[i],
      setProperty: (i, key, value) => { tabs[i][key] = value; },
      remove: i => tabs.splice(i, 1),
    },
    officeViewsRepeater: { itemAt: i => ({ officeView: {
      cancel: () => cancelled.push(tabs[i].sessionKey),
      setSeriesStrip: (items, active) => strips.push([items.length, active]),
    } }) },
    sidebarStateSessionKey: '', sidebarVisibilityBySession: {}, submittingFirstMessage: false,
    splitViewEnabled: true, splitMode: false, splitMiddleCollapsed: false, splitMiddleTab: 'files',
    splitReaderFullscreen: false, sessionInputFiles: [], medicalHistory: [], readerThumbs: {},
    activeOfficeTabIndex: -1, selectedOfficeFile: {}, officePanelMaximized: false,
    officePanelSizeManuallySet: false, artifactSidebarMode: 'list', artifactSidebarVisible: false,
    get officeDocumentVisible() { return this.artifactSidebarMode !== 'list'; },
    setReaderFullscreen: on => { ui.splitReaderFullscreen = on; },
    treeRowMenu: { close: noop }, hideResourcePopover: noop, rebuildSessionArtifacts: noop,
    refreshArtifactGroups: noop, Qt: { callLater: fn => fn() }, console: { log: noop },
    fileTreeProvider: { reset: noop, describeAll: paths => paths.map(path => ({ path })) },
    sessionHistoryLoading: false, sessionHistoryError: false, viewingControllerSession: true,
    textInputArea: {
      attachedFiles: [],
      switchDraft: (from, to, clear) => draftSwitches.push([from, to, !!clear]),
    }, window: {},
    dropdownSelectionWorkSpace: { rememberRecentFolder: noop },
    imagingDomainPromptBlock: () => '', commitChatSelections: noop,
    $MainViewController: { sendMessage: () => select('A') },
  };
  ui.newTaskRec = ui;
  vm.runInNewContext(code, ui);
  function select(key) {
    ui.wsClient.currentViewSessionKey = key;
    ui.beginSidebarSessionSwitch();
  }
  function open(file, kind = 'medical') {
    tabs.push({ sessionKey: ui.sidebarStateSessionKey, path: file, kind });
    if (kind === 'medical') ui.rememberMedicalPath(file, file);
    ui.activateOfficeTab(tabs.length - 1);
  }
  return { ui, records, tabs, cancelled, strips, draftSwitches, select, open };
}

// 首条消息才分配会话。发送前的目录和影像须保留，引用子项不重复挂载。
{
  const { ui, records, tabs, cancelled, strips, draftSwitches, select, open } = workspace();
  ui.appendSessionInputs([{ path: 'C:/case', isDir: true }], false);
  open('C:/case/a.nii');
  assert.equal(records.size, 0);
  ui.doSendMessage('read', [{ path: 'C:/case/a.nii' }, { path: 'C:/other.txt' }]);
  assert.deepEqual(records.get('A').map(f => f.path), ['C:/case', 'C:/other.txt']);
  assert.equal(ui.submittingFirstMessage, false);
  assert.deepEqual(draftSwitches, [], 'first send adopts the draft workspace');
  assert.equal(tabs[0].sessionKey, 'A');
  assert.equal(ui.splitMiddleTab, 'reader');
  assert.deepEqual(cancelled, []);
  ui.splitReaderFullscreen = true;
  ui.splitSelection = ['C:/case/a.nii'];
  ui.splitMiddleCollapsed = true;
  select('B');
  assert.deepEqual(draftSwitches, [['A', 'B', false]]);
  assert.deepEqual(cancelled, ['A']);
  assert.equal(ui.splitReaderFullscreen, false);
  assert.equal(ui.splitSelection.length, 0);
  assert.equal(ui.sessionInputFiles.length, 0);
  assert.equal(ui.medicalHistory.length, 0);
  assert.equal(ui.activeOfficeTabIndex, -1);
  assert.equal(ui.artifactSidebarMode, 'list');
  assert.equal(ui.splitMiddleTab, 'files');
  assert.equal(records.has('B'), false);
  ui.appendSessionInputs([{ path: 'C:/B.txt' }], false);
  open('C:/case/a.nii');
  select('A');
  assert.deepEqual(draftSwitches.at(-1), ['B', 'A', false]);
  assert.deepEqual(cancelled, ['A', 'B']);
  assert.equal(ui.splitMiddleCollapsed, true);
  assert.equal(ui.splitMiddleTab, 'reader');
  assert.equal(ui.activeOfficeTabIndex, 0);
  assert.equal(ui.sessionInputFiles.length, 2);
  assert.deepEqual(strips.at(-1), [1, 'C:/case/a.nii']);
  ui.forgetMedicalPath('C:/case/a.nii');
  assert.equal(tabs.length, 1);
  assert.equal(tabs[0].sessionKey, 'B', 'removal must respect the session even for identical paths');
  select('B');
  assert.equal(ui.medicalHistory.length, 1);
  assert.equal(ui.activeOfficeTabIndex, 0, 'restore by path after tab indices change');
  assert.equal(ui.sessionInputFiles[0].path, 'C:/B.txt');
  ui.removeSplitRoot('c:\\b.TXT');
  select('A');
  select('B');
  assert.deepEqual(records.get('B'), []);
  assert.equal(ui.sessionInputFiles.length, 0);
  assert.equal(ui.splitMode, false);
}

// 从空白草稿进入历史对话，不能把草稿归到旧会话，也不能改写已保存的树。
{
  const { ui, records, tabs, draftSwitches, select, open } = workspace();
  records.set('A', [{ path: 'C:/saved' }]);
  ui.appendSessionInputs([{ path: 'C:/draft' }], false);
  open('C:/draft.nii');
  select('A');
  assert.equal(tabs.length, 0);
  assert.equal(ui.medicalHistory.length, 0);
  assert.equal(ui.sessionInputFiles[0].path, 'C:/saved');
  assert.equal(ui.splitMode, true);
  assert.equal(ui.appendSessionInputs([{ path: 'c:/SAVED' }], false), 0);
  select('');
  assert.equal(ui.splitMode, false);
  assert.equal(ui.sessionInputFiles.length, 0);
  ui.appendSessionInputs([{ path: 'C:/new' }], false);
  ui.beginSidebarSessionSwitch(true);
  assert.equal(ui.sessionInputFiles.length, 0);
  assert.deepEqual(draftSwitches, [['', 'A', false], ['A', '', false], ['', '', false]]);
  ui.beginSidebarSessionSwitch(true, true);
  assert.deepEqual(draftSwitches.at(-1), ['', '', true], 'account change clears all drafts');
}

// 文档预览和编辑不被历史刷新打断。过期的快照不能打开其他会话的标签。
{
  const { ui, tabs, records, cancelled, select, open } = workspace();
  select('A');
  assert.equal(ui.artifactSidebarVisible, false);
  open('C:/a.docx', 'office');
  ui.officePanelMaximized = true;
  for (const mode of ['preview', 'edit']) {
    ui.artifactSidebarMode = mode;
    ui.sessionHistoryLoading = true;
    ui.finishSidebarSessionLoad();
    assert.equal(ui.sessionHistoryLoading, false);
    assert.equal(ui.artifactSidebarMode, mode);
    assert.equal(ui.officePanelMaximized, true);
    assert.equal(ui.activeOfficeTabIndex, 0);
  }
  select('B');
  assert.equal(ui.activeOfficeTabIndex, -1);
  assert.deepEqual(cancelled, []);
  records.set('B', [{ path: 'C:/from-history' }]);
  ui.finishSidebarSessionLoad();
  assert.equal(ui.sessionInputFiles[0].path, 'C:/from-history');
  select('A');
  assert.equal(ui.activeOfficeTabIndex, 0);
  assert.equal(ui.officePanelMaximized, true);
  select('B');
  tabs.length = 0;
  select('A');
  assert.equal(ui.artifactSidebarMode, 'list');
  assert.equal(ui.artifactSidebarVisible, true);
  assert.equal(ui.officePanelMaximized, false);
}

console.log('sidebar restore checks passed');
