/* BusTub · 电商并发演示页脚本
 * 数据唯一来源：window.ECOMMERCE_SHOWCASE_DATA（由 build_ecommerce_site_data.py 生成）。
 * 无框架、无网络请求；终端帧只通过 textContent 写入。
 */
(function () {
  'use strict';

  const DATA = window.ECOMMERCE_SHOWCASE_DATA;

  // ── Small helpers ───────────────────────────────────────────────────────
  const nf0 = new Intl.NumberFormat('en-US', { maximumFractionDigits: 0 });
  const int = (n) => nf0.format(Number(n));
  const dec = (n, digits = 2) => Number(n).toLocaleString('en-US', {
    minimumFractionDigits: digits,
    maximumFractionDigits: digits
  });
  const signed = (n) => {
    const v = Number(n);
    return (v > 0 ? '+' : v < 0 ? '−' : '') + int(Math.abs(v));
  };
  const signedDec = (n, digits = 2) => {
    const v = Number(n);
    return (v > 0 ? '+' : v < 0 ? '−' : '') + dec(Math.abs(v), digits);
  };
  const secs = (ms) => `${dec(Number(ms) / 1000, 2)} s`;
  const esc = (value) => String(value === null || value === undefined ? '' : value).replace(/[&<>"']/g, (ch) => ({
    '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'
  }[ch]));
  const qs = (selector, root) => (root || document).querySelector(selector);
  const qsa = (selector, root) => Array.from((root || document).querySelectorAll(selector));

  function dt(iso, withMs) {
    if (!iso) return '—';
    const m = /^(\d{4}-\d{2}-\d{2})T(\d{2}:\d{2}:\d{2})(?:\.(\d+))?/.exec(String(iso));
    if (!m) return String(iso);
    const frac = withMs && m[3] ? `.${m[3].padEnd(3, '0').slice(0, 3)}` : '';
    return `${m[1]} ${m[2]}${frac}`;
  }
  function clockOf(iso) {
    const m = /T(\d{2}:\d{2}:\d{2}(?:\.\d+)?)/.exec(String(iso || ''));
    return m ? m[1] : '—';
  }
  function fileUrl(relPath) {
    if (!relPath) return '#';
    const p = String(relPath);
    if (/^[a-z][a-z0-9+.-]*:/i.test(p) || p.startsWith('/') || p.startsWith('#')) return p;
    return '../' + p.split('/').map(encodeURIComponent).join('/');
  }
  function srcLinks(items) {
    return items
      .filter((item) => item && item[1])
      .map((item) => `<a class="src-link" href="${esc(fileUrl(item[1]))}" target="_blank" rel="noopener">${esc(item[0])}</a>`)
      .join('');
  }
  function showDataError(message) {
    const box = qs('#data-error');
    const text = qs('#data-error-text');
    if (text) text.textContent = message;
    if (box) box.hidden = false;
  }

  // ── Scroll reveal for bar widths (respects prefers-reduced-motion) ──────
  let revealObserver = null;
  function setupRevealAnimation() {
    const reduce = window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches;
    if (reduce || !('IntersectionObserver' in window)) return;
    document.body.classList.add('js-bars');
    revealObserver = new IntersectionObserver((entries, observer) => {
      entries.forEach((entry) => {
        if (entry.isIntersecting) {
          entry.target.classList.add('is-in');
          observer.unobserve(entry.target);
        }
      });
    }, { rootMargin: '0px 0px -5% 0px', threshold: 0.08 });
  }
  function observeRevealBars() {
    if (!revealObserver) return;
    qsa('.reveal-bar:not(.is-in)').forEach((bar) => revealObserver.observe(bar));
  }

  // ── 00 · Hero ───────────────────────────────────────────────────────────
  function renderHero() {
    const m = DATA.master;
    qs('#hero-run-id').textContent = m.runId;
    qs('#hero-badges').innerHTML = [
      `<span class="badge ok">${m.passed}/${m.requested} 幕 PASS</span>`,
      `<span class="badge ok">${m.checksPassed}/${m.checksTotal} 检查</span>`,
      `<span class="badge">${int(DATA.model.totals.count)} 订单事件</span>`,
      `<span class="badge mono">${esc(m.runId)}</span>`
    ].join('');

    const tiles = [
      { value: int(DATA.model.totals.count), unit: '条', label: '订单事件 · smoke 档', tone: '' },
      { value: `${m.passed}/${m.requested}`, unit: '幕', label: '全量 --ci PASS', tone: 'green' },
      { value: `${int(m.checksPassed)}/${int(m.checksTotal)}`, unit: '', label: '规范化检查全过', tone: '' },
      { value: dec(m.durationMs / 1000, 2), unit: 's', label: '全量总耗时', tone: 'cyan' }
    ];
    qs('#hero-stat-grid').innerHTML = tiles.map((tile) => (
      `<div class="stat-tile"><span class="stat-value ${tile.tone}">${esc(tile.value)}${tile.unit ? `<em>${esc(tile.unit)}</em>` : ''}</span><span class="stat-label">${esc(tile.label)}</span></div>`
    )).join('');

    const rows = [
      ['运行窗口', `${dt(m.startedAt)} → ${clockOf(m.finishedAt)}`],
      ['模型与种子', `seed ${m.seed} · ${DATA.model.profile} 档 · 金额为整数分`]
    ];
    if (m.gitHeadShort) rows.push(['代码版本', `${m.gitHeadShort} · ${m.gitBranch || '—'}`]);
    if (m.repeat) {
      rows.push(['独立重复', `${m.repeat.runId} · ${m.repeat.checksPassed}/${m.repeat.checksTotal} PASS · ${secs(m.repeat.durationMs)}`]);
    }
    qs('#hero-detail').innerHTML = rows.map((row, index) => (
      `<div class="detail-row ${index === rows.length - 1 && m.repeat ? 'repeat' : ''}"><span>${esc(row[0])}</span><b>${esc(row[1])}</b></div>`
    )).join('');

    const sectionByAct = { live: 'replay', scale: 'scale', fault: 'fault', pitr: 'pitr', ingress: 'ingress', http: 'http' };
    qs('#act-rail').innerHTML = DATA.acts.map((act) => {
      const href = `#${sectionByAct[act.id] || 'evidence'}`;
      return `<a class="act-chip" href="${href}" title="${esc(act.title)}" aria-label="第 ${act.order} 幕 ${esc(act.title)}：${esc(act.status)}，${act.checksPassed}/${act.checksTotal} 项检查，跳到对应章节">`
        + `<span class="act-chip-top"><span class="act-order">0${act.order} / ${esc(act.id)}</span><span class="status-pill pass">${esc(act.status)}</span></span>`
        + `<span class="act-title">${esc(act.title)}</span>`
        + `<span class="act-meta"><span>${act.checksPassed}/${act.checksTotal} 检查</span><span>·</span><span>${dec(act.durationMs / 1000, 2)} s</span></span>`
        + '</a>';
    }).join('');
  }

  // ── 01 · Flow & ledger ──────────────────────────────────────────────────
  function renderFlow() {
    const model = DATA.model;
    const totals = model.totals;
    const kindColors = { 1: '#45d6ff', 2: '#9b8cff', 3: '#5fb7ff', 4: '#ffc857', 5: '#ff6b7a' };
    const channelColors = ['#45d6ff', '#9b8cff', '#5fb7ff', '#ffc857', '#41e38a'];

    qs('#ledger-totals-line').textContent = `${model.profile} · seed ${model.seed} · 净额 +${int(totals.netAmount)}`;
    qs('#gross-inline').textContent = signed(totals.grossAmount);
    qs('#refund-inline').textContent = signed(totals.refundAmount);
    qs('#net-inline').textContent = signed(totals.netAmount);
    qs('#gross-amount').textContent = signed(totals.grossAmount);
    qs('#refund-amount').textContent = signed(totals.refundAmount);
    qs('#net-amount').textContent = signed(totals.netAmount);
    qs('#sum-amount').textContent = int(totals.netAmount);
    qs('#sum-event-id').textContent = int(totals.eventIdSum);
    qs('#sum-order-id').textContent = int(totals.orderIdSum);

    qs('#kind-bars').innerHTML = model.byKind.map((kind) => {
      const share = kind.count / totals.count * 100;
      const color = kindColors[kind.id] || '#45d6ff';
      return `<div class="kind-row">`
        + `<div class="kind-meta"><span class="kind-name">${esc(kind.label)}<code>${esc(kind.code)}</code></span>`
        + `<span class="kind-count">${kind.count} 行 · ${dec(share, 1)}%</span>`
        + `<span class="kind-amount ${kind.amount < 0 ? 'neg' : 'pos'}">${signed(kind.amount)}</span></div>`
        + `<div class="bar-track" role="img" aria-label="${esc(kind.label)} ${kind.count} 行，占 ${dec(share, 1)}%，金额 ${signed(kind.amount)} 分"><span class="bar-fill reveal-bar" style="--w:${share.toFixed(2)}%;--bar-color:${color}"></span></div>`
        + '</div>';
    }).join('');

    const channelText = model.byChannel.map((c) => `${c.name} ${c.count} 行`).join('、');
    const stack = qs('#channel-stack');
    stack.setAttribute('aria-label', `渠道构成按行数：${channelText}`);
    stack.innerHTML = model.byChannel.map((channel, index) => {
      const share = channel.count / totals.count * 100;
      return `<span class="channel-seg" style="width:${share.toFixed(2)}%;background:${channelColors[index % channelColors.length]}"></span>`;
    }).join('');
    qs('#channel-legend').innerHTML = model.byChannel.map((channel, index) => (
      `<div class="channel-legend-item"><span class="legend-dot" style="background:${channelColors[index % channelColors.length]}"></span>`
      + `<span class="legend-name">${esc(channel.name)}</span><span class="legend-count">${channel.count} 行</span><span class="legend-amount">${signed(channel.amount)}</span></div>`
    )).join('');
  }

  // ── 02 · Replay ─────────────────────────────────────────────────────────
  function renderReplay() {
    const live = DATA.live;
    const rec = DATA.recording;
    const screen = qs('#terminal-screen');
    const card = qs('#terminal-card');
    const toggle = qs('#replay-toggle');
    const prev = qs('#replay-prev');
    const next = qs('#replay-next');
    const slider = qs('#replay-slider');
    const speedSel = qs('#replay-speed');
    const speedNote = qs('#replay-speed-note');

    qs('#replay-live-run-id').textContent = live.runId;
    qs('#replay-live-status').textContent = `PASS ${live.checksPassed}/${live.checksTotal}`;
    qs('#replay-source-note').textContent = `主运行 ${live.runId}：负载墙钟 ${int(live.workloadWallMs)} ms；DB 探针 ${live.probe.ok}/${live.probe.attempts} 成功（仅展示，不参与判定）；最终 leader node ${live.final.leaderNode}，三节点 commit=applied=${live.final.commit}、lag=${live.final.lag}。`;

    const stats = [
      { value: `${live.writes.ok}/${live.writes.total}`, label: '写入确认 ok', note: `failed ${live.writes.failed} · unknown ${live.writes.unknown} · 重试 ${live.writes.retries}`, tone: 'good' },
      { value: `${live.readers.ok}/${live.readers.observations}`, label: '读者观测 ok', note: `live ${live.readers.liveObservations} + final ${live.readers.finalObservations}`, tone: 'blue' },
      { value: `${live.checksPassed}/${live.checksTotal}`, label: '规范化检查 PASS', note: `整幕 ${secs(live.durationMs)}`, tone: 'good' },
      { value: `+${int(live.database.totals.netAmount)}`, label: 'DB SUM(amount)', note: '整数分 · 真实 SQL 对账', tone: 'blue' }
    ];
    qs('#replay-stats').innerHTML = stats.map((stat) => (
      `<div class="mini-stat ${stat.tone}"><b>${esc(stat.value)}</b><span>${esc(stat.label)}</span><small>${esc(stat.note)}</small></div>`
    )).join('');

    const readerExamples = live.readers.perReader.map((r) => `p${r.client}/r${r.reader} final = ${r.finalCount}`).join('，');
    const mismatch = live.readers.perReader.some((r) => r.finalCount !== live.database.totals.count);
    qs('#replay-final-note').innerHTML = `<div class="callout-title">最终真值不是“每进程 final”</div>`
      + `<p>主运行 <code>${esc(live.runId)}</code> 中，${esc(readerExamples)}，而真实数据库 <code>COUNT(*)</code> = <strong>${live.database.totals.count}</strong>。`
      + `${mismatch ? '每进程的 final 只是它自己最后一次读到的快照，不是全局完成信号。' : '本次各读者 final 与数据库一致，但 final 仍只作观测记录。'}`
      + '全局答案以真实 SQL 对账 + 期望账本为准。</p>';
    qs('#replay-sum-note').innerHTML = `<div class="callout-title">SUM(amount) 允许下跌</div>`
      + `<p>退款是交错的负金额 INSERT。主运行观测到的 SUM 范围是 <strong>${int(live.readers.sumMin)} → ${int(live.readers.sumMax)}</strong>；`
      + `<code>sum_monotonic_asserted = ${live.readers.sumMonotonicAsserted}</code>。只断言每位读者 COUNT 非降（观测范围 ${live.readers.countMin}..${live.readers.countMax}），不断言 SUM 单调。</p>`;

    const disableControls = () => {
      [toggle, prev, next, slider, speedSel].forEach((el) => { el.disabled = true; });
      toggle.textContent = '▶ 暂无回放';
    };

    if (!rec || !Array.isArray(rec.frames) || rec.frames.length === 0) {
      screen.textContent = '尚未嵌入真实录制帧。\n\n请在 WSL2 仓库根目录运行：\n\n  python3 scripts/demo/record_ecommerce_demo.py --op-delay-ms 160\n  python3 scripts/demo/build_ecommerce_site_data.py --require-recording\n\n然后刷新本页。';
      card.dataset.phase = 'idle';
      qs('#terminal-recording-id').textContent = '尚无录制';
      qs('#terminal-context').textContent = '真实终端帧回放（尚未录制，非实时）';
      qs('#terminal-phase').textContent = 'NO RECORDING';
      qs('#terminal-frame-status').textContent = '未找到有效录制';
      qs('#terminal-progress-label').textContent = '— / 220';
      qs('#terminal-recorded-at').textContent = '—';
      disableControls();
      const status = qs('#recording-facts-status');
      status.textContent = 'MISSING';
      status.className = 'status-pill amber';
      qs('#recording-facts-title').textContent = '尚无录制';
      qs('#recording-facts').innerHTML = '<div class="fact-row"><dt>录制命令</dt><dd>record_ecommerce_demo.py --op-delay-ms 160</dd></div><div class="fact-row"><dt>再生成</dt><dd>build_ecommerce_site_data.py --require-recording</dd></div>';
      qs('#recording-links').innerHTML = '';
      return;
    }

    const frames = rec.frames;
    qs('#terminal-recording-id').textContent = rec.recordingId;
    qs('#terminal-recorded-at').textContent = dt(rec.recordedAt);
    qs('#terminal-context').textContent = `真实终端帧回放（录制于 ${dt(rec.recordedAt)}，非实时）`;
    screen.style.setProperty('--term-lines', String(Math.max(...frames.map((f) => f.text.split('\n').length))));

    qs('#recording-facts-title').textContent = `PTY 实跑 · ${dec(rec.durationSeconds, 2)} s`;
    qs('#recording-facts-status').textContent = `VALID · ${rec.liveChecksPassed}/${rec.liveChecksTotal}`;
    const facts = [
      ['录制 ID', rec.recordingId],
      ['对应 live 运行', rec.liveRunId],
      ['录制时间', dt(rec.recordedAt)],
      ['终端 / 节奏', `PTY ${rec.terminal.cols}×${rec.terminal.rows} · op-delay ${rec.opDelayMs} ms`],
      ['工作负载墙钟', `${int(rec.liveWorkloadWallMs)} ms · live ${rec.liveChecksPassed}/${rec.liveChecksTotal} PASS`],
      ['真实画面', `去重 ${rec.totalDistinctFrames} 屏 · frames.json ${rec.savedFrameCount} 帧 · 本页嵌入 ${rec.embeddedFrameCount} 帧`],
      ['进度采样', `写入确认 ${rec.progress.first} → ${rec.progress.last} / ${rec.progress.total}`],
      ['终端恢复审计', '进入/退出备用屏幕 · 隐藏/恢复光标 · SGR 复位 · 退出码 0']
    ];
    qs('#recording-facts').innerHTML = facts.map((row) => (
      `<div class="fact-row"><dt>${esc(row[0])}</dt><dd>${esc(row[1])}</dd></div>`
    )).join('');
    qs('#recording-links').innerHTML = srcLinks([
      ['manifest', rec.artifacts.manifestRelPath],
      ['frames.json', rec.artifacts.framesRelPath],
      ['terminal_raw.ansi', rec.artifacts.rawAnsiRelPath],
      ['terminal_text.txt', rec.artifacts.terminalTextRelPath],
      ['live_summary.json', rec.liveSummaryRelPath]
    ]);

    const phaseLabels = {
      running: 'RUNNING · 运行中',
      verifying: 'VERIFYING · 核对收敛',
      pass: 'PASS · 最终对账通过',
      fail: 'FAIL',
      aborted: 'ABORTED',
      unknown: 'UNKNOWN'
    };
    const state = { index: frames.length - 1, playing: false, timer: null, speed: 1 };
    const FRAME_MS_AT_1X = 900;
    slider.max = String(frames.length - 1);
    toggle.disabled = false;
    speedSel.disabled = false;

    function clearTimer() {
      if (state.timer !== null) {
        window.clearTimeout(state.timer);
        state.timer = null;
      }
    }
    function pause() {
      clearTimer();
      state.playing = false;
    }
    function delayMs() {
      return Math.round(FRAME_MS_AT_1X / state.speed);
    }
    function updateSpeedNote() {
      speedNote.textContent = `${state.speed}× ≈ ${dec(FRAME_MS_AT_1X / state.speed / 1000, 2)} s/帧`;
    }
    function renderFrame() {
      const frame = frames[state.index];
      const phase = phaseLabels[frame.phase] || String(frame.phase || 'unknown').toUpperCase();
      screen.textContent = frame.text;
      card.dataset.phase = frame.phase || 'unknown';
      qs('#terminal-phase').textContent = phase;
      const progress = frame.progress;
      const total = progress ? progress.total : 0;
      const ok = progress ? progress.ok : 0;
      const pct = progress ? Math.max(0, Math.min(100, ok / total * 100)) : 0;
      qs('#terminal-progress-fill').style.width = `${pct.toFixed(2)}%`;
      qs('#terminal-progress-label').textContent = progress ? `${ok} / ${total} · ${dec(pct, 1)}%` : '—';
      qs('#terminal-frame-status').textContent = `帧 ${state.index + 1} / ${frames.length} · 真实屏幕快照（非实时）`;
      qs('#terminal-t').textContent = (frame.workloadTSec !== null && frame.workloadTSec !== undefined) ? `看板 t+ ${dec(frame.workloadTSec, 2)} s` : '';
      slider.value = String(state.index);
      slider.setAttribute('aria-valuetext', `第 ${state.index + 1} 帧，共 ${frames.length} 帧，${phase}${progress ? `，写入确认 ${ok}/${total}` : ''}`);
      prev.disabled = state.index <= 0;
      next.disabled = state.index >= frames.length - 1;
      toggle.textContent = state.playing ? '⏸ 暂停回放' : (state.index >= frames.length - 1 ? '▶ 从头回放' : '▶ 继续回放');
      toggle.setAttribute('aria-pressed', state.playing ? 'true' : 'false');
    }
    function schedule() {
      clearTimer();
      if (!state.playing) return;
      state.timer = window.setTimeout(function step() {
        state.timer = null;
        if (!state.playing) return;
        if (state.index >= frames.length - 1) {
          state.playing = false;
          renderFrame();
          return;
        }
        state.index += 1;
        renderFrame();
        schedule();
      }, delayMs());
    }
    function startFrom(index) {
      clearTimer();
      state.index = index;
      state.playing = true;
      renderFrame();
      schedule();
    }

    toggle.addEventListener('click', () => {
      if (state.playing) {
        pause();
        renderFrame();
        return;
      }
      startFrom(state.index >= frames.length - 1 ? 0 : state.index);
    });
    prev.addEventListener('click', () => {
      pause();
      state.index = Math.max(0, state.index - 1);
      renderFrame();
    });
    next.addEventListener('click', () => {
      pause();
      state.index = Math.min(frames.length - 1, state.index + 1);
      renderFrame();
    });
    slider.addEventListener('input', () => {
      pause();
      state.index = Math.max(0, Math.min(frames.length - 1, Number(slider.value) || 0));
      renderFrame();
    });
    speedSel.addEventListener('change', () => {
      const value = Number(speedSel.value);
      state.speed = value === 0.5 || value === 2 ? value : 1;
      updateSpeedNote();
      if (state.playing) schedule();
      renderFrame();
    });
    document.addEventListener('visibilitychange', () => {
      if (document.hidden && state.playing) {
        pause();
        renderFrame();
      }
    });

    updateSpeedNote();
    renderFrame();
  }

  // ── 03 · Scale ──────────────────────────────────────────────────────────
  function renderScale() {
    const sc = DATA.scale;
    const tiers = sc.tiers;
    const tierColors = ['#45d6ff', '#77cdff', '#a699ff'];
    qs('#scale-meta').textContent = `主运行 ${sc.runId} · 规范化检查 ${sc.checksPassed}/${sc.checksTotal}（三档各 58 + 顶层 ${sc.topChecksPassed}/${sc.topChecksTotal}）· 整幕 ${secs(sc.durationMs)} · 每档 220 事件`;

    const maxWall = Math.max(...tiers.map((t) => t.wallMs));
    qs('#scale-wall-bars').innerHTML = tiers.map((tier, index) => (
      `<div class="hbar-row"><div class="hbar-label"><b>${tier.threads} 线程</b><span>${tier.processes} 进程 · ${tier.writersPerProcess}W+${tier.readersPerProcess}R</span></div>`
      + `<div class="hbar-track" role="img" aria-label="${tier.threads} 线程负载墙钟 ${dec(tier.wallMs)} 毫秒"><span class="hbar-fill reveal-bar" style="--w:${(tier.wallMs / maxWall * 100).toFixed(2)}%;--bar-color:${tierColors[index % tierColors.length]}"></span></div>`
      + `<div class="hbar-value">${dec(tier.wallMs)} <small>ms</small></div></div>`
    )).join('');
    const first = tiers[0];
    const last = tiers[tiers.length - 1];
    qs('#scale-wall-note').innerHTML = `负载墙钟 <b>${dec(first.wallMs)} → ${dec(last.wallMs)} ms</b>（${first.threads} → ${last.threads} 线程，Δ ${signedDec(last.wallMs - first.wallMs)} ms）。`
      + `三档均完成 220/220 写入、写重试 0，墙钟是“首进程启动到最后一个客户端退出”。`;

    const latDefs = [
      ['p50', 'p50', '#45d6ff'],
      ['p95', 'p95', '#9b8cff'],
      ['p99', 'p99', '#ffc857']
    ];
    const maxLat = Math.max(...tiers.flatMap((tier) => latDefs.map((d) => tier.latencyMs[d[0]])));
    qs('#scale-latency-grid').innerHTML = tiers.map((tier) => (
      `<div class="lat-group"><div class="lat-group-title"><b>${tier.threads} 线程</b><span>${tier.readers.expectedThreads} 读者线程</span></div>`
      + latDefs.map(([key, label, color]) => (
        `<div class="lat-row"><span class="lat-name">${label}</span>`
        + `<div class="lat-track" role="img" aria-label="${tier.threads} 线程 ${label} 写延迟 ${dec(tier.latencyMs[key])} 毫秒"><span class="lat-fill reveal-bar" style="--w:${(tier.latencyMs[key] / maxLat * 100).toFixed(2)}%;--bar-color:${color}"></span></div>`
        + `<span class="lat-value">${dec(tier.latencyMs[key])}</span></div>`
      )).join('') + '</div>'
    )).join('');
    qs('#scale-latency-note').innerHTML = `p50 <b>${dec(first.latencyMs.p50)} → ${dec(last.latencyMs.p50)} ms</b>，p99 <b>${dec(first.latencyMs.p99)} → ${dec(last.latencyMs.p99)} ms</b>。`
      + '墙钟更短与单次写延迟更高同时出现——这是本次短负载的观察，不是容量结论。';

    const rows = [
      ['负载墙钟（ms）', (t) => dec(t.wallMs)],
      ['吞吐（events/s）', (t) => dec(t.throughputEventsPerSec)],
      ['写入 ok / total', (t) => `${t.writes.ok}/${t.writes.total}`],
      ['写重试 / max attempts', (t) => `${t.writes.retries} / ${t.writes.maxAttempts}`],
      ['读者观测 ok / total', (t) => `${t.readers.ok}/${t.readers.observations}`],
      ['读者线程（实际 / 期望）', (t) => `${t.readers.actualThreads} / ${t.readers.expectedThreads}`],
      ['写延迟 p50（ms）', (t) => dec(t.latencyMs.p50)],
      ['写延迟 p95（ms）', (t) => dec(t.latencyMs.p95)],
      ['写延迟 p99（ms）', (t) => dec(t.latencyMs.p99)],
      ['最终 commit = applied', (t) => `${t.convergence.commit} = ${t.convergence.applied}`],
      ['三节点 apply_lag', (t) => String(t.convergence.lag)],
      ['检查', (t) => `${t.checksPassed}/${t.checksTotal} PASS`]
    ];
    qs('#scale-table').innerHTML = `<table class="data-table tier-table">`
      + `<caption>表 1 · 并发阶梯实测（${esc(sc.runId)}；单机 WSL2，短负载只作功能与机制观察）</caption>`
      + `<thead><tr><th scope="col">指标</th>${tiers.map((tier) => `<th scope="col"><div class="tier-head"><b>${tier.threads} 线程</b><span class="status-pill pass">${esc(tier.status)}</span></div></th>`).join('')}</tr></thead>`
      + `<tbody>${rows.map(([label, fn]) => `<tr><td class="label-cell">${esc(label)}</td>${tiers.map((tier) => `<td class="num">${esc(fn(tier))}</td>`).join('')}</tr>`).join('')}</tbody></table>`;
  }

  // ── 04 · Fault & replay ─────────────────────────────────────────────────
  function renderFault() {
    const f = DATA.fault;
    const lay = f.layout;
    const flt = f.fault;
    const wr = f.writes;
    const rp = f.replay;
    const readers = f.readers;
    const conv = f.convergence;
    const acc = f.logAccounting;

    qs('#fault-facts').innerHTML = [
      `<span class="fact-chip"><b>${lay.threadsTotal}</b> 线程 · ${lay.processes} 进程</span>`,
      `<span class="fact-chip danger"><b>SIGKILL</b> @ ${flt.acceptedAtKill} 笔已确认</span>`,
      `<span class="fact-chip">leader <b>${flt.oldLeader} → ${f.election.newLeader}</b> · term <b>${flt.oldLeaderTermBefore} → ${f.election.newTerm}</b></span>`,
      `<span class="fact-chip">写入 <b>${wr.ok}/${wr.total}</b> · 写重试 <b>${wr.retries}</b></span>`,
      `<span class="fact-chip good">重放 <b>${rp.successes}/${rp.requested}</b> · DB 不变</span>`,
      `<span class="fact-chip good">commit=applied <b>${conv.commit}</b> · lag ${conv.lag}</span>`
    ].join('');

    const termsText = Object.keys(wr.termsOfOkWrites)
      .sort((a, b) => Number(a) - Number(b))
      .map((term) => `${wr.termsOfOkWrites[term]} 笔 @ term ${term}`)
      .join(' / ');

    const steps = [
      {
        tag: '01', tone: 'cyan',
        meta: `t+0 · ${lay.writersPerProcess}W+${lay.readersPerProcess}R × ${lay.processes} 进程 · op-delay ${lay.opDelayMs} ms`,
        title: `${lay.threadsTotal} 线程并发写入 ${flt.totalEvents} 个订单事件`,
        body: `${lay.processes} 个真实 <code>chaos-client</code> 进程各自开启 ${lay.writersPerProcess} 个写线程与 ${lay.readersPerProcess} 个读线程；当前 leader 为 node ${flt.oldLeader}（term ${flt.oldLeaderTermBefore}）。`
      },
      {
        tag: '02', tone: 'danger',
        meta: `负载起步后 +${dec(flt.killOffsetMs)} ms · 已确认 ${flt.acceptedAtKill} 笔`,
        title: `SIGKILL 当前 leader node ${flt.oldLeader}（${deckEdit(flt.killAt)}）`,
        body: `越过 ${flt.triggerAcceptedWrites} 笔已确认写的触发阈值后注入 <code>kill -9</code>；被杀瞬间已有 ${flt.acceptedAtKill} 笔写得到客户端确认，其余客户端继续运行。`
      },
      {
        tag: '03', tone: 'purple',
        meta: `杀后 +${dec(f.election.detectedAfterKillMs)} ms 观测到新 leader · ${f.election.probes} 次探测`,
        title: `node ${f.election.newLeader} 接棒，term ${flt.oldLeaderTermBefore} → ${f.election.newTerm}`,
        body: `幸存的两节点在新 term 选出新 leader：node ${flt.oldLeader} → node ${f.election.newLeader}。客户端没有换新请求号：重试继续复用同一组 <code>(client_id, request_id, sql)</code>。`
      },
      {
        tag: '04', tone: 'cyan',
        meta: `写入 ${wr.ok}/${wr.total} ok · 写重试 ${wr.retries} · failed ${wr.failed} / unknown ${wr.unknown}`,
        title: `${wr.opsWithRetries} 个逻辑写各自重试 ${wr.maxAttempts - 1} 次，最终每个事件恰好一行`,
        body: `成功写入按 term 分布：${termsText}。客户端进程全部正常退出；每个 <code>event_id</code> 在历史文件中恰好一条成功记录，集合等于计划。`
      },
      {
        tag: '05', tone: 'good',
        meta: `同请求重放 ${rp.successes}/${rp.requested} 成功 · 数据库保持不变`,
        title: `8 进程各重放前 ${rp.perProcess} 条：${rp.requested} 次请求全部幂等命中`,
        body: `${rp.processes} 个进程在各自负载结束后，各重放前 ${rp.perProcess} 条成功写（合计 ${rp.requested} 次 RPC）；<code>client_id / request_id / sql</code> 原样复用，服务端返回成功但不重复改表。重放前后真实 SQL 对账净额都是 +${int(f.database.totals.netAmount)}。`
      },
      {
        tag: '06', tone: 'good',
        meta: `旧 leader 重启 → 收敛 ${dec(f.restart.convergedMs)} ms · commit=applied=${conv.commit}`,
        title: '三节点追平、旧 leader 变 FOLLOWER，最终真实 SQL 对账通过',
        body: `node ${flt.oldLeader} 从原数据目录重启，${dec(f.restart.convergedMs)} ms 后追平为 ${esc(conv.oldLeaderRoleAfterRestart)}；三节点 commit=applied=${conv.commit}、apply_lag=${conv.lag}。最终真实 SQL 的 ${f.database.numericQueries} 项数值聚合 + 220 行逐行比对通过，规范化检查 ${f.checksPassed}/${f.checksTotal} PASS。`
      }
    ];
    qs('#fault-timeline').innerHTML = steps.map((step) => (
      `<li class="tl-item tone-${step.tone}"><span class="tl-dot" aria-hidden="true">${esc(step.tag)}</span>`
      + `<div class="tl-card"><div class="tl-meta">${esc(step.meta)}</div><h3>${esc(step.title)}</h3><p>${step.body}</p></div></li>`
    )).join('');

    qs('#fault-cluster').innerHTML = `<div class="node-grid">${conv.nodes.map((node) => {
      const isLeader = node.role === 'LEADER';
      const isOld = node.node === flt.oldLeader;
      let sub = `Follower · term ${conv.term}`;
      if (isOld && isLeader) sub = '旧 leader · 仍为 leader';
      else if (isOld) sub = '旧 leader · 重启后回归';
      else if (isLeader) sub = `新 leader · term ${conv.term}`;
      return `<div class="node-card ${isLeader ? 'leader' : ''} ${isOld ? 'old-leader' : ''}">`
        + `<div class="node-top"><span class="node-name">node ${node.node}</span><span class="node-role">${esc(node.role)}</span></div>`
        + `<div class="node-sub">${esc(sub)}</div>`
        + `<div class="node-stats"><span>commit <b>${node.commit}</b></span><span>applied <b>${node.applied}</b></span><span>lag <b>${node.lag}</b></span></div></div>`;
    }).join('')}</div>`;
    qs('#fault-cluster-meta').innerHTML = `<div><b>选举：</b>kill 后 <b>${dec(f.election.detectedAfterKillMs)} ms</b> 观测到新 leader（${f.election.probes} 次探测）；旧 leader node ${flt.oldLeader} 重启 → 再次收敛 <b>${dec(f.restart.convergedMs)} ms</b>，最终角色 ${esc(conv.oldLeaderRoleAfterRestart)}。</div>`
      + `<div><b>读数来源：</b>最终角色与计数来自三节点真实 <code>/metrics</code>；term ${conv.term}，leader node ${conv.leader}。</div>`;

    qs('#fault-accounting').innerHTML = `<div class="account-row"><span>DDL 后基线（初始 no-op + CREATE TABLE）</span><b>${acc.baselineAfterDdl}</b></div>`
      + `<div class="account-row"><span>${acc.logicalEvents} 条逻辑写 × 1 份</span><b>${acc.logicalEvents}</b></div>`
      + `<div class="account-row"><span>新 leader 当选 no-op</span><b>${acc.noopEntries}</b></div>`
      + `<div class="account-row subtotal"><span>无重复提案时的 commit</span><b>${acc.commitWithoutDuplicates}</b></div>`
      + `<div class="account-row"><span>额外重复提案（其中重放 ${acc.replayRequests} 次，另有重试窗口重复）</span><b class="plus">+${acc.extraEntries}</b></div>`
      + `<div class="account-row total"><span>最终三节点 commit = applied</span><b>${acc.finalCommit}</b></div>`;
    qs('#fault-readers-note').innerHTML = `<b>读者：</b>${readers.ok}/${readers.observations} 条观测全部 ok（live ${readers.liveOk} + final ${readers.finalOk}，读者侧重试 ${readers.retries} 次、最大 attempts ${readers.maxAttempts}）；每个 reader 的 COUNT 非降，SUM 只校验有效范围、不要求单调（本次范围 ${int(readers.sumMin)} … ${int(readers.sumMax)}）。多出的日志条目在 apply 端被去重，数据库最终严格 ${f.database.fullRowsReturned} 行、净额 +${int(f.database.totals.netAmount)}。`;
  }
  function deckEdit(iso) {
    const clock = clockOf(iso);
    return clock ? `本地 ${clock}` : '时间已记录';
  }

  // ── 05 · Reconciliation & PITR ──────────────────────────────────────────
  function renderPitr() {
    const p = DATA.pitr;
    const hl = p.hardLimit;
    const idx = p.indices;
    const failures = hl.failures || [];
    const failCountText = failures.map((f) => `${f.checksPassed}/${f.checksTotal}`).join('、');

    qs('#pitr-hard-limit-copy').innerHTML = `<p>完整 ${hl.fullPlanEvents} 事件计划在本构建上<strong>不能通过 PITR 恢复</strong>：${failures.length} 次独立全量尝试均在归档阶段失败，检查停在 ${esc(failCountText)}，<code>wal.archive_now_rc0</code> 抛出 <code>Tuple ID out of range</code>。单节点探针显示 <code>order_events</code> 表堆单页约 ${hl.approximateRowCeiling} 行即触顶，≥${hl.failsAtOrAboveRows} 行的快照在归档阶段即失败；要恢复完整 ${hl.fullPlanEvents} 行需要修改核心源码，本任务没有改。</p>`
      + `<p>因此下面演示的是<strong>确定性的前 ${hl.restoreEvents} 个事件（event_id 1..${hl.restoreEvents}）</strong>：快照 ${p.design.snapshotPrefixEvents} 行 + ${p.restore.recordsReplayed} 条 WAL 重放。PITR 幕的 ${p.checksPassed}/${p.checksTotal} PASS 仅属于这条 ${hl.restoreEvents} 事件恢复流程，<strong>不是 ${hl.fullPlanEvents} 事件恢复成功</strong>。</p>`;

    qs('#pitr-failure-chips').innerHTML = failures.map((f) => {
      const checkName = f.failedChecks && f.failedChecks[0] ? f.failedChecks[0].name : 'failed check';
      return `<a class="failure-chip" href="${esc(fileUrl(f.summaryRelPath))}" target="_blank" rel="noopener"><b>FAIL ${f.checksPassed}/${f.checksTotal}</b> ${esc(f.runId)} · ${esc(checkName)} ↗</a>`;
    }).join('');
    qs('#pitr-failure-details').innerHTML = failures.map((f) => (
      `<div class="failure-detail-item"><div class="failure-detail-head"><span>${esc(f.runId)}</span><span class="status-pill fail">FAIL ${f.checksPassed}/${f.checksTotal}</span><span>${esc(dt(f.startedAt))}</span></div>`
      + f.failedChecks.map((c) => `<pre>${esc(c.name)}: ${esc(c.detail)}</pre>`).join('')
      + `<div class="link-row"><a href="${esc(fileUrl(f.summaryRelPath))}" target="_blank" rel="noopener">pitr_summary.json</a></div></div>`
    )).join('');

    const arrow = '<span class="band-arrow" aria-hidden="true">→</span>';
    qs('#pitr-band').innerHTML = `<span class="band-step"><b>全量计划 ${hl.fullPlanEvents} 行</b></span>${arrow}`
      + `<span class="band-step snapshot"><b>快照 ${p.design.snapshotPrefixEvents} 行</b> · index ${idx.snapshot}</span>`
      + `<span class="band-arrow" aria-hidden="true">+</span>`
      + `<span class="band-step good"><b>WAL ${p.design.tailEvents} 条重放</b></span>${arrow}`
      + `<span class="band-step"><b>基线 ${p.baseline.count} 行</b> · index ${idx.baseline}</span>${arrow}`
      + `<span class="band-step bad"><b>+${p.wrong.deltaCount} 条错误 SQL → ${p.wrong.count} 行</b> · index ${idx.wrong}</span>${arrow}`
      + `<span class="band-step target"><b>restore --target-index ${p.restore.targetIndex}</b></span>${arrow}`
      + `<span class="band-step good"><b>恢复节点 ${p.restored.count} 行</b></span>`;

    const stages = [
      {
        cls: 'stage-baseline', step: 'A · BASE', badge: '基线快照', title: '启动基线：160 行合法事件',
        count: p.baseline.count, amount: signed(p.baseline.netAmount),
        desc: `前 ${p.design.snapshotPrefixEvents} 行装载后触发快照（index ${idx.snapshot}）；随后 ${p.design.tailEvents} 条合法事件写入并由 WAL 重放到 index ${idx.baseline}。真实 SQL ${p.baseline.queriesPassed}/${p.baseline.queriesTotal} 对账通过。`,
        foot: [`index ${idx.baseline}`, `queries ${p.baseline.queriesPassed}/${p.baseline.queriesTotal}`, 'rows_match=true']
      },
      {
        cls: 'stage-wrong', step: 'B · WRONG', badge: '注入错误批次', title: '5 条错误 INSERT 把库弄脏',
        count: p.wrong.count, amount: signed(p.wrong.netAmount),
        desc: `写入计划外 event_id 9001..9005（含 −77,777 的退款 9003）。真实 SQL 接受它们（表没有外键）；相对基线 +${p.wrong.deltaCount} 行、净额 +${int(p.wrong.deltaNet)}。错误状态对账 ${p.wrong.queriesPassed}/${p.wrong.queriesTotal} 通过，存在性探针确认脏行已经入库。`,
        foot: [`index ${idx.wrong}`, `Δ +${p.wrong.deltaCount} 行 / +${int(p.wrong.deltaNet)}`, `${p.wrong.insertsOk}/5 错误写成功`]
      },
      {
        cls: 'stage-restored', step: 'C · RESTORE', badge: '独立恢复节点', title: 'PITR 到 index 162：只保留 160 行合法前缀',
        count: p.restored.count, amount: signed(p.restored.netAmount),
        desc: `<code>bustub-pitr restore</code> 以快照 index ${p.restore.snapshotIndex} + 截断 WAL 恢复到 target ${p.restore.targetIndex}：<code>records_replayed=${p.restore.recordsReplayed}</code>、<code>segments_emitted=${p.restore.segmentsEmitted}</code>。错误 ID 全部缺席；${p.restored.queriesPassed}/${p.restored.queriesTotal} 对账通过，行集哈希与基线一致。`,
        foot: ['wrong ids absent', `fence hits ${p.restored.fenceHits}`, `apply_lag ${p.restore.restoredNodeApplyLag}`, p.restore.restoreMode]
      },
      {
        cls: 'stage-original', step: 'D · ORIGINAL', badge: '原集群 · 未回滚', title: '原集群从原数据目录重启：仍是 165 行',
        count: p.originalAfterRestore.count, amount: signed(p.originalAfterRestore.netAmount),
        desc: `PITR 产出的是独立恢复节点，不是对原集群的原地回滚。原三节点从自己的数据目录重启后仍保留错误批次（<code>rollback_observed=false</code>），${p.originalAfterRestore.queriesPassed}/${p.originalAfterRestore.queriesTotal} 对账按“错误状态”的期望值通过。`,
        foot: [`index ${idx.wrong}`, 'rollback_observed=false', 'rows_match=true']
      }
    ];
    qs('#pitr-stages').innerHTML = stages.map((stage) => (
      `<article class="stage-card ${stage.cls}"><div class="stage-tag"><span class="stage-step">${esc(stage.step)}</span><span>${esc(stage.badge)}</span></div>`
      + `<h3>${esc(stage.title)}</h3><div class="stage-metric">${stage.count}<small>行</small></div>`
      + `<div class="stage-amount">SUM(amount) ${esc(stage.amount)}</div><p>${stage.desc}</p>`
      + `<div class="stage-foot">${stage.foot.map((item) => `<span>${esc(item)}</span>`).join('')}</div></article>`
    )).join('');

    qs('#pitr-notes').innerHTML = `<article class="panel-card"><h3>为什么快照是 index ${idx.snapshot} / ${p.design.snapshotPrefixEvents} 行，而不是 ${p.design.restoreEvents} 行？</h3>`
      + `<p>目标是恢复到 ${p.baseline.count} 个合法事件（index ${idx.baseline}）。<code>bustub-pitr restore --target-index N</code> 要求目标 index 大于快照 index，因此快照取在第 ${p.design.snapshotPrefixEvents} 行之后（index ${idx.snapshot}）；最后 ${p.design.tailEvents} 条合法事件留给 WAL 回放到 index ${idx.baseline}。错误批次在 index ${idx.baseline + 1}..${idx.wrong}，目标 ${idx.baseline} 之后不再回放，所以被截断。</p>`
      + `<p>快照由真实 <code>raftctl --snapshot</code> 触发并归档到对象存储：index ${p.snapshot.index} / term ${p.snapshot.term} / ${int(p.snapshot.bytes)} 字节 / crc32 <code>${esc(p.snapshot.crc32)}</code>。完整 220 事件不能在本构建走通，失败证据见上方链接与 <a href="../docs/展示方案/03_日终对账与PITR.md">方案 03</a>、<a href="../docs/展示方案/07_录屏脚本与讲稿.md">方案 07</a>。</p></article>`
      + `<article class="panel-card"><h3>恢复节点核对读数（真实 SQL 与 /metrics）</h3><div class="kv-list">`
      + `<div class="kv-row"><span>restore 输出模式</span><b>${esc(p.restore.restoreMode)}</b></div>`
      + `<div class="kv-row"><span>快照 index → 目标 index</span><b>${p.restore.snapshotIndex} → ${p.restore.targetIndex}</b></div>`
      + `<div class="kv-row"><span>WAL records_replayed / segments</span><b>${p.restore.recordsReplayed} / ${p.restore.segmentsEmitted}</b></div>`
      + `<div class="kv-row"><span>恢复节点 raft_snapshot_index</span><b>${p.restore.restoredNodeSnapshotIndex}</b></div>`
      + `<div class="kv-row"><span>恢复节点 apply_lag / fence hits</span><b>${p.restore.restoredNodeApplyLag} / ${p.restored.fenceHits}</b></div>`
      + `<div class="kv-row"><span>恢复行集 SHA-256 == 基线</span><b>${esc(String(p.restored.rowsSha256).slice(0, 16))}…</b></div>`
      + `<div class="kv-row"><span>错误 ID 缺席探针（9001..9005 与 ≥9001）</span><b>${p.restored.wrongIdProbes}/${p.restored.wrongIdProbes} ok</b></div>`
      + `<div class="kv-row"><span>原集群 rollback_observed</span><b>false（仍为 ${p.originalAfterRestore.count} 行 / ${signed(p.originalAfterRestore.netAmount)}）</b></div>`
      + '</div></article>';
  }

  // ── 06 · SQL ingress A/B ────────────────────────────────────────────────
  function renderIngress() {
    const ing = DATA.ingress;
    const stable = ing.directionStable === true;
    const earlier = ing.earlier;

    const dirText = (dirs) => dirs.map((d) => {
      const who = d.faster === 'tie' ? '持平' : `${d.faster === 'main' ? 'main' : 'ingress'} 更快`;
      return `${d.tier} 档 ${who}（Δ ${signedDec(d.deltaMs)} ms）`;
    }).join('，');

    const verdict = qs('#ingress-verdict');
    verdict.className = `verdict${stable ? ' stable' : ''}`;
    verdict.innerHTML = `<span class="verdict-icon" aria-hidden="true">${stable ? '✓' : '⇄'}</span><div class="verdict-copy">`
      + `<strong>功能 A/B：${ing.arms.length * 2}/${ing.arms.length * 2} 组全 PASS · 检查 ${ing.checksPassed}/${ing.checksTotal} · 性能方向：${stable ? '本次方向一致，但仍是单样本' : '不稳定，不作胜负结论'}</strong>`
      + `<span class="verdict-sub">本次 ${esc(ing.runId)}：${esc(dirText(ing.directions))}。`
      + `${earlier ? `前次 ${esc(earlier.runId)}：${esc(dirText(ing.earlierDirections))}。` : '未找到前次独立运行证据。'}`
      + `${stable ? '单机短负载的单样本观察，仍不能当性能结论。' : '两次运行方向不一致 → 秒级单样本墙钟不足以论性能。'}</span></div>`;

    const abCard = (runId, title, arms, directions, checksLine, subNote) => {
      const maxWall = Math.max(...arms.flatMap((arm) => [arm.main.wallMs, arm.ingress.wallMs]));
      const groups = arms.map((arm) => {
        const direction = directions.find((d) => d.tier === arm.tier);
        const delta = direction ? direction.deltaMs : arm.ingress.wallMs - arm.main.wallMs;
        const faster = direction ? direction.faster : (arm.ingress.wallMs < arm.main.wallMs ? 'ingress' : (arm.main.wallMs < arm.ingress.wallMs ? 'main' : 'tie'));
        const fasterLabel = faster === 'tie' ? '两入口持平' : `${faster === 'main' ? 'main' : 'ingress'} 本次较短`;
        const rows = ['main', 'ingress'].map((armName) => {
          const data = arm[armName];
          return `<div class="pair-row"><span class="pair-name">${armName}</span>`
            + `<div class="pair-track" role="img" aria-label="${arm.tier} 线程 ${armName} 入口负载墙钟 ${dec(data.wallMs)} 毫秒"><span class="pair-fill ${armName} reveal-bar" style="--w:${(data.wallMs / maxWall * 100).toFixed(2)}%"></span></div>`
            + `<span class="pair-value">${dec(data.wallMs)} ms</span></div>`;
        }).join('');
        return `<div class="ab-group"><div class="ab-tier-head"><b>${arm.tier} 线程<span class="tier-sub">${arm.main.readers.expectedThreads} 读者线程 · 220 事件</span></b>`
          + `<span class="delta-chip">Δ(ingress−main) ${esc(signedDec(delta))} ms · ${esc(fasterLabel)}</span></div>${rows}</div>`;
      }).join('');
      return `<div class="ab-card-head"><h3>${esc(title)}<small>${esc(runId)}</small></h3><span class="status-pill pass">${esc(checksLine)}</span></div>`
        + `<p class="ab-card-sub">${esc(subNote)}</p>${groups}`
        + '<div class="ab-legend"><span class="lg">main：主入口 SQL</span><span class="lg ingress">ingress：--sql-ingress-ports SQL 入口</span><span class="lg delta">条形按该次最大墙钟缩放 · Δ = ingress − main</span></div>';
    };

    qs('#ingress-primary-card').innerHTML = abCard(
      ing.runId,
      '本次主运行：入口 A/B 实测',
      ing.arms,
      ing.directions,
      `${ing.checksPassed}/${ing.checksTotal} PASS`,
      `op-delay 10 ms，主入口与 ingress 各用独立新集群；四组臂×档功能全部通过。本次墙钟：${dirText(ing.directions)}。`
    );

    const earlierCard = qs('#ingress-earlier-card');
    if (earlier) {
      earlierCard.innerHTML = abCard(
        earlier.runId,
        '前次独立运行：作为方向对照',
        earlier.arms,
        ing.earlierDirections,
        `${earlier.checksPassed}/${earlier.checksTotal} PASS`,
        `较早一次同口径运行。前次墙钟：${dirText(ing.earlierDirections)}；与本次对照即可看出快慢方向是否稳定。`
      );
    } else {
      earlierCard.innerHTML = '<div class="ab-card-head"><h3>前次独立运行<small>未提供</small></h3><span class="status-pill amber">N/A</span></div><p class="ab-card-sub">没有找到前次运行证据，无法比较方向稳定性；请以功能区数据显示的本次单样本为准。</p>';
    }

    qs('#ingress-results-hint').textContent = `规范化 ${ing.checksPassed}/${ing.checksTotal} = 四组 ${ing.arms.reduce((sum, arm) => sum + arm.main.checksPassed + arm.ingress.checksPassed, 0)} + 顶层 ${ing.topChecksPassed}/${ing.topChecksTotal} · ingress workers=${ing.ingressWorkers}`;

    const resultRows = ing.arms.flatMap((arm) => ['main', 'ingress'].map((armName) => {
      const data = arm[armName];
      return `<tr><td><span class="row-title">${arm.tier} 线程 / ${armName}</span></td>`
        + `<td class="num">${dec(data.wallMs)} ms</td><td class="num">${dec(data.throughputEventsPerSec)}</td>`
        + `<td class="num">${data.writes.ok}/${data.writes.total}</td><td class="num">${data.writes.retries}</td>`
        + `<td class="num">${data.readers.ok}/${data.readers.observations}</td>`
        + `<td class="num">${data.checksPassed}/${data.checksTotal} PASS</td>`
        + `<td>${data.endpoint.checkedOkRecords}/${data.endpoint.checkedOkRecords} 条记录均走 ${armName} 端口（${data.endpoint.expectedPortCount} 个）</td></tr>`;
    }));
    qs('#ingress-results').innerHTML = `<table class="data-table">`
      + `<caption>表 3 · 四组功能结果（${esc(ing.runId)}；实际墙钟与吞吐只描述本次运行）</caption>`
      + '<thead><tr><th>组</th><th class="num">墙钟</th><th class="num">吞吐 events/s</th><th class="num">写入 ok / total</th><th class="num">写重试</th><th class="num">读者 ok / obs</th><th class="num">检查</th><th>端点证据</th></tr></thead>'
      + `<tbody>${resultRows.join('')}</tbody></table>`;

    qs('#ingress-notes').innerHTML = `<article class="panel-card"><h3>入口怎么分工</h3>`
      + `<p><code>chaos-client --sql-ingress-ports</code>：连接与拓扑发现仍走 main 监听，SQL RPC 选择 ingress 端口；ingress 服务默认 <strong>${ing.ingressWorkers}</strong> 个 worker。本次没有新增专用 ingress 导出计数器，端点证据来自客户端每条成功 SQL 记录的端口字段。</p>`
      + `<p>四组均写入 220/220、写重试 0、读者观测全部 ok、数据库对账全部通过；每组 main ${ing.arms[0].main.checksTotal}/${ing.arms[0].main.checksTotal}、ingress ${ing.arms[0].ingress.checksTotal}/${ing.arms[0].ingress.checksTotal} 项检查。</p></article>`
      + `<article class="panel-card"><h3>为什么不下“谁更快”的结论</h3>`
      + `<p>${stable ? '这次两档方向一致，但仍是单机、短负载、单样本的观察，不能当作性能结论。' : '前次两档都是 ingress 更快；本次 64 档 ingress 更快，128 档却变成 main 更快。墙钟差值受同机调度与主机负载影响，单样本不足以论性能，更不能称为容量或 SLA 改进。'}</p>`
      + '<p>可以确定的只有：两种入口在本演示范围内<strong>功能都正确、检查都通过</strong>。</p></article>';
  }

  // ── 07 · HTTP isolation ─────────────────────────────────────────────────
  function renderHttp() {
    const h = DATA.http;
    const pb = h.slowProbe.blocking;
    const pe = h.slowProbe.epoll;
    const sr = h.slowReader.epoll;
    const rd = sr.readers;

    qs('#http-meta').textContent = `${h.checksPassed}/${h.checksTotal} PASS · harness ${dec(h.durationSeconds)} s · ${h.config.trials} trials/scenario`;

    const probeBlock = (name, sub, data, tone) => {
      const total = data.holdTotal;
      const ok = data.holdOk;
      const ratio = total ? ok / total * 100 : 0;
      return `<div class="probe-block"><div class="probe-head"><span class="probe-name">${esc(name)}<small>${esc(sub)}</small></span><span class="probe-value ${tone}">${ok} / ${total}</span></div>`
        + `<div class="probe-track" role="img" aria-label="${esc(name)} 持连接期间 /healthz 探针成功 ${ok}/${total}"><span class="probe-fill ${tone} reveal-bar" style="--w:${ratio.toFixed(2)}%"></span></div>`
        + `<div class="probe-foot"><span>hold 期间 /healthz：<b>${ok}/${total}</b> 成功</span><span>recovery：<b>${data.recoveryOk}/${data.recoveryTotal}</b></span><span>超时：<b>${data.holdFailed}</b></span></div></div>`;
    };
    qs('#http-probe-compare').innerHTML = probeBlock('blocking', '对照基线 · 单线程阻塞', pb, 'bad')
      + probeBlock('epoll', '事件循环 · 非阻塞 I/O', pe, 'good');
    qs('#http-probe-foot').innerHTML = `blocking 的 <b>${pb.holdOk}/${pb.holdTotal}</b> 是预期病态对照（${pb.holdFailed} 次探针全部 1 s 超时），说明慢请求头会队头阻塞；epoll 在同样持有慢连接期间 <b>${pe.holdOk}/${pe.holdTotal}</b> 全部成功。恢复期两组均为 ${pb.recoveryOk}/${pb.recoveryTotal} 与 ${pe.recoveryOk}/${pe.recoveryTotal}。`;

    qs('#http-reader-body').innerHTML = `<div class="reader-kpis">`
      + `<div class="reader-kpi good"><b>${rd.truncated}/${rd.attempted}</b><span>慢读者被截断并回收</span><small>closed_by_peer = ${rd.closedByPeer}</small></div>`
      + `<div class="reader-kpi warn"><b>${rd.blobBodyComplete}</b><span>完整收到 /blob 响应体</span><small>released_after_timeout = ${rd.releasedAfterTimeout}</small></div>`
      + `<div class="reader-kpi"><b>${sr.holdOk}/${sr.holdTotal}</b><span>hold 期间探针成功</span><small>recovery ${sr.recoveryOk}/${sr.recoveryTotal} · 超时 ${sr.holdFailed}</small></div></div>`
      + `<div class="http-subhead"><b>进程 fd 中位数（/proc 采样）</b><span>空闲 → 持连接期间 → 回收后</span></div>`
      + `<div class="fd-flow" role="img" aria-label="fd 中位数：空闲 ${sr.fdMedian.idle}，持连接期间 ${sr.fdMedian.during}，回收后 ${sr.fdMedian.after}">`
      + `<div class="fd-node"><b>${sr.fdMedian.idle}</b><span>IDLE</span></div><span class="fd-arrow" aria-hidden="true">→</span>`
      + `<div class="fd-node during"><b>${sr.fdMedian.during}</b><span>DURING</span></div><span class="fd-arrow" aria-hidden="true">→</span>`
      + `<div class="fd-node"><b>${sr.fdMedian.after}</b><span>AFTER</span></div></div>`
      + `<div class="http-probes-note">仅测 epoll：每 trial <b>${h.config.slowReadersPerTrial}</b> 个不读响应的 <code>/blob</code> 客户端 × <b>${sr.trialsValid}</b> trials = <b>${rd.attempted}</b> 条；每条响应体 ${Math.round(h.config.slowReaderBytes / 1048576)} MiB，读超时 ${h.config.readerTimeoutSeconds} s。${rd.sent}/${rd.attempted} 条请求均已发送，${rd.releasedAfterTimeout}/${rd.attempted} 在超时后被释放。</div>`;

    qs('#http-reader-foot').innerHTML = `epoll 的 ${sr.trialsPassed}/${h.config.trials} 个 trial 全部通过：慢读者被对端关闭（closed_by_peer=${rd.closedByPeer}）、截断（truncated=${rd.truncated}）并回收，没有完整响应体；进程 fd 中位数 <b>${sr.fdMedian.idle} → ${sr.fdMedian.during} → ${sr.fdMedian.after}</b>。`;
    qs('#http-caveats').innerHTML = (h.caveats || []).map((c) => `<li>${esc(c)}</li>`).join('');
  }

  // ── 09 · Evidence / footer ──────────────────────────────────────────────
  function renderEvidence() {
    const m = DATA.master;
    const rows = [];
    rows.push(`<tr class="master-row"><td><span class="row-title">全量总编排<small>master</small></span></td>`
      + `<td class="run-cell">${esc(m.runId)}</td><td><span class="status-pill pass">${esc(m.status)}</span></td>`
      + `<td class="num">${int(m.checksPassed)}/${int(m.checksTotal)}</td><td class="num">${secs(m.durationMs)}</td>`
      + `<td><div class="link-row"><a href="${esc(fileUrl(m.summaryRelPath))}" target="_blank" rel="noopener">summary.json</a>${m.reportRelPath ? `<a href="${esc(fileUrl(m.reportRelPath))}" target="_blank" rel="noopener">report.md</a>` : ''}</div></td></tr>`);
    DATA.acts.forEach((act) => {
      rows.push(`<tr><td><span class="row-title">${esc(act.title)}<small>${esc(act.id)} · 第 ${act.order} 幕</small></span></td>`
        + `<td class="run-cell">${esc(act.evidenceRunId)}</td><td><span class="status-pill pass">${esc(act.status)}</span></td>`
        + `<td class="num">${act.checksPassed}/${act.checksTotal}</td><td class="num">${secs(act.durationMs)}</td>`
        + `<td><div class="link-row"><a href="${esc(fileUrl(act.summaryRelPath))}" target="_blank" rel="noopener">summary.json</a>${act.reportRelPath ? `<a href="${esc(fileUrl(act.reportRelPath))}" target="_blank" rel="noopener">report.md</a>` : ''}</div></td></tr>`);
    });
    qs('#evidence-table').innerHTML = '<table class="data-table">'
      + '<caption>表 2 · 主证据索引（耗时是总编排对每一幕的墙钟计时，含启停与清理；每幕内部时长另记于各自 summary）</caption>'
      + '<thead><tr><th>幕</th><th>运行 ID</th><th>状态</th><th class="num">规范化检查</th><th class="num">耗时</th><th>证据原文</th></tr></thead>'
      + `<tbody>${rows.join('')}</tbody></table>`;

    const src = DATA.sources || {};
    qs('#provenance-meta').textContent = `schema ${DATA.schema} · generatedAt ${dt(DATA.generatedAt)} · 校验后生成`;
    const extra = [
      ['页面数据 JSON', 'demo-site/data/ecommerce-showcase.json'],
      ['页面数据 JS', 'demo-site/data/ecommerce-showcase.js'],
      ['总编排 summary', m.summaryRelPath],
      ['总编排 report.md', m.reportRelPath],
      ['独立重复全量', src.repeatMaster && src.repeatMaster.summaryRelPath],
      ['前次 ingress 运行', src.earlierIngress && src.earlierIngress.summaryRelPath]
    ];
    (src.pitrFailures || []).forEach((f) => extra.push([`PITR 失败 ${f.runId}`, f.summaryRelPath]));
    if (DATA.recording && DATA.recording.artifacts) {
      extra.push(['录制 manifest', DATA.recording.artifacts.manifestRelPath]);
      extra.push(['录制 frames.json', DATA.recording.artifacts.framesRelPath]);
      extra.push(['录制 raw ANSI', DATA.recording.artifacts.rawAnsiRelPath]);
      extra.push(['录制 terminal_text', DATA.recording.artifacts.terminalTextRelPath]);
      extra.push(['录制对应 live summary', DATA.recording.liveSummaryRelPath]);
    }
    extra.push(['数据生成脚本', 'scripts/demo/build_ecommerce_site_data.py']);
    extra.push(['PTY 录制脚本', 'scripts/demo/record_ecommerce_demo.py']);
    extra.push(['六幕总编排脚本', 'scripts/demo/showcase_ecommerce.py']);
    qs('#extra-evidence-links').innerHTML = srcLinks(extra);
  }

  function renderFooter() {
    const rec = DATA.recording;
    qs('#footer-meta').textContent = `schema ${DATA.schema} · generatedAt ${dt(DATA.generatedAt)} · 主运行 ${DATA.master.runId} · 回放 ${rec ? rec.recordingId : '未嵌入'} · 全部数据来自本地真实运行`;
  }

  // ── Copy buttons with clipboard fallback ────────────────────────────────
  function legacyCopy(text) {
    const area = document.createElement('textarea');
    area.value = text;
    area.setAttribute('readonly', '');
    area.style.position = 'fixed';
    area.style.top = '-1000px';
    area.style.left = '-1000px';
    area.style.opacity = '0';
    document.body.appendChild(area);
    area.focus();
    area.select();
    area.setSelectionRange(0, text.length);
    let ok = false;
    try {
      ok = document.execCommand('copy');
    } catch (err) {
      ok = false;
    }
    document.body.removeChild(area);
    return ok;
  }

  function setupCopyButtons() {
    const live = document.createElement('span');
    live.className = 'sr-only';
    live.setAttribute('role', 'status');
    live.setAttribute('aria-live', 'polite');
    document.body.appendChild(live);

    document.addEventListener('click', async (event) => {
      const target = event.target;
      const button = target && target.closest ? target.closest('.copy-btn') : null;
      if (!button) return;
      const text = button.getAttribute('data-copy') || '';
      if (!text) return;
      const original = button.dataset.label || button.textContent;
      button.dataset.label = original;
      let ok = false;
      try {
        if (navigator.clipboard && typeof navigator.clipboard.writeText === 'function') {
          await navigator.clipboard.writeText(text);
          ok = true;
        }
      } catch (err) {
        ok = false;
      }
      if (!ok) ok = legacyCopy(text);
      let selectedFallback = false;
      if (!ok) {
        // Last resort: select the visible command so the user can press Ctrl+C.
        const card = button.closest ? button.closest('.cmd-card') : null;
        const code = card ? card.querySelector('.cmd-code') : null;
        if (code && window.getSelection && document.createRange) {
          try {
            const range = document.createRange();
            range.selectNodeContents(code);
            const selection = window.getSelection();
            selection.removeAllRanges();
            selection.addRange(range);
            selectedFallback = true;
          } catch (err) {
            selectedFallback = false;
          }
        }
      }
      button.classList.remove('copied', 'failed');
      button.classList.add(ok ? 'copied' : 'failed');
      button.textContent = ok ? '已复制 ✓' : (selectedFallback ? '已选中，请按 Ctrl+C' : '复制失败，请手动选择');
      live.textContent = ok ? '命令已复制到剪贴板' : (selectedFallback ? '自动复制不可用，已选中命令文本，请按 Ctrl+C' : '复制失败，请手动选择命令文本');
      window.setTimeout(() => {
        button.classList.remove('copied', 'failed');
        button.textContent = original;
        if (selectedFallback && window.getSelection) {
          try { window.getSelection().removeAllRanges(); } catch (err) { /* ignore */ }
        }
      }, 2600);
    });
  }

  // ── Init ────────────────────────────────────────────────────────────────
  function init() {
    if (!DATA || DATA.schema !== 'ecommerce-showcase-site/1') {
      showDataError('未找到有效的 window.ECOMMERCE_SHOWCASE_DATA。请确认 data/ecommerce-showcase.js 与本页一起提供，或重新运行生成器。');
      return;
    }
    setupRevealAnimation();
    setupCopyButtons();

    const renderers = [
      ['hero', renderHero],
      ['flow', renderFlow],
      ['replay', renderReplay],
      ['scale', renderScale],
      ['fault', renderFault],
      ['pitr', renderPitr],
      ['ingress', renderIngress],
      ['http', renderHttp],
      ['evidence', renderEvidence],
      ['footer', renderFooter]
    ];
    let failures = 0;
    renderers.forEach(([name, fn]) => {
      try {
        fn();
      } catch (err) {
        failures += 1;
        if (window.console && console.error) console.error(`[ecommerce] render "${name}" failed:`, err);
      }
    });
    if (failures > 0) {
      showDataError(`有 ${failures} 个区块渲染失败；页面其余部分仍可阅读。请重新运行生成器，或打开浏览器控制台查看错误。`);
    }
    observeRevealBars();
  }

  init();
})();
