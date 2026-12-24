'use strict';

// Run with node tests/tools/monitor_companion_test.js. The Sessions table shows the running
// profile's companion after Gufo's sessions, whichever server runs it, names that server, and
// shows a dash for what llama.cpp does not report.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

function node(tag = 'div') {
  return {
    tag, children: [], className: '', textContent: '', style: {}, hidden: false,
    tBodies: [], setAttribute() {}, addEventListener() {},
    append(...items) { this.children.push(...items); },
    replaceChildren(...items) { this.children = items; },
  };
}

function text(item) {
  if (typeof item === 'string') return item;
  return (item.textContent ?? '') + item.children.map(text).join('');
}

function page() {
  const nodes = new Map();
  const get = (id) => {
    if (!nodes.has(id)) {
      const item = node();
      item.tBodies = [node('tbody')];
      nodes.set(id, item);
    }
    return nodes.get(id);
  };
  const context = vm.createContext({
    document: { getElementById: get, createElement: node, addEventListener() {} },
    window: {}, requestAnimationFrame() {}, Intl, Map, Set, console,
  });
  vm.runInContext(fs.readFileSync('tools/monitor/static/app.js', 'utf8'), context);
  return { get, run: (code) => vm.runInContext(code, context) };
}

// Rows as text, one string per row.
function rows(p) {
  return p.get('sessions').tBodies[0].children.map((row) => row.children.map(text).join(' | '));
}

const gufoSlot = (id, model, processing) => ({
  id, model, n_ctx: 65536, processing, prompt_tokens: 1000, cached_tokens: 900, processed_tokens: 100,
  decoded_tokens: processing ? 40 : 0, decode_tps: processing ? 30 : 0, prefill_tps: 0,
});
const primary = { status: { state: 'ready' }, models: [{ id: 'qwen4' }], slots: [gufoSlot(0, 'qwen4', false)] };

function show(companion) {
  const p = page();
  p.run(`state = ${JSON.stringify({ ...primary, companion })}; streamUp = true; renderSessions(); renderPill();`);
  return { p, rows: rows(p), model: p.get('model').textContent };
}

// A native Gufo companion: Gufo's own session rows, named as the companion's.
let shown = show({
  server: 'gufo', profile: 'qwen4-glimmer', label: 'Qwen4 + Glimmer', port: 1238, state: 'ready', detail: '',
  model: 'glimmer-1.5', queued: 0, slots: [gufoSlot(0, 'glimmer-1.5', true), gufoSlot(1, 'glimmer-1.5', false)],
});
assert.match(shown.rows[0], /^qwen4 · Gufo · 1 session × 65,536 context$/);
assert.match(shown.rows[2], /^glimmer-1\.5 · Gufo companion :1238 · ready · 2 sessions × 65,536 context · 0 queued$/);
assert.match(shown.rows[3], /^#0 \| Generating \| 1,040 \/ 65,536 \| 1,000 \| 90 % \| 40 \| 30\.0$/);
assert.match(shown.rows[4], /^#1 \| Idle \|/);
assert.equal(shown.model, 'qwen4 · glimmer-1.5 (Gufo, ready)');

// A llama.cpp companion: a dash wherever llama.cpp reports nothing.
shown = show({
  server: 'llama.cpp', profile: 'qwen4-glimmer', label: 'Qwen4 + Glimmer', port: 1238, state: 'ready', detail: '',
  model: 'glimmer-1.5', sessions: 2, context: 81920, n_ctx: 163840, queued: null, slots: [
    { id: 0, n_ctx: 163840, processing: true, used_tokens: 1350, cached_tokens: 1000, processed_tokens: 200,
      decoded_tokens: 150, remaining: null, decode_tps: null, prefill_tps: 0 },
    { id: 1, n_ctx: 163840, processing: false, used_tokens: null, cached_tokens: null, processed_tokens: null,
      decoded_tokens: null, remaining: null, decode_tps: null, prefill_tps: null }],
});
assert.match(shown.rows[2], /^glimmer-1\.5 · llama\.cpp companion :1238 · ready · 2 sessions sharing 163,840 context$/);
assert.match(shown.rows[3], /^#0 \| Generating \| 1,350 \/ 163,840 \| 1,200 \| 83 % \| 150 \| —$/);
assert.match(shown.rows[4], /^#1 \| Idle \| — \| — \| — \| — \| $/);
assert.equal(shown.model, 'qwen4 · glimmer-1.5 (llama.cpp, ready)');

// Down: the reason, and no sessions.
shown = show({
  server: 'llama.cpp', profile: 'qwen4-glimmer', label: 'Qwen4 + Glimmer', port: 1238, state: 'down',
  detail: 'no answer on port 1238: Connection refused', model: 'glimmer-1.5', sessions: 2, context: 81920,
  n_ctx: null, queued: null, slots: null,
});
assert.match(shown.rows[2], /· down · 2 sessions sharing 163,840 context · no answer on port 1238/);
assert.equal(shown.rows[3], 'The companion server is not ready.');

// No companion: the table is Gufo's alone, as before.
const p = page();
p.run(`state = ${JSON.stringify({ ...primary, companion: null })}; streamUp = true; renderSessions(); renderPill();`);
assert.equal(rows(p).length, 2);
assert.match(rows(p)[0], /^qwen4 · 1 session × 65,536 context$/);
assert.equal(p.get('model').textContent, 'qwen4');
console.log('monitor companion: ok');
