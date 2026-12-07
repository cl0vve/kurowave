import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { execFileSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, '..');
const htmlPath = path.join(repoRoot, 'ui', 'dist', 'index.html');
const html = fs.readFileSync(htmlPath, 'utf8');

function assert(cond, msg) {
  if (!cond) throw new Error(msg);
}

// 1. Static hygiene & contrast token assertions
assert(!html.includes('\u2014'), 'Found prohibited em dash in ui/dist/index.html');
assert(!/#(C62835|B2202C|F25460|E63946)|230,\s*57,\s*70/i.test(html), 'Found leftover crimson hex/rgb accent in UI');
assert(html.includes('--accent-fill: #D4FF00'), 'Missing Touge Chartreuse #D4FF00 theme token');
assert(html.includes('--accent-ink: #0B0C0E'), 'Missing dark #0B0C0E button ink token');
assert(html.includes('min="-12" max="12"'), 'Missing [-12, +12] dB EQ slider range');
assert(html.includes('Frequency Bands (-12 dB to +12 dB)'), 'Missing updated EQ heading range');

const modMatch = html.match(/<script type="module">([\s\S]*?)<\/script>/);
assert(modMatch, 'Module <script> not found');
const markup = html.slice(0, modMatch.index);
const js = modMatch[1];

const htmlIds = new Set([...markup.matchAll(/\bid="([^"]+)"/g)].map((m) => m[1]));
const jsRefs = new Set([
  ...[...js.matchAll(/\$\(\s*["']#([a-zA-Z0-9_-]+)["']\s*\)/g)].map((m) => m[1]),
  ...[...js.matchAll(/getElementById\(\s*["']([a-zA-Z0-9_-]+)["']\s*\)/g)].map((m) => m[1]),
]);
const missingIds = [...jsRefs].filter((id) => !htmlIds.has(id));
assert(missingIds.length === 0, `JS references missing DOM IDs: ${missingIds.join(', ')}`);

// 2. Syntax check via node --check
const tmpJs = path.join(repoRoot, 'tests', '.tmp_ui_syntax.mjs');
fs.writeFileSync(tmpJs, js, 'utf8');
try {
  execFileSync(process.execPath, ['--check', tmpJs], { stdio: 'pipe' });
} finally {
  fs.rmSync(tmpJs, { force: true });
}

// 3. Boot UI functions in isolated DOM harness to verify QR generation & DOM stability
function makeEl(id) {
  let _html = '';
  let htmlWrites = 0;
  const children = [];
  const el = {
    id,
    hidden: false,
    disabled: false,
    value: '',
    textContent: '',
    title: '',
    dataset: {},
    style: { cssText: '', setProperty() {} },
    classList: { toggle() {}, add() {}, remove() {} },
    children,
    setAttribute() {},
    getAttribute() { return null; },
    removeAttribute() {},
    addEventListener() {},
    querySelector() { return null; },
    append(...nodes) { children.push(...nodes); },
    appendChild(node) { children.push(node); return node; },
    get innerHTML() { return _html; },
    set innerHTML(v) { _html = String(v); htmlWrites++; children.length = 0; },
    get _htmlWrites() { return htmlWrites; },
  };
  return el;
}

const elCache = new Map();
for (const id of htmlIds) elCache.set(id, makeEl(id));
const stubDoc = {
  activeElement: null,
  querySelector(sel) {
    if (sel.startsWith('#')) return elCache.get(sel.slice(1)) || null;
    return null;
  },
  querySelectorAll() { return []; },
  getElementById(id) { return elCache.get(id) || null; },
  createElement(tag) { return makeEl(tag); },
};

const instrumentedJs = js
  .replace(/\ninit\(\);\s*$/, '\n')
  + '\nglobalThis.__ui = { renderQrSvg, renderSavedPlaylists, renderQueueItems, switchView, refreshDiagnostics, setState: (s, c, q, on) => { state = s; cfg = c; _queueData = q; bridgeOnline = on; } };\n';

const ctx = {
  document: stubDoc,
  console,
  TextEncoder,
  Uint8Array,
  Array,
  Math,
  Infinity,
  Number,
  String,
  Boolean,
  Map,
  Set,
  Date,
  setTimeout: () => 1,
  clearTimeout: () => {},
  fetch: async () => ({ ok: true, json: async () => ({ tools: {}, logs: [] }) }),
  EventSource: class { close() {} },
  navigator: {},
  globalThis: null,
};
ctx.globalThis = ctx;
vm.createContext(ctx);
vm.runInContext(instrumentedJs, ctx);

const ui = ctx.__ui;

// Verify dynamic QR generation (V1..V3 structure)
for (const url of ['http://10.0.0.1:80', 'http://192.168.1.2:8420', 'http://10.0.0.45:8420/custom-long-test-path-v3-check']) {
  const svg = ui.renderQrSvg(url);
  assert(svg.startsWith('<svg role="img"'), `Invalid QR SVG root for ${url}`);
  const vb = svg.match(/viewBox="0 0 (\d+) (\d+)"/);
  assert(vb && vb[1] === vb[2], `Invalid QR viewBox for ${url}`);
}

// Verify DOM stability: repeated renders with unchanged data must NOT rewrite innerHTML on every tick
const sampleCfg = {
  saved_playlists: [{ name: 'Touge', source: 'spotify', url: 'https://open.spotify.com/playlist/123' }],
};
const sampleQueue = {
  current_index: 0,
  items: [
    { index: 0, title: 'Track A', artist: 'Artist A', duration_ms: 180000 },
    { index: 1, title: 'Track B', artist: 'Artist B', duration_ms: 200000 },
  ],
};
ui.setState({}, sampleCfg, sampleQueue, true);

ui.renderSavedPlaylists('spotify');
ui.renderSavedPlaylists('spotify');
assert(elCache.get('saved-list')._htmlWrites === 1,
  `Expected saved-list innerHTML writes === 1 on unchanged renders, got ${elCache.get('saved-list')._htmlWrites}`);

ui.renderQueueItems();
ui.renderQueueItems();
assert(elCache.get('queue-list')._htmlWrites === 1,
  `Expected queue-list innerHTML writes === 1 on unchanged renders, got ${elCache.get('queue-list')._htmlWrites}`);

console.log('UI & QR assertions passed.');
