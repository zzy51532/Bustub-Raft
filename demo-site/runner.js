/* demo-site/runner.js — local demo launcher for the seven showcase suites.
 * Static viewing works without a server (baseline results only).
 * Clicking "运行" calls the local server in serve.py, which whitelists and runs
 * scripts/demo/showcase_*.sh; no arbitrary commands are accepted.
 */
(() => {
  "use strict";

  const SUITES = [
    {
      id: "system",
      name: "静态 SQL 基线",
      tag: "真实进程 · 5 幕",
      meta: "84 断言",
      desc: "3 节点启动、SQL 写入、kill follower / leader 与重启追平、快照 + file:// 归档 + PITR、FENCE 负例。",
      script: "showcase_system.sh",
      cmd: "bash scripts/demo/showcase_system.sh --ci --out /var/tmp/demo_system",
    },
    {
      id: "sql",
      name: "SQL / Raft 专项",
      tag: "真实进程 · 3 幕",
      meta: "27 断言",
      desc: "BEGIN/COMMIT/ABORT、read-your-writes、follower read、apply_lag 与 kill leader 后重启追平。",
      script: "sql_raft_checks.sh",
      cmd: "bash scripts/demo/sql_raft_checks.sh --ci --out /var/tmp/demo_sql",
    },
    {
      id: "membership",
      name: "动态成员 SQL 演示",
      tag: "真实进程 · 6 幕",
      meta: "141 断言",
      desc: "空盘 learner join + 快照追平 → promote 3→5 → 故障切换与 remove 5→3 → replace leader → retired 隔离。",
      script: "showcase_membership.sh",
      cmd: "bash scripts/demo/showcase_membership.sh --ci --out /var/tmp/demo_membership",
    },
    {
      id: "btree",
      name: "B+ 树并发专项",
      tag: "进程内测试 + 基准",
      meta: "40 断言 · 12 个用例",
      desc: "逐层加锁 gtest（并发模型 / 结构冲突 / 迭代器）与 global vs crabbing 写重基准对比（100k keys、8 线程）。",
      script: "showcase_btree.sh",
      cmd: "bash scripts/demo/showcase_btree.sh --ci --out /var/tmp/demo_btree",
    },
    {
      id: "crash",
      name: "崩溃矩阵专项",
      tag: "自动测试 · POSIX",
      meta: "44 断言 · 28 个崩溃点",
      desc: "crash_points_test 全量 28 个既有崩溃点 + 登记表自检/负向用例、crash_matrix_smoke_test 与 WAL 崩溃矩阵。",
      script: "showcase_crash.sh",
      cmd: "bash scripts/demo/showcase_crash.sh --ci --out /var/tmp/demo_crash",
    },
    {
      id: "chaos",
      name: "网络混沌专项",
      tag: "真实进程 + 代理",
      meta: "32 断言 · 3 场景",
      desc: "非 root 用户态代理：healthy → kill-leader → partition-follower（seed 1，100 ops/场景，读取 lincheck 判定）。",
      script: "showcase_chaos.sh",
      cmd: "bash scripts/demo/showcase_chaos.sh --ci --out /var/tmp/demo_chaos",
    },
    {
      id: "membership_boundaries",
      name: "动态成员边界",
      tag: "3 gtest + 1 进程负例",
      meta: "49 断言 · 4 个边界",
      desc: "能力门禁、缺 CONFIG 快照 FENCE/bootstrap 冲突、pending 串行，以及同 ID 改 endpoint 拒绝/幂等的真实进程负例。",
      script: "showcase_membership_boundaries.sh",
      cmd: "bash scripts/demo/showcase_membership_boundaries.sh --ci --out /var/tmp/demo_boundaries",
    },
  ];
  const BY_ID = Object.fromEntries(SUITES.map((s) => [s.id, s]));
  const FULL_SUITES = SUITES.map((s) => s.id);

  // Shown when the page is opened without the local server (file:// or plain
  // `python3 -m http.server`).  The same values live in data/latest-results.json.
  const FALLBACK_BASELINE = {
    source: "2026-12-19 WSL: showcase_full.sh --extended --ci --out /var/tmp/demo_full_extended_check",
    schema: "bustub-demo/full/3",
    result: "PASS",
    duration_ms: 85701,
    totals: { suites: 7, suites_skipped: 0, suites_passed: 7, assertions: "417/417", assertions_passed: 417, assertions_total: 417 },
    suites: {
      system: { result: "PASS", assertions_passed: 84, assertions_total: 84, duration_ms: 16225, ok: true },
      sql: { result: "PASS", assertions_passed: 27, assertions_total: 27, duration_ms: 6825, ok: true },
      membership: { result: "PASS", assertions_passed: 141, assertions_total: 141, duration_ms: 21250, ok: true },
      btree: { result: "PASS", assertions_passed: 40, assertions_total: 40, duration_ms: 20686, ok: true },
      crash: { result: "PASS", assertions_passed: 44, assertions_total: 44, duration_ms: 2832, ok: true },
      chaos: { result: "PASS", assertions_passed: 32, assertions_total: 32, duration_ms: 14642, ok: true },
      membership_boundaries: { result: "PASS", assertions_passed: 49, assertions_total: 49, duration_ms: 546, ok: true },
    },
  };

  const state = {
    server: false,
    runnerAvailable: false,
    baseline: null,
    results: {},
    running: null,
    last: null,
    message: "",
  };
  let pollTimer = null;

  function $(id) { return document.getElementById(id); }
  function esc(s) {
    return String(s).replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
  }
  function fmtMs(ms) {
    if (typeof ms !== "number" || !isFinite(ms)) return "—";
    return ms < 1000 ? `${Math.round(ms)} ms` : `${(ms / 1000).toFixed(2)} s`;
  }
  function suiteName(id) { return (BY_ID[id] || {}).name || id; }
  function resultOf(id) {
    if (state.results[id]) return state.results[id];
    return (state.baseline && state.baseline.suites && state.baseline.suites[id]) || null;
  }
  function summaryText(r) {
    if (!r) return "待运行";
    if (r.kind === "full" || r.totals) {
      return `${r.result || "?"} ${r.totals ? r.totals.assertions : `${r.assertions_passed}/${r.assertions_total}`}`;
    }
    return `${r.result || "?"} ${r.assertions_passed ?? "?"}/${r.assertions_total ?? "?"}`;
  }

  function renderCards() {
    const grid = $("demo-grid");
    if (!grid) return;
    const disabled = !state.server || !state.runnerAvailable || !!state.running;
    const runningId = state.running ? state.running.suite : null;
    grid.innerHTML = SUITES.map((def) => {
      const r = resultOf(def.id);
      const cls = r ? (r.result === "PASS" ? "pass" : "fail") : "idle";
      const running = runningId === def.id;
      const btnText = running ? "运行中…" : "单独运行";
      return `
        <article class="demo-card ${running ? "running" : ""}">
          <div class="demo-card-top">
            <span class="demo-tag">${esc(def.tag)}</span>
            <span class="demo-result ${cls}">${esc(summaryText(r))}</span>
          </div>
          <h3>${esc(def.name)}</h3>
          <p>${esc(def.desc)}</p>
          <div class="demo-meta">${esc(def.meta)}${r && r.duration_ms ? ` · ${fmtMs(r.duration_ms)}` : ""}</div>
          <code class="demo-cmd">${esc(def.cmd)}</code>
          <div class="demo-actions">
            <button class="btn small" data-suite="${def.id}" ${disabled && !running ? "disabled" : ""}>${btnText}</button>
          </div>
        </article>`;
    }).join("");
  }

  function renderState() {
    const stateEl = $("demo-server-state");
    const runAll = $("run-all");
    if (stateEl) {
      let text;
      let cls = "";
      if (!state.server) {
        text = "静态模式：只展示最近一次实测数据；运行按钮需要 `bash demo-site/serve.sh` 启动本地演示服务器。";
      } else if (!state.runnerAvailable) {
        text = "已连接静态服务，但演示运行 API 需要 WSL2/Linux（当前 Python 不在 Linux/WSL 中）。";
      } else if (state.running) {
        text = `运行中：${suiteName(state.running.suite)} …（可离开页面，服务端仍会完成并保存结果）`;
        cls = "warn";
      } else {
        text = "本地演示服务已连接：点击任意套件，或运行全部 7 套（约 86 秒）。";
        cls = "ok";
      }
      stateEl.textContent = text;
      stateEl.className = "demo-server-state " + cls;
    }
    if (runAll) runAll.disabled = !state.server || !state.runnerAvailable || !!state.running;
    const summaryEl = $("demo-summary");
    if (summaryEl) {
      let text = "";
      let cls = "";
      if (state.last) {
        const j = state.last;
        if (j.result && j.result.totals) {
          text = `最近一次全量：${j.result.result} ${j.result.totals.assertions} · ${fmtMs(j.result.duration_ms)}`;
          cls = j.status === "done" ? "ok" : "fail";
        } else if (j.result) {
          text = `最近一次单套：${suiteName(j.suite)} · ${j.result.result} ${j.result.assertions_passed}/${j.result.assertions_total} · ${fmtMs(j.result.duration_ms)}`;
          cls = j.status === "done" ? "ok" : "fail";
        } else {
          text = `最近一次 ${suiteName(j.suite)} 未成功：${j.error || "未知错误"}`;
          cls = "fail";
        }
      } else if (state.baseline) {
        const b = state.baseline;
        text = `最近一次全量（2026-12-19）：${b.result} ${b.totals ? b.totals.assertions : "—"} · ${fmtMs(b.duration_ms)} · ${b.totals ? b.totals.suites : 7} 套`;
        cls = b.result === "PASS" ? "ok" : "fail";
      }
      summaryEl.textContent = text;
      summaryEl.className = "demo-summary " + cls;
    }
  }

  function renderLog(job) {
    const log = $("demo-log");
    if (!log) return;
    if (!state.server) {
      log.textContent = "$ 静态模式：运行按钮需要本地演示服务：bash demo-site/serve.sh 8080\n$ 当前仅展示最近一次实测摘要与各套件结果。";
      return;
    }
    if (!job) {
      log.textContent = "$ 本地演示服务已连接。点击「单独运行」或「运行全部 7 套」开始。\n$ API：GET /api/state · POST /api/run · GET /api/job/<id>";
      return;
    }
    const lines = job.log_tail && job.log_tail.length ? job.log_tail : ["（等待脚本输出…）"];
    log.textContent = `$ ${job.command || job.suite}\n` + lines.join("\n");
    log.scrollTop = log.scrollHeight;
  }

  function applyJob(job) {
    if (job.result) {
      if (job.result.kind === "full" && job.result.suites) {
        for (const [id, res] of Object.entries(job.result.suites)) {
          state.results[id] = res;
        }
      } else if (job.suite) {
        state.results[job.suite] = job.result;
      }
    }
    state.last = job;
    state.running = null;
    renderState();
    renderCards();
    renderLog(job);
  }

  function setMessage(text) {
    state.message = text;
    const el = $("demo-summary");
    if (el && text) {
      el.textContent = text;
      el.className = "demo-summary fail";
    }
    const log = $("demo-log");
    if (log && text) log.textContent = `$ ${text}`;
  }

  async function pollJob(id) {
    try {
      const res = await fetch(`/api/job/${encodeURIComponent(id)}`, { cache: "no-store" });
      if (!res.ok) {
        state.running = null;
        renderState(); renderCards();
        setMessage("任务查询失败（服务端可能已重启）");
        return;
      }
      const job = await res.json();
      if (job.status === "running") {
        state.running = job;
        state.last = job;
        renderState(); renderCards(); renderLog(job);
        pollTimer = setTimeout(() => pollJob(id), 1000);
      } else {
        state.running = null;
        applyJob(job);
      }
    } catch (err) {
      state.running = null;
      renderState(); renderCards();
      setMessage(`与本地演示服务通信失败：${err}`);
    }
  }

  async function runSuite(suite) {
    if (state.running) return;
    if (!state.server) { setMessage("请先运行 bash demo-site/serve.sh 启动本地演示服务器"); return; }
    if (!state.runnerAvailable) { setMessage("演示运行需要 WSL2/Linux"); return; }
    state.running = { suite, status: "running" };
    state.message = "";
    renderState(); renderCards();
    const log = $("demo-log");
    if (log) log.textContent = `$ 正在启动 ${suiteName(suite)} …`;
    try {
      const res = await fetch("/api/run", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ suite }),
      });
      const data = await res.json().catch(() => ({}));
      if (!res.ok) {
        state.running = null;
        state.results = { ...state.results };
        renderState(); renderCards();
        setMessage(data.error || `启动失败（HTTP ${res.status}）`);
        return;
      }
      await pollJob(data.job_id);
    } catch (err) {
      state.running = null;
      renderState(); renderCards();
      setMessage(`启动请求失败：${err}`);
    }
  }

  async function loadBaselineFallback() {
    try {
      const r = await fetch("data/latest-results.json", { cache: "no-store" });
      if (r.ok) return await r.json();
    } catch (_) { /* file:// */ }
    return FALLBACK_BASELINE;
  }

  async function boot() {
    const grid = $("demo-grid");
    if (!grid) return;
    try {
      const res = await fetch("/api/state", { cache: "no-store" });
      if (res.ok) {
        const data = await res.json();
        state.server = !!data.server;
        state.runnerAvailable = !!data.runner_available;
        state.baseline = data.baseline || (await loadBaselineFallback());
        state.last = data.last || null;
        state.running = data.running || null;
      } else {
        state.baseline = await loadBaselineFallback();
      }
    } catch (_) {
      state.baseline = await loadBaselineFallback();
    }
    if (!state.baseline) state.baseline = FALLBACK_BASELINE;
    renderState();
    renderCards();
    renderLog(state.running || state.last);

    const runAll = $("run-all");
    if (runAll) runAll.addEventListener("click", () => runSuite("full"));
    grid.addEventListener("click", (ev) => {
      const btn = ev.target.closest("button[data-suite]");
      if (btn && !btn.disabled) runSuite(btn.dataset.suite);
    });
    if (state.running) pollJob(state.running.id);
  }

  document.addEventListener("DOMContentLoaded", boot);
})();
