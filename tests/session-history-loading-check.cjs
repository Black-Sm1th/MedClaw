const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');

const qml = fs.readFileSync(path.resolve(__dirname, '../main.qml'), 'utf8')
  .replace(/\r\n/g, '\n');

function extractFunction(name, from = 0) {
  const marker = `function ${name}(`;
  const start = qml.indexOf(marker, from);
  assert.notEqual(start, -1, `${name} must exist`);
  const open = qml.indexOf('{', start);
  let depth = 0;
  for (let i = open; i < qml.length; ++i) {
    if (qml[i] === '{') ++depth;
    if (qml[i] === '}' && --depth === 0)
      return qml.slice(start, i + 1);
  }
  throw new Error(`Unterminated function ${name}`);
}

const connectionStart = qml.indexOf('function onHistoryLoadStarted(');
const handlers = ['onHistoryLoadStarted', 'onHistoryLoadFailed',
  'onConnectionStateChanged', 'onHistoryLoaded']
  .map(name => extractFunction(name, connectionStart)).join('\n');
const switches = [];
const wsClient = {
  connectionState: 3,
  currentTaskSessionKey: 'task:A',
  currentViewSessionKey: 'task:A',
  switchTaskSession: key => switches.push(['task', key]),
  switchCollaborationViewSession: key => switches.push(['child', key]),
};
let clearCount = 0;
let loadedMessages;
const chatModel = { clear: () => ++clearCount };
const newTaskRec = {
  sessionHistoryLoading: false,
  sessionHistoryError: false,
  currentSidebarSessionKey: () => wsClient.currentViewSessionKey || wsClient.currentTaskSessionKey,
  restoreChatSelectionState: messages => { loadedMessages = messages; },
  finishSidebarSessionLoad: () => { newTaskRec.sessionHistoryLoading = false; },
  refreshPendingQuestions: () => {},
};
newTaskRec.retrySessionHistory = new Function('wsClient', 'currentSidebarSessionKey',
  `${extractFunction('retrySessionHistory')}\nreturn retrySessionHistory;`)(
    wsClient, newTaskRec.currentSidebarSessionKey);
const events = new Function('wsClient', 'chatModel', 'newTaskRec',
  `${handlers}\nreturn { onHistoryLoadStarted, onHistoryLoadFailed,
    onConnectionStateChanged, onHistoryLoaded };`)(wsClient, chatModel, newTaskRec);

const waitingMatch = qml.match(/readonly property bool emptyChatWaiting:\s*([\s\S]*?)\n\s*property bool isNewTaskWelcome:/);
assert.ok(waitingMatch, 'loading visibility must be defined');
const waiting = new Function('hasActiveTask', 'sessionHistoryLoading', 'hasMessages',
  'taskRunningNow', 'sessionHistoryError', `return (${waitingMatch[1]});`);

events.onHistoryLoadStarted('task:A', true);
assert.equal(clearCount, 1, 'switching sessions clears the previous transcript');
assert.equal(waiting(true, newTaskRec.sessionHistoryLoading, false, false, false), true);
assert.equal(waiting(true, newTaskRec.sessionHistoryLoading, true, false, false), true,
  'the previous transcript cannot hide the loading indicator');
assert.ok(!qml.includes('emptyChatWaitGuard') && !qml.includes('emptyChatWaitExpired'),
  'a slow history request must not expire into the empty state');
assert.match(qml, /id: chatWebView\s+visible: newTaskRec\.hasMessages && !newTaskRec\.sessionHistoryLoading/,
  'the previous transcript stays hidden while history is loading');
assert.match(qml, /id: emptyChatHint\s+visible: newTaskRec\.hasActiveTask && !newTaskRec\.emptyChatWaiting/,
  'the empty state stays hidden while history is loading');
events.onHistoryLoadFailed('task:B');
assert.equal(newTaskRec.sessionHistoryLoading, true, 'another session cannot end the load');
events.onHistoryLoaded(['message']);
assert.deepEqual(loadedMessages, ['message']);
assert.equal(newTaskRec.sessionHistoryLoading, false);

events.onHistoryLoadStarted('task:A', false);
assert.equal(clearCount, 1, 'reloading the same session preserves its model');
events.onHistoryLoaded([]);
assert.equal(waiting(true, newTaskRec.sessionHistoryLoading, false, false, false), false,
  'an empty successful response shows the empty state');

events.onHistoryLoadStarted('task:A', false);
events.onHistoryLoadFailed('task:A');
assert.equal(newTaskRec.sessionHistoryError, true);
assert.equal(newTaskRec.sessionHistoryLoading, false);
assert.equal(waiting(true, false, false, true, true), false,
  'a failed load remains visible even if the task is running');
newTaskRec.retrySessionHistory();
assert.deepEqual(switches.pop(), ['task', 'task:A']);

events.onHistoryLoadStarted('task:A', false);
wsClient.connectionState = 0;
events.onConnectionStateChanged();
assert.equal(newTaskRec.sessionHistoryError, true);
assert.equal(newTaskRec.sessionHistoryLoading, false);
wsClient.connectionState = 3;
events.onConnectionStateChanged();
assert.deepEqual(switches.pop(), ['task', 'task:A'], 'reconnection retries the interrupted load');

wsClient.currentViewSessionKey = 'child:A';
newTaskRec.retrySessionHistory();
assert.deepEqual(switches.pop(), ['child', 'child:A'], 'retry stays on the selected child session');
events.onHistoryLoadStarted('child:A', true);
events.onHistoryLoadFailed('task:A');
assert.equal(newTaskRec.sessionHistoryLoading, true, 'a late failure must not affect the selected child');

const sidebarSwitch = new Function(extractFunction('beginSidebarSessionSwitch') + `
  let sessionHistoryLoading = true;
  let sessionHistoryError = true;
  let sidebarStateSessionKey = '';
  let sessionInputFiles = [];
  let sessionArtifacts = [];
  let artifactHighlights = {};
  const splitMode = true;
  const officeTabs = { count: 0 };
  function currentSidebarSessionKey() { return 'task:new'; }
  function hideResourcePopover() {}
  beginSidebarSessionSwitch();
  return { sessionHistoryLoading, sessionHistoryError };
`);
assert.deepEqual(sidebarSwitch(), { sessionHistoryLoading: false, sessionHistoryError: false },
  'creating a session does not start a history request');

console.log('session history loading checks passed');
