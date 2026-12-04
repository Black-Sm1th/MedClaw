const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');

const qml = fs.readFileSync(path.resolve(__dirname, '../main.qml'), 'utf8')
  .replace(/\r\n/g, '\n');

function extractHandler(name) {
  const signature = '                    function ' + name + '(';
  const start = qml.indexOf(signature);
  assert.notEqual(start, -1, name + ' must exist');
  const open = qml.indexOf('{', start);
  let depth = 0;
  for (let i = open; i < qml.length; ++i) {
    if (qml[i] === '{') ++depth;
    if (qml[i] === '}' && --depth === 0)
      return qml.slice(start, i + 1);
  }
  throw new Error('Unterminated handler ' + name);
}

const handlers = [
  'onHistoryLoadStarted',
  'onHistoryLoadFailed',
  'onConnectionStateChanged',
  'onHistoryLoaded',
].map(extractHandler).join('\n');

let currentKey = 'task:A';
let clearCount = 0;
let loadedMessages;
const wsClient = { connectionState: 3 };
const chatModel = { clear: () => ++clearCount };
const newTaskRec = {
  sessionHistoryLoading: false,
  sessionHistoryError: false,
  currentSidebarSessionKey: () => currentKey,
  restoreChatSelectionState: messages => { loadedMessages = messages; },
  finishSidebarSessionLoad: () => { newTaskRec.sessionHistoryLoading = false; },
  refreshPendingQuestions: () => {},
};
const events = new Function('wsClient', 'chatModel', 'newTaskRec', handlers
  + '\nreturn { onHistoryLoadStarted, onHistoryLoadFailed, '
  + 'onConnectionStateChanged, onHistoryLoaded };')(wsClient, chatModel, newTaskRec);

events.onHistoryLoadStarted('task:A', true);
assert.equal(newTaskRec.sessionHistoryLoading, true);
assert.equal(clearCount, 1);
events.onHistoryLoadFailed('task:B');
assert.equal(newTaskRec.sessionHistoryLoading, true, 'an old session cannot end the current load');
assert.equal(newTaskRec.sessionHistoryError, false);
events.onHistoryLoaded(['message']);
assert.deepEqual(loadedMessages, ['message']);
assert.equal(newTaskRec.sessionHistoryLoading, false);

events.onHistoryLoadStarted('task:A', false);
assert.equal(clearCount, 1, 'reloading the current session preserves the displayed model');
events.onHistoryLoadFailed('task:A');
assert.equal(newTaskRec.sessionHistoryError, true);
assert.equal(newTaskRec.sessionHistoryLoading, false);
events.onHistoryLoadStarted('task:A', false);
assert.equal(newTaskRec.sessionHistoryError, false);
wsClient.connectionState = 0;
events.onConnectionStateChanged();
assert.equal(newTaskRec.sessionHistoryLoading, false);
assert.equal(newTaskRec.sessionHistoryError, true);

currentKey = 'task:B';
wsClient.connectionState = 3;
events.onHistoryLoadStarted('task:B', true);
assert.equal(clearCount, 2);
events.onHistoryLoadFailed('task:A');
assert.equal(newTaskRec.sessionHistoryLoading, true);

const waitingMatch = qml.match(/readonly property bool emptyChatWaiting:\s*([\s\S]*?)\n\s*property bool isNewTaskWelcome:/);
assert.ok(waitingMatch, 'loading state expression must exist');
const waiting = new Function('hasActiveTask', 'sessionHistoryLoading', 'hasMessages',
  'taskRunningNow', 'sessionHistoryError', 'return (' + waitingMatch[1] + ');');
assert.equal(waiting(true, true, false, false, false), true);
assert.equal(waiting(true, true, true, false, false), true);
assert.equal(waiting(true, false, false, false, false), false);
assert.equal(waiting(true, false, false, true, true), false);
assert.ok(!qml.includes('emptyChatWaitGuard'), 'a slow request must keep its loading state');

const sidebarStart = qml.indexOf('                function beginSidebarSessionSwitch() {');
const sidebarEnd = qml.indexOf('\n                }\n', sidebarStart);
assert.ok(sidebarStart >= 0 && sidebarEnd > sidebarStart);
const sidebarFunction = qml.slice(sidebarStart, sidebarEnd + '\n                }'.length);
const newSessionState = new Function(sidebarFunction + [
  'let sessionHistoryLoading = true;',
  'let sessionHistoryError = true;',
  'let sidebarStateSessionKey = "";',
  'let sessionInputFiles = [];',
  'let sessionArtifacts = [];',
  'let artifactHighlights = {};',
  'const splitMode = true;',
  'const officeTabs = { count: 0 };',
  'function currentSidebarSessionKey() { return "task:new"; }',
  'function hideResourcePopover() {}',
  'beginSidebarSessionSwitch();',
  'return { sessionHistoryLoading, sessionHistoryError, sidebarStateSessionKey };',
].join('\n'))();
assert.deepEqual(newSessionState, {
  sessionHistoryLoading: false,
  sessionHistoryError: false,
  sidebarStateSessionKey: 'task:new',
}, 'creating a session must not start a history load');

console.log('session history loading checks passed');
