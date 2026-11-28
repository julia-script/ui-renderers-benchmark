#!/usr/bin/env node
import fs from "node:fs";
import path from "node:path";
import http from "node:http";
import os from "node:os";
import { spawn, execFileSync } from "node:child_process";

const ROOT = path.resolve(import.meta.dirname, "..");
const DATA_JSON = path.join(ROOT, "data", "chat.json");
const DATA_JS = path.join(ROOT, "data", "chat-data.js");
const WINDOWED = process.argv.includes("--windowed") || process.env.XB_WINDOWED === "1";
// Windowed = the production path: real window, GPU raster + compositing, native scale, vsync.
const USE_GPU = WINDOWED || process.argv.includes("--gpu") || process.env.XB_GPU === "1";
// Memory run (windowed only): no timing trace; the page stops at each stage (?mem=1) while this
// takes a Chromium memory-infra dump (deterministic: after a GC) and every Chrome process'
// phys_footprint (memprobe/build/pidmem), then lets it go on. Prints the memory JSON.
const MEMORY = WINDOWED && (process.argv.includes("--memory") || process.env.XB_MEM === "1");

function findChrome() {
  if (process.env.CHROME_BIN) return process.env.CHROME_BIN;
  const candidates = process.platform === "darwin"
    ? [
        "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
        "/Applications/Chromium.app/Contents/MacOS/Chromium",
        "/Applications/Google Chrome Canary.app/Contents/MacOS/Google Chrome Canary",
      ]
    : ["google-chrome", "google-chrome-stable", "chromium", "chromium-browser"];
  for (const c of candidates) {
    if (c.startsWith("/")) {
      if (fs.existsSync(c)) return c;
    } else {
      return c;
    }
  }
  return "google-chrome";
}

fs.writeFileSync(DATA_JS, "window.CHAT_DATA = " + fs.readFileSync(DATA_JSON, "utf8") + ";\n");

const MIME = {
  ".html": "text/html; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".js": "application/javascript; charset=utf-8",
  ".json": "application/json; charset=utf-8",
  ".png": "image/png",
  ".ttf": "font/ttf",
};

const server = http.createServer((req, res) => {
  const urlPath = (req.url || "/").split("?")[0];
  const filePath = path.join(ROOT, urlPath.replace(/^\/+/, ""));
  if (!filePath.startsWith(ROOT) || !fs.existsSync(filePath) || fs.statSync(filePath).isDirectory()) {
    res.writeHead(404);
    res.end("not found");
    return;
  }
  const ext = path.extname(filePath);
  res.writeHead(200, { "Content-Type": MIME[ext] || "application/octet-stream", "Cache-Control": "no-store" });
  fs.createReadStream(filePath).pipe(res);
});

await new Promise((r) => server.listen(0, "127.0.0.1", r));
const port = server.address().port;
const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "xb-chrome-"));
const traceFile = path.join(tmpDir, "trace.json");
const debugPort = 9222 + Math.floor(Math.random() * 500);

const TRACE_CATS = [
  "blink",
  "blink.user_timing",
  "fonts",
  "disabled-by-default-blink.debug.layout",
  "cc",
  "skia",
  "v8",
  "toplevel",
  "devtools.timeline",
  "loading",
  "navigation",
  "browser",
  "startup",
  "gpu",
].join(",");

const pageUrl = `http://127.0.0.1:${port}/chromium/index.html${MEMORY ? "?mem=1" : ""}`;
const args = WINDOWED
  ? [
      // Chromeless app window; +32 px for the macOS title bar so the viewport is 1040 x 720.
      "--window-size=1040,752",
      "--window-position=80,80",
      "--no-first-run",
      "--no-default-browser-check",
      "--disable-extensions",
      "--disable-background-networking",
      "--disable-sync",
      "--metrics-recording-only",
      `--remote-debugging-port=${debugPort}`,
      `--user-data-dir=${path.join(tmpDir, "profile")}`,
      ...(MEMORY ? [] : [
        `--trace-startup=${TRACE_CATS}`,
        "--trace-startup-format=json",
        `--trace-startup-file=${traceFile}`,
        "--trace-startup-duration=10",
      ]),
      `--app=${pageUrl}`,
    ]
  : [
      "--headless=new",
      "--no-sandbox",
      ...(USE_GPU ? [] : ["--disable-gpu", "--disable-gpu-compositing"]),
      "--disable-frame-rate-limit",
      "--disable-gpu-vsync",
      "--disable-extensions",
      "--disable-background-networking",
      "--disable-sync",
      "--metrics-recording-only",
      "--no-first-run",
      "--window-size=1040,720",
      "--force-device-scale-factor=1",
      `--remote-debugging-port=${debugPort}`,
      `--user-data-dir=${path.join(tmpDir, "profile")}`,
      `--trace-startup=${TRACE_CATS}`,
      "--trace-startup-format=json",
      `--trace-startup-file=${traceFile}`,
      "--trace-startup-duration=6",
      pageUrl,
    ];

const chromeBin = findChrome();
const t0 = performance.now();
const child = spawn(chromeBin, args, { stdio: ["ignore", "pipe", "pipe"] });
let stderr = "";
child.stderr.on("data", (d) => { stderr += d.toString(); });

if (MEMORY) {
  const out = await memoryRun();
  try { child.kill("SIGTERM"); } catch {}
  await new Promise((r) => child.on("close", r));
  server.close();
  fs.rmSync(tmpDir, { recursive: true, force: true });
  // process.exit() right after a large write to a pipe truncates it: exit once it is flushed.
  process.stdout.write(JSON.stringify(out) + "\n", () => process.exit(0));
  await new Promise(() => {});
}

let doneAt = null;
const deadline = Date.now() + 25000;
while (Date.now() < deadline) {
  await new Promise((r) => setTimeout(r, 100));
  try {
    const resp = await fetch(`http://127.0.0.1:${debugPort}/json`);
    const pages = await resp.json();
    const page = pages.find((p) => p.type === "page" && p.url.includes("index.html"));
    if (page && page.title === "XB_DONE") {
      doneAt = performance.now() - t0;
      break;
    }
  } catch {}
}

if (!doneAt) {
  console.error("Timed out waiting for XB_DONE. stderr:", stderr.slice(-1000));
  child.kill("SIGKILL");
  server.close();
  process.exit(1);
}

const waitTraceUntil = Date.now() + 12000;
let lastSize = -1;
while (Date.now() < waitTraceUntil) {
  await new Promise((r) => setTimeout(r, 250));
  if (fs.existsSync(traceFile)) {
    const sz = fs.statSync(traceFile).size;
    if (sz > 1000 && sz === lastSize) break;
    lastSize = sz;
  }
}

try {
  const v = await (await fetch(`http://127.0.0.1:${debugPort}/json/version`)).json();
  const ws = new WebSocket(v.webSocketDebuggerUrl);
  await new Promise((res, rej) => {
    ws.onopen = () => { ws.send(JSON.stringify({ id: 1, method: "Browser.close" })); setTimeout(res, 300); };
    ws.onerror = rej;
  });
  ws.close();
} catch {
  child.kill("SIGTERM");
}

const code = await new Promise((r) => child.on("close", r));
const wallMs = performance.now() - t0;
server.close();

if (!fs.existsSync(traceFile)) {
  console.error("No trace file written! code:", code, "stderr:", stderr.slice(-1000));
  process.exit(1);
}

const outTrace = path.join(ROOT, "results", "chromium-trace.json");
fs.mkdirSync(path.dirname(outTrace), { recursive: true });
fs.copyFileSync(traceFile, outTrace);
fs.rmSync(tmpDir, { recursive: true, force: true });

console.log(JSON.stringify({ ok: true, gpu: USE_GPU, windowed: WINDOWED, code, doneAtMs: +doneAt.toFixed(1), wallMs: +wallMs.toFixed(1), traceBytes: fs.statSync(outTrace).size }));

// ---- memory runs ----------------------------------------------------------------------------

function cdp(url) {
  const ws = new WebSocket(url);
  let id = 0;
  const pending = new Map();
  const listeners = [];
  ws.onmessage = (m) => {
    const msg = JSON.parse(typeof m.data === "string" ? m.data : m.data.toString());
    if (msg.id && pending.has(msg.id)) {
      const { res, rej } = pending.get(msg.id);
      pending.delete(msg.id);
      msg.error ? rej(new Error(JSON.stringify(msg.error))) : res(msg.result);
    } else if (msg.method) {
      for (const l of listeners) l(msg);
    }
  };
  const open = new Promise((res, rej) => { ws.onopen = res; ws.onerror = rej; });
  return {
    open,
    send: (method, params = {}) => new Promise((res, rej) => {
      const i = ++id;
      pending.set(i, { res, rej });
      ws.send(JSON.stringify({ id: i, method, params }));
    }),
    on: (f) => listeners.push(f),
    close: () => ws.close(),
  };
}

function processTree(rootPid) {
  const ps = execFileSync("ps", ["-axo", "pid=,ppid=,command="], { encoding: "utf8" });
  const rows = ps.split("\n").filter(Boolean).map((l) => {
    const m = l.trim().match(/^(\d+)\s+(\d+)\s+(.*)$/);
    return m && { pid: +m[1], ppid: +m[2], cmd: m[3] };
  }).filter(Boolean);
  const keep = new Map([[rootPid, "browser"]]);
  let grew = true;
  while (grew) {
    grew = false;
    for (const r of rows) {
      if (!keep.has(r.pid) && keep.has(r.ppid)) {
        const t = (r.cmd.match(/--type=([a-z-]+)/) || [])[1] || "other";
        const u = (r.cmd.match(/--utility-sub-type=([\w.]+)/) || [])[1];
        const extra = t === "renderer" ? (r.cmd.match(/--(extension-process|top-chrome-webui|pdf-renderer|instant-process)/) || [])[1] : null;
        keep.set(r.pid, t === "utility" && u ? `utility:${u.split(".").pop()}` : extra ? `${t}:${extra}` : t);
        grew = true;
      }
    }
  }
  return keep;
}

function footprints(rootPid) {
  const tree = processTree(rootPid);
  const raw = JSON.parse(execFileSync(path.join(ROOT, "memprobe", "build", "pidmem"), [...tree.keys()].map(String), { encoding: "utf8" }));
  const out = {};
  for (const [pid, [fp, peak]] of Object.entries(raw)) out[pid] = { type: tree.get(+pid), footprint: fp, peak };
  return out;
}

async function memoryRun() {
  const deadline = Date.now() + 300000;
  let version;
  while (!version && Date.now() < deadline) {
    await new Promise((r) => setTimeout(r, 100));
    try { version = await (await fetch(`http://127.0.0.1:${debugPort}/json/version`)).json(); } catch {}
  }
  if (!version) throw new Error("no DevTools endpoint");
  const browser = cdp(version.webSocketDebuggerUrl);
  await browser.open;
  let complete;
  const completed = new Promise((r) => (complete = r));
  browser.on((m) => { if (m.method === "Tracing.tracingComplete") complete(m.params); });
  await browser.send("Tracing.start", {
    traceConfig: {
      includedCategories: ["disabled-by-default-memory-infra"],
      excludedCategories: ["*"],
      memoryDumpConfig: { triggers: [] },
      traceBufferSizeInKb: 512 * 1024,
    },
    transferMode: "ReturnAsStream",
  });

  const stages = [];
  let page = null;
  let seen = null;
  while (Date.now() < deadline) {
    await new Promise((r) => setTimeout(r, 50));
    let target;
    try {
      const pages = await (await fetch(`http://127.0.0.1:${debugPort}/json`)).json();
      target = pages.find((p) => p.type === "page" && p.url.includes("index.html"));
    } catch { continue; }
    if (!target) continue;
    if (target.title === "XB_DONE") break;
    const m = target.title.match(/^XB_MEM:(\w+)$/);
    if (!m || m[1] === seen) continue;
    seen = m[1];
    const tDump = performance.now();
    const dump = await browser.send("Tracing.requestMemoryDump", { deterministic: process.env.XB_MEM_GC === "1", levelOfDetail: process.env.XB_MEM_DETAIL || "detailed" });
    stages.push({ stage: seen, guid: dump.dumpGuid, ok: dump.success, processes: footprints(child.pid) });
    if (!page) { page = cdp(target.webSocketDebuggerUrl); await page.open; }
    const r = await page.send("Runtime.evaluate", { expression: "window.__xbGo(); document.title" });
    console.error(`[mem] ${seen}: dump ${dump.success ? "ok" : "FAILED"} in ${(performance.now() - tDump).toFixed(0)} ms; page ${r.result?.value}`);
  }
  await browser.send("Tracing.end");
  const { stream } = await completed;
  let text = "";
  for (;;) {
    const r = await browser.send("IO.read", { handle: stream, size: 1 << 20 });
    text += r.base64Encoded ? Buffer.from(r.data, "base64").toString("utf8") : r.data;
    if (r.eof) break;
  }
  await browser.send("IO.close", { handle: stream });
  if (process.env.XB_MEM_RAW) fs.writeFileSync(process.env.XB_MEM_RAW, text);
  const trace = JSON.parse(text);
  const events = Array.isArray(trace) ? trace : trace.traceEvents;
  const hex = (v) => (typeof v === "string" ? parseInt(v, 16) : +v || 0);
  // The dump ids in the trace do not follow the guids requestMemoryDump returns (Chrome numbers
  // them per process); with no periodic dumps (triggers: []) the dumps in the trace are ours, in
  // order, so match them by order and only fall back to the guid when the counts differ.
  const ids = [...new Set(events.filter((e) => e.ph === "v" && e.args?.dumps).map((e) => e.id))]
    .sort((a, b) => parseInt(a, 16) - parseInt(b, 16));
  const byOrder = ids.length === stages.length;
  stages.forEach((st, i) => (st.trace_id = byOrder ? ids[i] : st.guid));
  for (const st of stages) {
    st.dumps = {};
    for (const e of events) {
      if (e.ph !== "v" || e.id !== st.trace_id || !e.args?.dumps) continue;
      const allocators = {};
      for (const [name, a] of Object.entries(e.args.dumps.allocators || {})) {
        if (name.split("/").length > 3) continue;
        const size = a.attrs?.size ? hex(a.attrs.size.value) : 0;
        const eff = a.attrs?.effective_size ? hex(a.attrs.effective_size.value) : size;
        if (size || eff) allocators[name] = { size, effective: eff };
      }
      const totals = {};
      for (const [k, v] of Object.entries(e.args.dumps.process_totals || {})) totals[k] = hex(v);
      st.dumps[e.pid] = { totals, allocators };
    }
  }
  browser.close();
  page?.close();
  return { framework: "Chromium", windowed: true, memory: true, stages };
}
