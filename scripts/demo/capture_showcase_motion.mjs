#!/usr/bin/env node
/**
 * Capture deterministic 960x540 PNG frames from a motion page (default:
 * demo-site/ecommerce-motion.html; plain cut: demo-site/ecommerce-motion-plain.html)
 * using headless Microsoft Edge over the Chrome DevTools Protocol (CDP).
 *
 * No npm dependencies. On Node 20, run with --experimental-websocket:
 *   node --experimental-websocket scripts/demo/capture_showcase_motion.mjs \
 *     --out-root artifacts/ecommerce-showcase --fps 12 --duration-ms 18000
 *
 * The page itself is loaded from file:// (no local HTTP server required) with
 * ?capture=1, which disables its preview RAF loop. Each frame is produced by
 * calling window.__renderAt(tMs), waiting two animation frames for paint, and
 * taking a Page.captureScreenshot PNG.
 */

import { spawn, spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import fs from 'node:fs/promises';
import fsSync from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(HERE, '..', '..');
const DEFAULT_PAGE = path.join(REPO_ROOT, 'demo-site', 'ecommerce-motion.html');
const DEFAULT_OUT_ROOT = path.join(REPO_ROOT, 'artifacts', 'ecommerce-showcase');
const DEFAULT_EDGE = process.env.EDGE_PATH || 'C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe';
// Defaults preserve the 18 s engineering cut. The CLI can override fps/durationMs
// (and therefore the expected frame count) for other fixed-spec motion pages.
const SPEC = { width: 960, height: 540, fps: 12, durationMs: 18000, expectFrames: 216 };

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

function printHelp() {
  process.stdout.write(`Usage:
  node --experimental-websocket scripts/demo/capture_showcase_motion.mjs [options]

Options:
  --out-root <dir>        Root for timestamped motion_<timestamp>/ run dirs (default: artifacts/ecommerce-showcase)
  --out-dir <dir>         Explicit run directory (overrides timestamped name; frames/ is recreated)
  --page <path>           Motion page to capture (default: demo-site/ecommerce-motion.html)
  --edge <path>           Microsoft Edge executable (default: ${DEFAULT_EDGE})
  --fps <n>               Capture frame rate; must match page metadata (default: 12)
  --duration-ms <ms>      Timeline duration; must match page metadata (default: 18000; plain cut 25000)
  --start-frame <n>       First frame index (inclusive; default: 0)
  --end-frame <n>         Last frame index (inclusive; default: totalFrames - 1)
  --frames <list>         Comma-separated frame indices for iteration (e.g. 6,58,98,150,172,210)
  --keep-frames           Explicitly keep frames/ (frames are always kept for the assembly step)
  --ready-timeout-ms <ms> Timeout for page load + window.__ready (default: 30000)
  -h, --help              Show this help

Output:
  <run-dir>/frames/frame_0000.png ...
  <run-dir>/capture_manifest.json

A partial capture (--frames or a non-full --start-frame/--end-frame range) is marked
complete=false in the manifest and is rejected by the GIF assembly script.
`);
}

function parseInteger(value, name, { min = null, max = null } = {}) {
  if (!/^-?\d+$/.test(String(value))) throw new Error(`${name} must be an integer, got: ${value}`);
  const n = Number(value);
  if (!Number.isSafeInteger(n)) throw new Error(`${name} out of range: ${value}`);
  if (min !== null && n < min) throw new Error(`${name} must be >= ${min}, got: ${n}`);
  if (max !== null && n > max) throw new Error(`${name} must be <= ${max}, got: ${n}`);
  return n;
}

function parseArgs(argv) {
  const opts = {
    outRoot: DEFAULT_OUT_ROOT,
    outDir: null,
    page: DEFAULT_PAGE,
    edge: DEFAULT_EDGE,
    fps: SPEC.fps,
    durationMs: SPEC.durationMs,
    startFrame: 0,
    endFrame: null,
    frameList: null,
    keepFrames: false,
    readyTimeoutMs: 30000,
    help: false
  };
  for (let i = 0; i < argv.length; i++) {
    const raw = argv[i];
    if (raw === '-h' || raw === '--help') { opts.help = true; continue; }
    if (raw === '--keep-frames') { opts.keepFrames = true; continue; }
    if (!raw.startsWith('--')) throw new Error(`Unexpected positional argument: ${raw}`);
    const eq = raw.indexOf('=');
    const key = eq >= 0 ? raw.slice(0, eq) : raw;
    let value;
    if (eq >= 0) value = raw.slice(eq + 1);
    else {
      if (i + 1 >= argv.length) throw new Error(`Missing value for ${key}`);
      value = argv[++i];
    }
    switch (key) {
      case '--out-root': opts.outRoot = value; break;
      case '--out-dir': opts.outDir = value; break;
      case '--page': opts.page = value; break;
      case '--edge': opts.edge = value; break;
      case '--fps': opts.fps = Number(value); break;
      case '--duration-ms': opts.durationMs = Number(value); break;
      case '--start-frame': opts.startFrame = parseInteger(value, key, { min: 0 }); break;
      case '--end-frame': opts.endFrame = parseInteger(value, key, { min: 0 }); break;
      case '--frames': {
        const parts = value.split(',').map((s) => s.trim()).filter(Boolean);
        if (!parts.length) throw new Error('--frames requires at least one frame index');
        opts.frameList = [...new Set(parts.map((p) => parseInteger(p, '--frames item', { min: 0 })))].sort((a, b) => a - b);
        break;
      }
      case '--ready-timeout-ms': opts.readyTimeoutMs = parseInteger(value, key, { min: 1000, max: 300000 }); break;
      default: throw new Error(`Unknown option: ${key}`);
    }
  }
  if (!Number.isFinite(opts.fps) || opts.fps <= 0) throw new Error('--fps must be a positive number');
  if (!Number.isFinite(opts.durationMs) || opts.durationMs <= 0) throw new Error('--duration-ms must be a positive number');
  if (opts.frameList && opts.endFrame !== null) throw new Error('Use either --frames or --end-frame, not both');
  return opts;
}

function pad4(n) { return String(n).padStart(4, '0'); }
function timestampLocal(d = new Date()) {
  const p = (v) => String(v).padStart(2, '0');
  return `${d.getFullYear()}${p(d.getMonth() + 1)}${p(d.getDate())}_${p(d.getHours())}${p(d.getMinutes())}${p(d.getSeconds())}`;
}

async function resolveRunDir(opts) {
  if (opts.outDir) {
    const dir = path.resolve(process.cwd(), opts.outDir);
    await fs.mkdir(dir, { recursive: true });
    return dir;
  }
  const root = path.resolve(process.cwd(), opts.outRoot);
  await fs.mkdir(root, { recursive: true });
  const stamp = timestampLocal();
  for (let n = 1; n <= 99; n++) {
    const suffix = n === 1 ? '' : `_${String(n).padStart(2, '0')}`;
    const dir = path.join(root, `motion_${stamp}${suffix}`);
    try {
      await fs.mkdir(dir);
      return dir;
    } catch (error) {
      if (error && error.code === 'EEXIST') continue;
      throw error;
    }
  }
  throw new Error('Could not allocate a unique motion run directory');
}

function pngSize(buffer) {
  if (buffer.length < 24 || buffer.subarray(0, 8).toString('hex') !== '89504e470d0a1a0a') {
    throw new Error('CDP captureScreenshot did not return a PNG');
  }
  return { width: buffer.readUInt32BE(16), height: buffer.readUInt32BE(20) };
}

class CdpClient {
  constructor(wsUrl) {
    this.wsUrl = wsUrl;
    this.ws = null;
    this.nextId = 1;
    this.pending = new Map();
    this.handlers = new Map();
    this.closed = false;
  }

  async connect(timeoutMs = 15000) {
    if (typeof WebSocket !== 'function') {
      throw new Error('Global WebSocket is unavailable. Run Node 20 with --experimental-websocket.');
    }
    await new Promise((resolve, reject) => {
      let settled = false;
      const timer = setTimeout(() => {
        if (settled) return;
        settled = true;
        reject(new Error('Timed out connecting to Edge DevTools WebSocket'));
      }, timeoutMs);
      let ws;
      try { ws = new WebSocket(this.wsUrl); } catch (error) { clearTimeout(timer); reject(error); return; }
      this.ws = ws;
      ws.addEventListener('open', () => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        resolve();
      });
      ws.addEventListener('error', () => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        reject(new Error('Failed to connect to Edge DevTools WebSocket'));
      });
      ws.addEventListener('message', (event) => this._onMessage(event));
      ws.addEventListener('close', () => {
        this.closed = true;
        for (const pending of this.pending.values()) {
          pending.reject(new Error('CDP WebSocket closed'));
        }
        this.pending.clear();
      });
    });
  }

  _onMessage(event) {
    let message;
    try { message = JSON.parse(typeof event.data === 'string' ? event.data : Buffer.from(event.data).toString('utf8')); }
    catch { return; }
    if (message.id) {
      const pending = this.pending.get(message.id);
      if (!pending) return;
      this.pending.delete(message.id);
      if (message.error) pending.reject(new Error(`${pending.method}: ${message.error.message || JSON.stringify(message.error)}`));
      else pending.resolve(message.result || {});
      return;
    }
    if (message.method) {
      const list = this.handlers.get(message.method);
      if (list) for (const fn of [...list]) { try { fn(message.params || {}, message.sessionId); } catch { /* keep CDP dispatch alive */ } }
    }
  }

  on(method, fn) {
    if (!this.handlers.has(method)) this.handlers.set(method, []);
    this.handlers.get(method).push(fn);
    return () => {
      const list = this.handlers.get(method);
      if (!list) return;
      const i = list.indexOf(fn);
      if (i >= 0) list.splice(i, 1);
    };
  }

  send(method, params = {}, sessionId = undefined, timeoutMs = 30000) {
    if (this.closed || !this.ws) return Promise.reject(new Error(`CDP socket is not open (${method})`));
    const id = this.nextId++;
    const payload = { id, method, params };
    if (sessionId) payload.sessionId = sessionId;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        if (this.pending.delete(id)) reject(new Error(`CDP timeout after ${timeoutMs} ms: ${method}`));
      }, timeoutMs);
      this.pending.set(id, {
        method,
        resolve: (value) => { clearTimeout(timer); resolve(value); },
        reject: (error) => { clearTimeout(timer); reject(error); }
      });
      try { this.ws.send(JSON.stringify(payload)); }
      catch (error) { clearTimeout(timer); this.pending.delete(id); reject(error); }
    });
  }

  close() {
    this.closed = true;
    try { if (this.ws) this.ws.close(); } catch { /* ignore */ }
  }
}

async function waitForDevTools(profileDir, child, timeoutMs = 25000) {
  const portFile = path.join(profileDir, 'DevToolsActivePort');
  const started = Date.now();
  while (Date.now() - started < timeoutMs) {
    if (child.exitCode !== null) throw new Error(`Edge exited before DevTools became available (exit ${child.exitCode})`);
    if (fsSync.existsSync(portFile)) {
      const lines = (await fs.readFile(portFile, 'utf8')).trim().split(/\r?\n/);
      const port = Number(lines[0]);
      const wsPath = lines[1];
      if (Number.isInteger(port) && port > 0 && wsPath) {
        try {
          const response = await fetch(`http://127.0.0.1:${port}/json/version`);
          if (response.ok) {
            const version = await response.json();
            const wsUrl = version.webSocketDebuggerUrl || `ws://127.0.0.1:${port}${wsPath}`;
            return { port, wsUrl, version };
          }
        } catch { /* endpoint not ready yet; retry */ }
      }
    }
    await sleep(100);
  }
  throw new Error(`Timed out waiting for Edge DevToolsActivePort in ${profileDir}`);
}

async function waitForExit(child, timeoutMs) {
  if (child.exitCode !== null) return true;
  return await new Promise((resolve) => {
    let done = false;
    const finish = (value) => { if (done) return; done = true; clearTimeout(timer); resolve(value); };
    const timer = setTimeout(() => finish(false), timeoutMs);
    child.once('exit', () => finish(true));
    child.once('close', () => finish(true));
  });
}

async function main() {
  let opts;
  try { opts = parseArgs(process.argv.slice(2)); }
  catch (error) {
    process.stderr.write(`Error: ${error.message}\n\n`);
    printHelp();
    process.exitCode = 2;
    return;
  }
  if (opts.help) { printHelp(); return; }

  const exactFrames = opts.fps * opts.durationMs / 1000;
  const totalFrames = Math.round(exactFrames);
  if (!Number.isFinite(totalFrames) || totalFrames <= 0 || Math.abs(totalFrames - exactFrames) > 1e-9) {
    throw new Error(`fps * durationMs / 1000 must be a positive integer frame count; got fps=${opts.fps}, durationMs=${opts.durationMs}, frames=${exactFrames}`);
  }
  const summaryProbeAtMs = Math.round(opts.durationMs * 17 / 18);

  const pagePath = path.resolve(process.cwd(), opts.page);
  if (!fsSync.existsSync(pagePath)) throw new Error(`Motion page not found: ${pagePath}`);
  const edgePath = path.isAbsolute(opts.edge) ? opts.edge : path.resolve(process.cwd(), opts.edge);
  if (!fsSync.existsSync(edgePath)) throw new Error(`Edge executable not found: ${edgePath}`);

  let frameIndices;
  let startFrame = null;
  let endFrame = null;
  if (opts.frameList) {
    frameIndices = opts.frameList.filter((i) => i >= 0 && i < totalFrames);
    if (frameIndices.length !== opts.frameList.length) throw new Error(`--frames indices must be in [0, ${totalFrames - 1}]`);
  } else {
    startFrame = opts.startFrame;
    endFrame = opts.endFrame === null ? totalFrames - 1 : opts.endFrame;
    if (endFrame < startFrame) throw new Error(`--end-frame (${endFrame}) must be >= --start-frame (${startFrame})`);
    if (endFrame >= totalFrames) throw new Error(`--end-frame must be <= ${totalFrames - 1}`);
    frameIndices = [];
    for (let i = startFrame; i <= endFrame; i++) frameIndices.push(i);
  }
  const complete = !opts.frameList && startFrame === 0 && endFrame === totalFrames - 1;
  const pageUrl = `${pathToFileURL(pagePath).href}?capture=1`;

  const runDir = await resolveRunDir(opts);
  const framesDir = path.join(runDir, 'frames');
  const manifestPath = path.join(runDir, 'capture_manifest.json');
  await fs.rm(framesDir, { recursive: true, force: true });
  await fs.mkdir(framesDir, { recursive: true });

  const profileDir = await fs.mkdtemp(path.join(os.tmpdir(), 'bustub-motion-edge-'));
  const edgeArgs = [
    '--headless=new',
    '--disable-gpu',
    '--hide-scrollbars',
    '--remote-debugging-port=0',
    `--user-data-dir=${profileDir}`,
    '--no-first-run',
    '--no-default-browser-check',
    '--disable-extensions',
    '--disable-background-networking',
    '--disable-component-update',
    '--disable-sync',
    '--disable-translate',
    '--disable-features=Translate,MediaRouter,OptimizationHints',
    '--metrics-recording-only',
    '--mute-audio',
    `--window-size=${SPEC.width},${SPEC.height}`,
    '--force-device-scale-factor=1',
    '--disable-dev-shm-usage',
    'about:blank'
  ];

  let child = null;
  let stderrTail = '';
  let cdp = null;
  let targetId = null;
  let sessionId = null;
  let captureError = null;
  let cleanupInfo = { browserClosed: false, childExited: false, profileRemoved: false, forcedKill: false };
  const consoleErrors = [];
  const warnings = [];
  const frames = [];
  const startedAt = new Date();
  const startedMono = performance.now();

  async function cleanup() {
    try {
      if (cdp && targetId) {
        await Promise.race([cdp.send('Target.closeTarget', { targetId }, sessionId || undefined, 3000).catch(() => {}), sleep(1200)]);
      }
    } catch { /* ignore */ }
    try {
      if (child && child.exitCode === null) {
        if (cdp && !cdp.closed) {
          cdp.send('Browser.close', {}, undefined, 3000).catch(() => {});
          await sleep(250);
        }
        let exited = await waitForExit(child, 3500);
        if (!exited) {
          cleanupInfo.forcedKill = true;
          try { spawnSync('taskkill', ['/PID', String(child.pid), '/T', '/F'], { windowsHide: true, stdio: 'ignore' }); } catch { /* ignore */ }
          exited = await waitForExit(child, 2500);
        }
        cleanupInfo.childExited = exited || child.exitCode !== null;
      } else {
        cleanupInfo.childExited = true;
      }
      if (cdp) { cdp.close(); cdp = null; }
    } catch (error) {
      warnings.push(`browser cleanup: ${error.message}`);
    }
    for (let attempt = 0; attempt < 24; attempt++) {
      try {
        await fs.rm(profileDir, { recursive: true, force: true });
        if (!fsSync.existsSync(profileDir)) { cleanupInfo.profileRemoved = true; break; }
      } catch { /* Edge may still be releasing files */ }
      await sleep(250);
    }
    cleanupInfo.browserClosed = cleanupInfo.childExited;
    if (!cleanupInfo.profileRemoved) warnings.push(`temporary Edge profile was not fully removed: ${profileDir}`);
  }

  try {
    child = spawn(edgePath, edgeArgs, { stdio: ['ignore', 'ignore', 'pipe'], windowsHide: true });
    child.stderr.on('data', (chunk) => { stderrTail = (stderrTail + chunk.toString('utf8')).slice(-16000); });
    process.stdout.write(`[capture] Edge: ${edgePath}\n[capture] page:  ${pageUrl}\n[capture] run:   ${runDir}\n[capture] frames: ${frameIndices.length} of ${totalFrames}${complete ? ' (complete)' : ' (partial)'}\n`);

    const devtools = await waitForDevTools(profileDir, child);
    cdp = new CdpClient(devtools.wsUrl);
    cdp.on('Runtime.exceptionThrown', (params, sid) => {
      if (sid !== sessionId) return;
      const details = params.exceptionDetails || {};
      consoleErrors.push({ kind: 'exception', text: details.exception?.description || details.text || 'Uncaught exception' });
    });
    cdp.on('Runtime.consoleAPICalled', (params, sid) => {
      if (sid !== sessionId) return;
      if (params.type === 'error' || params.type === 'assert') {
        consoleErrors.push({ kind: `console.${params.type}`, text: (params.args || []).map((a) => a.value ?? a.description ?? '').join(' ') });
      }
    });
    cdp.on('Log.entryAdded', (params, sid) => {
      if (sid !== sessionId) return;
      if (params.entry && params.entry.level === 'error') {
        consoleErrors.push({ kind: 'log', text: `${params.entry.text}${params.entry.url ? ` (${params.entry.url})` : ''}` });
      }
    });
    await cdp.connect();

    const browserVersion = await cdp.send('Browser.getVersion');
    const created = await cdp.send('Target.createTarget', { url: 'about:blank' });
    targetId = created.targetId;
    if (!targetId) throw new Error('Target.createTarget returned no targetId');
    const attached = await cdp.send('Target.attachToTarget', { targetId, flatten: true });
    sessionId = attached.sessionId;
    if (!sessionId) throw new Error('Target.attachToTarget returned no sessionId');

    const send = (method, params = {}, timeoutMs = 30000) => cdp.send(method, params, sessionId, timeoutMs);
    await send('Page.enable');
    await send('Runtime.enable');
    try { await send('Log.enable'); } catch { /* Log domain is optional on older builds */ }
    await send('Emulation.setDeviceMetricsOverride', {
      width: SPEC.width, height: SPEC.height, deviceScaleFactor: 1, mobile: false, screenWidth: SPEC.width, screenHeight: SPEC.height
    });
    try { await send('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-reduced-motion', value: 'no-preference' }] }); } catch { /* non-fatal */ }

    const evaluate = async (expression, { awaitPromise = false, returnByValue = true } = {}) => {
      const result = await send('Runtime.evaluate', { expression, awaitPromise, returnByValue, userGesture: false });
      if (result.exceptionDetails) {
        const detail = result.exceptionDetails.exception?.description || result.exceptionDetails.text || 'evaluation failed';
        throw new Error(`Page evaluation failed: ${detail}`);
      }
      return result.result ? result.result.value : undefined;
    };

    await send('Page.navigate', { url: pageUrl });

    const readyDeadline = Date.now() + opts.readyTimeoutMs;
    let state = { ready: false, error: null, readyState: 'unknown' };
    while (Date.now() < readyDeadline) {
      try {
        state = await evaluate(`(() => ({ ready: window.__ready === true, error: window.__motionError || null, readyState: document.readyState }))()`);
      } catch {
        state = { ready: false, error: null, readyState: 'loading' };
      }
      if (state.error) throw new Error(`Motion page reported an initialization error: ${state.error}`);
      if (state.ready) break;
      await sleep(80);
    }
    if (!state.ready) throw new Error(`Timed out after ${opts.readyTimeoutMs} ms waiting for window.__ready (document.readyState=${state.readyState})`);

    const meta = await evaluate(`window.__motionMeta || null`);
    if (!meta) throw new Error('window.__motionMeta is missing');
    if (meta.width !== SPEC.width || meta.height !== SPEC.height || meta.fps !== opts.fps || meta.durationMs !== opts.durationMs || meta.frames !== totalFrames) {
      throw new Error(`Page motion meta does not match capture spec (${SPEC.width}x${SPEC.height}, ${opts.fps} fps, ${opts.durationMs} ms, ${totalFrames} frames): ${JSON.stringify(meta)}`);
    }

    const pageInfo = await evaluate(`(() => {
      const stage = document.getElementById('stage');
      const sr = stage ? stage.getBoundingClientRect() : null;
      const F = (weight, px) => document.fonts.check(weight + ' ' + px + 'px "Microsoft YaHei UI"');
      return {
        title: document.title,
        url: location.href,
        viewport: { innerWidth, innerHeight, devicePixelRatio },
        document: { scrollWidth: document.documentElement.scrollWidth, scrollHeight: document.documentElement.scrollHeight, bodyScrollWidth: document.body.scrollWidth, bodyScrollHeight: document.body.scrollHeight },
        stage: sr ? { x: sr.x, y: sr.y, width: sr.width, height: sr.height } : null,
        fonts: { yahei: F(400, 16), yaheiBold: F(700, 28), mono: document.fonts.check('600 14px "Cascadia Mono"') },
        captureClass: document.body.classList.contains('capture'),
        ready: window.__ready === true
      };
    })()`);

    if (pageInfo.viewport.innerWidth !== SPEC.width || pageInfo.viewport.innerHeight !== SPEC.height || pageInfo.viewport.devicePixelRatio !== 1) {
      throw new Error(`Unexpected viewport metrics: ${JSON.stringify(pageInfo.viewport)}`);
    }
    if (!pageInfo.stage || Math.abs(pageInfo.stage.x) > 0.01 || Math.abs(pageInfo.stage.y) > 0.01 || Math.abs(pageInfo.stage.width - SPEC.width) > 0.01 || Math.abs(pageInfo.stage.height - SPEC.height) > 0.01) {
      throw new Error(`Stage is not pinned to a 960x540 viewport origin: ${JSON.stringify(pageInfo.stage)}`);
    }

    const frameStyle = `(() => {
      const stage = document.getElementById('stage');
      const style = stage ? getComputedStyle(stage) : null;
      return style ? { position: style.position, left: style.left, top: style.top, width: style.width, height: style.height, transform: style.transform } : null;
    })()`;
    const stageStyle = await evaluate(frameStyle);

    const captureStart = performance.now();
    for (let pos = 0; pos < frameIndices.length; pos++) {
      const index = frameIndices[pos];
      const tMs = Math.round((index * 1000 / opts.fps) * 1000) / 1000;
      await evaluate(`(() => { window.__renderAt(${tMs.toFixed(3)}); return true; })()`);
      await evaluate(`new Promise((resolve) => requestAnimationFrame(() => requestAnimationFrame(() => resolve(true))))`, { awaitPromise: true });
      const shot = await send('Page.captureScreenshot', { format: 'png', fromSurface: true, captureBeyondViewport: false }, 30000);
      const buffer = Buffer.from(shot.data, 'base64');
      const size = pngSize(buffer);
      if (size.width !== SPEC.width || size.height !== SPEC.height) {
        throw new Error(`Frame ${index} PNG is ${size.width}x${size.height}, expected ${SPEC.width}x${SPEC.height}`);
      }
      const name = `frame_${pad4(index)}.png`;
      const file = path.join(framesDir, name);
      await fs.writeFile(file, buffer);
      frames.push({
        index,
        tMs,
        file: `frames/${name}`,
        bytes: buffer.length,
        width: size.width,
        height: size.height,
        sha256: createHash('sha256').update(buffer).digest('hex')
      });
      if (pos === 0 || pos === frameIndices.length - 1 || (pos + 1) % 12 === 0) {
        const elapsed = ((performance.now() - captureStart) / 1000).toFixed(1);
        process.stdout.write(`[capture] frame ${String(index).padStart(4, '0')} (${pos + 1}/${frameIndices.length}) t=${tMs.toFixed(1)} ms · ${buffer.length} B · ${elapsed} s elapsed\n`);
      }
    }
    const captureSeconds = (performance.now() - captureStart) / 1000;

    // Collect fact assertions + screen text proof for the verification trail.
    const factChecksResult = await evaluate(`window.__factChecks || []`);
    const factsOk = Array.isArray(factChecksResult) && factChecksResult.length > 0 && factChecksResult.every((f) => f && f.ok === true);
    if (!factsOk) throw new Error(`In-page fact checks failed or were missing (${Array.isArray(factChecksResult) ? factChecksResult.length : 0} checks)`);

    // Read the rendered text at a held summary moment (17.0 s for the 18 s cut,
    // ~23.6 s for the 25 s cut) for manifest provenance.
    await evaluate(`(() => { window.__renderAt(${summaryProbeAtMs}); return true; })()`);
    await evaluate(`new Promise((resolve) => requestAnimationFrame(() => requestAnimationFrame(() => resolve(true))))`, { awaitPromise: true });
    const summaryText = await evaluate(`(() => { const s = document.getElementById('scene-5'); return s ? s.innerText.replace(/\\s+/g, ' ').trim() : ''; })()`);
    const summaryChecks = await evaluate(`(() => ({
      pass: document.getElementById('s5-pass')?.textContent || '',
      checks: document.getElementById('s5-checks')?.textContent || '',
      run: document.getElementById('s5-run')?.textContent || '',
      duration: document.getElementById('s5-duration')?.textContent || '',
      acts: Array.from(document.querySelectorAll('.act-card')).map((c) => c.innerText.replace(/\\s+/g, ' ').trim())
    }))()`);
    const layoutProbe = await evaluate(`(() => {
      const pick = (id) => {
        const e = document.getElementById(id);
        if (!e) return null;
        const cs = getComputedStyle(e);
        const r = e.getBoundingClientRect();
        return { id, opacity: cs.opacity, inlineOpacity: e.style.opacity, display: cs.display, visibility: cs.visibility, color: cs.color, zIndex: cs.zIndex,
          rect: { x: Number(r.x.toFixed(2)), y: Number(r.y.toFixed(2)), width: Number(r.width.toFixed(2)), height: Number(r.height.toFixed(2)) },
          parent: e.parentElement ? (e.parentElement.id || e.parentElement.className) : null, text: e.innerText.replace(/\\s+/g, ' ').trim().slice(0, 90) };
      };
      return { atMs: ${summaryProbeAtMs}, s5Footer: pick('s5-footer'), s5Body: pick('s5-body'), s5Panel: pick('s5-panel'), timeline: pick('timeline') };
    })()`);

    if (consoleErrors.length) {
      throw new Error(`Console/runtime errors during capture: ${consoleErrors.map((e) => `${e.kind}: ${e.text}`).join(' | ')}`);
    }

    const endedAt = new Date();
    const manifest = {
      schema: 'bustub-ecommerce-motion-capture/1',
      generatedAt: endedAt.toISOString(),
      generatedAtLocal: endedAt.toString(),
      complete,
      dataRunId: meta.runId,
      page: { path: pagePath, url: pageUrl, title: pageInfo.title },
      edge: {
        path: edgePath,
        product: browserVersion.product || null,
        revision: browserVersion.revision || null,
        userAgent: browserVersion.userAgent || null,
        protocolVersion: browserVersion.protocolVersion || null,
        jsVersion: browserVersion.jsVersion || null
      },
      spec: {
        width: SPEC.width, height: SPEC.height, fps: opts.fps, durationMs: opts.durationMs,
        totalFrames, startFrame, endFrame, requestedFrameIndices: frameIndices,
        capturedFrames: frames.length, fullRange: !opts.frameList && startFrame === 0 && endFrame === totalFrames - 1,
        format: 'png', fromSurface: true, deviceScaleFactor: 1
      },
      capture: {
        startedAt: startedAt.toISOString(), endedAt: endedAt.toISOString(),
        elapsedSeconds: Number(((performance.now() - startedMono) / 1000).toFixed(3)),
        screenshotSeconds: Number(captureSeconds.toFixed(3)),
        keepFrames: true, keepFramesFlag: opts.keepFrames,
        profileDirRemoved: true,
        requestMode: 'file:// + ?capture=1 + window.__renderAt(tMs); double-RAF paint; Page.captureScreenshot',
        frameTimingNote: `Frames are captured at i*1000/fps ms. GIF assembly uses centisecond delays (12 fps => 80/90 ms mix) that sum to ${opts.durationMs} ms.`
      },
      output: {
        runDir,
        framesDir,
        manifestPath,
        runDirRelativeToRepo: path.relative(REPO_ROOT, runDir).replace(/\\/g, '/')
      },
      motionMeta: meta,
      pageMetrics: {
        viewport: pageInfo.viewport,
        document: pageInfo.document,
        stage: pageInfo.stage,
        stageStyle,
        fonts: pageInfo.fonts,
        captureClass: pageInfo.captureClass,
        ready: pageInfo.ready
      },
      factChecks: factChecksResult,
      factChecksPassed: factChecksResult.length,
      consoleErrors,
      warnings,
      summaryProbeAtMs,
      summaryProbeText: summaryText,
      summaryProbe: summaryChecks,
      layoutProbe,
      frames
    };
    await fs.writeFile(manifestPath, JSON.stringify(manifest, null, 2) + '\n', 'utf8');

    const bytes = frames.reduce((sum, f) => sum + f.bytes, 0);
    process.stdout.write(`[capture] OK · ${frames.length} PNG frames · ${(bytes / 1048576).toFixed(2)} MiB · facts ${factChecksResult.length} ✓ · console errors 0\n`);
    process.stdout.write(`[capture] manifest: ${manifestPath}\n`);
    process.stdout.write(JSON.stringify({
      runDir, framesDir, manifestPath, complete, capturedFrames: frames.length,
      firstFrame: frames[0], lastFrame: frames[frames.length - 1],
      factChecksPassed: factChecksResult.length, consoleErrors: 0,
      edgeProduct: browserVersion.product || null, elapsedSeconds: manifest.capture.elapsedSeconds
    }) + '\n');
  } catch (error) {
    captureError = error;
    // Best-effort diagnostic manifest so partial failures are inspectable.
    try {
      const manifest = {
        schema: 'bustub-ecommerce-motion-capture/1', generatedAt: new Date().toISOString(), failed: true,
        error: error && error.stack ? error.stack : String(error), runDir, framesDir, page: { path: pagePath, url: pageUrl },
        spec: { width: SPEC.width, height: SPEC.height, fps: opts.fps, durationMs: opts.durationMs, totalFrames, capturedFrames: frames.length, startFrame, endFrame, complete },
        consoleErrors, warnings, frames, edgeStderrTail: stderrTail.slice(-4000)
      };
      await fs.writeFile(manifestPath, JSON.stringify(manifest, null, 2) + '\n', 'utf8');
    } catch { /* ignore diagnostic write error */ }
  } finally {
    await cleanup();
  }

  if (captureError) {
    process.stderr.write(`[capture] FAILED: ${captureError.message}\n`);
    if (stderrTail.trim()) process.stderr.write(`[capture] Edge stderr tail:\n${stderrTail.slice(-2000)}\n`);
    process.stderr.write(`[capture] cleanup: ${JSON.stringify(cleanupInfo)}\n`);
    process.exitCode = 1;
    return;
  }
  process.stdout.write(`[capture] cleanup: ${JSON.stringify(cleanupInfo)}\n`);
}

main().catch((error) => {
  process.stderr.write(`[capture] fatal: ${error && error.stack ? error.stack : error}\n`);
  process.exitCode = 1;
});
