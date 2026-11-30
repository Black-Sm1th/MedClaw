const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');

const html = fs.readFileSync(path.resolve(__dirname, '../web/chat_view.html'), 'utf8');

function extractFunction(name) {
  const marker = `function ${name}(`;
  const start = html.indexOf(marker);
  if (start < 0)
    throw new Error(`${name} not found in chat_view.html`);

  const bodyStart = html.indexOf('{', start + marker.length);
  let depth = 0;
  let quote = '';
  let escaped = false;
  for (let index = bodyStart; index < html.length; index += 1) {
    const character = html[index];
    if (quote) {
      if (escaped) escaped = false;
      else if (character === '\\') escaped = true;
      else if (character === quote) quote = '';
      continue;
    }
    if (character === '"' || character === "'" || character === '`') {
      quote = character;
    } else if (character === '{') {
      depth += 1;
    } else if (character === '}' && --depth === 0) {
      return html.slice(start, index + 1);
    }
  }
  throw new Error(`Unclosed ${name} in chat_view.html`);
}

const createRenderer = new Function('messages', 'conversationEndLabel', 'conversationRunning', `
  ${extractFunction('toolVisuallyComplete')}
  ${extractFunction('statusIcon')}
  ${extractFunction('turnToolsFinished')}
  return { toolVisuallyComplete, statusIcon, turnToolsFinished };
`);

const messages = [{
  msgRole: 'assistant',
  msgType: 'toolCall',
  hasToolResult: false,
  isCancelled: false,
  isError: false,
  toolResultText: 'Command aborted before exit code was captured',
}];
const stopped = createRenderer(messages, '用户主动结束任务', false);
assert.equal(stopped.toolVisuallyComplete(messages, 0, false), true,
  'an unresolved final tool must settle when its task has stopped');
assert.match(stopped.statusIcon(messages[0], true), /dot cancelled/,
  'a stopped final tool must show a terminal status');
assert.match(stopped.statusIcon({ isCancelled: true }, true), /dot cancelled/,
  'an unmatched aborted result must retain its cancelled status');
assert.equal(stopped.turnToolsFinished(-1), true,
  'a stopped final tool must not block the task-end row');
const returnedResult = { ...messages[0], hasToolResult: true };
assert.equal(stopped.toolVisuallyComplete([returnedResult], 0, false), true,
  'a late tool result must stay settled after its task has stopped');
assert.match(stopped.statusIcon(returnedResult, true), /toolSuccess\.png/,
  'a completed tool must retain its success icon after the task has stopped');
assert.match(stopped.statusIcon({ ...returnedResult, isError: true }, true), /dot error/,
  'a failed tool must retain its error icon after the task has stopped');

const running = createRenderer(messages, '', true);
assert.equal(running.toolVisuallyComplete(messages, 0, true), false,
  'the same pending tool must remain active while its conversation is running');

console.log('aborted tool render checks passed');
