/* demo-site/visuals.js — interactive mechanism explainers.
 * Static teaching visuals + numbers taken from recorded real runs.
 * Animations/timelines are simplified mechanism illustrations; the source
 * facts and evidence are referenced on the page and in scripts/demo/README.md.
 */
(() => {
  "use strict";

  const $ = (id) => document.getElementById(id);
  const esc = (s) => String(s).replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
  const fmtInt = (n) => Number(n).toLocaleString("en-US");
  const fmtMs = (ms) => ms < 1 ? `${(ms * 1000).toFixed(0)} µs` : `${ms.toFixed(ms >= 10 ? 0 : 2)} ms`;
  const pct = (v) => `${v > 0 ? "+" : "−"}${Math.abs(v).toFixed(1)}%`;

  /* ======================================================================
   * 1. Dynamic membership
   * ==================================================================== */
  const MEMBERSHIP_STEPS = [
    {
      label: "启动",
      title: "3 个 voter 启动（simple 配置）",
      tag: "实测",
      rev: 1,
      phase: "simple",
      voters: [0, 1, 2],
      learners: [],
      retired: [],
      leader: 0,
      latest: "simple · voters [0,1,2] · rev 1",
      committed: "simple · voters [0,1,2] · rev 1",
      applied: "simple · voters [0,1,2] · rev 1",
      quorum: "多数派 = 2 / 3",
      note: "showcase_membership.sh 实测：3/3 /readyz、唯一 leader=node0、term=2、revision=1。此时 latest = committed = applied。",
    },
    {
      label: "learner",
      title: "空盘 learner 3、4 通过 --join 追平",
      tag: "实测",
      rev: 3,
      phase: "simple",
      voters: [0, 1, 2],
      learners: [3, 4],
      retired: [],
      leader: 0,
      latest: "simple · voters [0,1,2] + learners [3,4] · rev 3",
      committed: "simple · voters [0,1,2] + learners [3,4] · rev 3",
      applied: "simple · voters [0,1,2] + learners [3,4] · rev 3",
      quorum: "写仍只需 voters 的 2 / 3（learner 只追平、不计票）",
      note: "learner 通过带 CONFIG 的快照（index=7）+ 日志尾（log=11/12）追平。voters 仍是 [0,1,2]；SQL 查询仍为 8 行 / SUM=360。",
    },
    {
      label: "promote",
      title: "promote 3,4：joint → C_new（机制示意）",
      tag: "机制示意 + 实测",
      rev: 5,
      phase: "joint",
      voters: [0, 1, 2, 3, 4],
      learners: [],
      retired: [],
      leader: 0,
      latest: "joint · C_old [0,1,2] + C_new [0..4] · rev 4",
      committed: "joint · C_old + C_new · rev 4",
      applied: "simple · voters [0,1,2] · rev 3",
      quorum: "joint 阶段：C_old 的 2/3 且 C_new 的 3/5 都同意",
      note: "joint 窗口通常很短：本次实测 promote 后 rev 3→5（87 ms），采样只捕到 simple,pending，并没有硬断言采样到 joint。joint 提交后代码自动追加 C_new 并切回 simple。",
    },
    {
      label: "failover",
      title: "带 CONFIG 快照 → kill -9 leader 0 → 新 leader 1",
      tag: "实测",
      rev: 7,
      phase: "simple",
      voters: [0, 1, 2],
      learners: [],
      retired: [],
      leader: 1,
      latest: "simple · voters [0,1,2] · rev 7",
      committed: "simple · voters [0,1,2] · rev 7",
      applied: "simple · voters [0,1,2] · rev 7",
      quorum: "多数派 = 2 / 3",
      note: "先在 node0 上打带 CONFIG 的快照（index=14）再 kill -9；node1 成为新 leader（term=3）。随后 remove 3,4：5→3 voters，rev 5→7（91 ms）；SQL 仍为 8 行 / SUM=360。",
    },
    {
      label: "learner 5",
      title: "learner 5 通过 --join 加入",
      tag: "实测",
      rev: 8,
      phase: "simple",
      voters: [0, 1, 2],
      learners: [5],
      retired: [],
      leader: 1,
      latest: "simple · voters [0,1,2] + learners [5] · rev 8",
      committed: "simple · voters [0,1,2] + learners [5] · rev 8",
      applied: "simple · voters [0,1,2] + learners [5] · rev 8",
      quorum: "写仍只需 voters 的 2 / 3（learner 不计票）",
      note: "由 leader node1 接受 join；learner 5 只追平，不改变 quorum。",
    },
    {
      label: "replace",
      title: "replace leader 1 → 5；旧 leader 1 变 retired",
      tag: "实测",
      rev: 10,
      phase: "simple",
      voters: [0, 2, 5],
      learners: [],
      retired: [1],
      leader: null,
      latest: "simple · voters [0,2,5] · rev 10",
      committed: "simple · voters [0,2,5] · rev 10",
      applied: "simple · voters [0,2,5] · rev 10",
      quorum: "多数派 = 2 / 3",
      note: "replace 1=5：rev 9 追加、rev 10 提交（82 ms）。old_leader=node1 → retired；从盘重启仍 retired，SQL 探测不成功。最终 voters=[0,2,5]，leader 由新配置选出（本例不硬断言具体 id）。",
    },
  ];

  const MEMBERSHIP_GATES = [
    ["capability gate", "自动测试", "每个当前 voter 必须声明所需能力；缺失就 fail-closed，而且不写 CONFIG 条目。"],
    ["pending 串行", "自动测试", "同一时刻只允许一个未完成变更；pending 期间并发变更加入会得到 change_in_progress，读路径也拒绝服务。"],
    ["CONFIG 快照 FENCE", "自动测试", "成员模式下缺 CONFIG 的旧快照、bootstrap 与恢复配置冲突、revision 回退都会拒绝启动，不静默修复。"],
    ["ID / endpoint 边界", "真实进程负例", "同 ID 原地改 endpoint → replica_id_in_use（不写配置）；同 endpoint 重加幂等；不能 add self。不是支持 ID 重用。"],
  ];

  let memStep = 0;
  let memPlaying = false;
  let memTimer = null;

  function membershipNode(id, step) {
    let role = "未加入";
    let cls = "absent";
    if (step.retired.includes(id)) { role = "retired"; cls = "retired"; }
    else if (step.voters.includes(id)) { role = "voter"; cls = "voter"; }
    else if (step.learners.includes(id)) { role = "learner"; cls = "learner"; }
    if (step.leader === id) { role = "leader · voter"; cls += " leader"; }
    return `<div class="mem-node ${cls}"><b>node ${id}</b><span>${role}</span></div>`;
  }

  function renderMembership() {
    const panel = $("viz-membership");
    if (!panel) return;
    const s = MEMBERSHIP_STEPS[memStep];
    const nodes = [0, 1, 2, 3, 4, 5].map((id) => membershipNode(id, s)).join("");
    const stepBtns = MEMBERSHIP_STEPS.map((x, i) =>
      `<button class="mem-step ${i === memStep ? "active" : ""}" data-mem-tab="${i}">${esc(x.label)}</button>`
    ).join("");
    const gates = MEMBERSHIP_GATES.map(([name, kind, text]) =>
      `<div class="mem-gate"><div class="mem-gate-head"><b>${esc(name)}</b><span class="viz-chip">${esc(kind)}</span></div><p>${esc(text)}</p></div>`
    ).join("");
    const leaderText = s.leader === null ? "由新配置选出" : `node ${s.leader}`;
    const phaseText = s.phase === "joint" ? "joint (C_old + C_new)" : "simple";
    panel.innerHTML = `
      <div class="viz-card">
        <div class="viz-topline">
          <div>
            <div class="card-label">DYNAMIC MEMBERSHIP · 真实运行抽取</div>
            <h3 class="viz-title">动态成员：3 → 5 → 3 → 替换 leader</h3>
            <p class="viz-sub">来源：<code>showcase_membership.sh</code>（141/141 断言）；joint 窗口是机制示意，不是采样到的完整状态。</p>
          </div>
          <div class="viz-controls">
            <button class="btn small" data-mem-step="-1" aria-label="上一步">←</button>
            <span class="viz-counter">${memStep + 1} / ${MEMBERSHIP_STEPS.length}</span>
            <button class="btn small" data-mem-step="1" aria-label="下一步">→</button>
            <button class="btn small" data-mem-play>${memPlaying ? "⏸ 暂停" : "▶ 自动播放"}</button>
          </div>
        </div>
        <div class="mem-steps">${stepBtns}</div>
        <div class="mem-heading">
          <h4>${esc(s.title)}</h4>
          <span class="viz-chip ${s.tag.includes("示意") ? "warn" : "ok"}">${esc(s.tag)}</span>
          <span class="viz-chip">rev ${s.rev}</span>
        </div>
        <div class="viz-grid-2">
          <div>
            <div class="mem-board">${nodes}</div>
            <div class="mem-legend">
              <span><i class="dot voter"></i>voter（计票）</span>
              <span><i class="dot learner"></i>learner（追平）</span>
              <span><i class="dot retired"></i>retired（拒绝服务）</span>
              <span><i class="dot absent"></i>未加入</span>
            </div>
            <p class="viz-note">${esc(s.note)}</p>
          </div>
          <div class="mem-side">
            <div class="mem-phase-row">
              <span class="viz-chip ${s.phase === "joint" ? "warn" : "ok"}">${esc(phaseText)}</span>
              <span class="viz-chip">${esc(s.quorum)}</span>
            </div>
            <div class="config-lane"><span>latest</span><code>${esc(s.latest)}</code></div>
            <div class="config-lane"><span>committed</span><code>${esc(s.committed)}</code></div>
            <div class="config-lane"><span>applied</span><code>${esc(s.applied)}</code></div>
            <div class="mem-stats">
              <div><span>leader</span><b>${esc(leaderText)}</b></div>
              <div><span>revision</span><b>${s.rev}</b></div>
            </div>
          </div>
        </div>
        <div class="mem-gates">
          <div class="card-label">安全闸门 · 为什么不会“改到一半”</div>
          <div class="mem-gate-grid">${gates}</div>
        </div>
      </div>`;
  }

  function setMemStep(i) {
    memStep = (i + MEMBERSHIP_STEPS.length) % MEMBERSHIP_STEPS.length;
    renderMembership();
  }

  function stopMemPlay() {
    memPlaying = false;
    if (memTimer !== null) { clearInterval(memTimer); memTimer = null; }
  }

  function toggleMemPlay() {
    if (memPlaying) { stopMemPlay(); renderMembership(); return; }
    memPlaying = true;
    memTimer = setInterval(() => { setMemStep(memStep + 1); }, 2600);
    renderMembership();
  }

  /* ======================================================================
   * 2. B+ tree concurrency
   * ==================================================================== */
  const BTREE = {
    workload: "write-heavy uniform · 8 threads · 100k keys · 1.5s measure + 0.3s warmup · repeats=1 · seed 424242",
    global: { total: 130243, read: 127603, write: 2640, p99Ms: 2.359 },
    crabbing: { total: 202423, read: 60682, write: 141740, p99Ms: 0.2949 },
    writeSpeedup: 53.7,
    p99ReductionPct: -87.5,
    totalPct: 55.4,
    readPct: -52.4,
  };
  const BTREE_TIMELINES = {
    global: [
      { name: "T1 写 leaf A", segs: [{ s: 0, e: 42, text: "整树 X → leaf A" }] },
      { name: "T2 写 leaf B", segs: [{ s: 42, e: 76, text: "等待整树锁 → leaf B" }] },
      { name: "T3 读 leaf C", segs: [{ s: 76, e: 100, text: "整树 S → leaf C" }] },
    ],
    crabbing: [
      { name: "T1 写 leaf A", segs: [{ s: 0, e: 22, text: "root → internal" }, { s: 22, e: 92, text: "leaf A X" }] },
      { name: "T2 写 leaf B", segs: [{ s: 8, e: 30, text: "root → internal" }, { s: 30, e: 100, text: "leaf B X" }] },
      { name: "T3 读 leaf C", segs: [{ s: 16, e: 38, text: "root S → internal S" }, { s: 38, e: 85, text: "leaf C S" }] },
    ],
  };
  let btreeMode = "crabbing";

  function renderBtreeDiagram(mode) {
    if (mode === "global") {
      return `
        <div class="btree-diagram">
          <div class="bt-root-lock">整树锁：写 X / 读 S 由同一把树锁仲裁</div>
          <div class="bt-node root">root <span class="bt-lock">整树 X</span></div>
          <div class="bt-link">↓</div>
          <div class="bt-node internal">internal</div>
          <div class="bt-link">↓</div>
          <div class="bt-leaves">
            <div class="bt-node leaf">leaf A <small>T1 写</small></div>
            <div class="bt-node leaf">leaf B <small>T2 写</small></div>
            <div class="bt-node leaf">leaf C <small>T3 读</small></div>
          </div>
          <p class="btree-caption">即使是不同叶子，T1 的写也会挡住 T2 / T3。旧基线 <code>kGlobalLock</code>。</p>
        </div>`;
    }
    return `
      <div class="btree-diagram crabbing">
        <div class="bt-root-lock">latch crabbing：持父锁取子锁 → 拿到子锁后释放父锁</div>
        <div class="bt-node root">root <span class="bt-lock brief">短暂持有</span></div>
        <div class="bt-link">↓</div>
        <div class="bt-node internal">internal <span class="bt-lock shared">S / X</span></div>
        <div class="bt-link">↓</div>
        <div class="bt-leaves">
          <div class="bt-node leaf write">leaf A <small>T1 写</small><span class="bt-lock x">X</span></div>
          <div class="bt-node leaf write">leaf B <small>T2 写</small><span class="bt-lock x">X</span></div>
          <div class="bt-node leaf read">leaf C <small>T3 读</small><span class="bt-lock s">S</span></div>
        </div>
        <p class="btree-caption">root/internal 只短暂持有；不同叶子的 T1 写、T2 写与 T3 读可以并行。默认 <code>kCrabbing</code>。</p>
      </div>`;
  }

  function barLine(label, value, max, cls, display) {
    const width = Math.max(2, (value / max) * 100);
    return `<div class="bt-bar-line"><span class="bt-bar-tag">${esc(label)}</span><div class="bt-bar-track"><div class="bt-bar ${cls}" style="width:${width.toFixed(1)}%"></div></div><b>${esc(display)}</b></div>`;
  }

  function benchRow(name, unit, gVal, cVal, display, max, delta, better) {
    const cls = better === "lower" ? (cVal < gVal ? "down-good" : "up-bad") : (cVal > gVal ? "up" : "down-bad");
    return `<div class="bt-bench-row">
      <div class="bt-bench-metric"><b>${esc(name)}</b><small>${esc(unit)}</small></div>
      <div class="bt-bench-pair">
        ${barLine("global", gVal, max, "global", display(gVal))}
        ${barLine("crabbing", cVal, max, "crabbing", display(cVal))}
      </div>
      <div class="bt-bench-delta ${cls}">${esc(delta)}</div>
    </div>`;
  }

  function renderBtree() {
    const panel = $("viz-btree");
    if (!panel) return;
    const mode = btreeMode;
    const timeline = BTREE_TIMELINES[mode].map((row) => {
      const segs = row.segs.map((seg) => `<div class="bt-seg" style="left:${seg.s}%;width:${seg.e - seg.s}%"><span>${esc(seg.text)}</span></div>`).join("");
      return `<div class="bt-tl-row"><span class="bt-tl-name">${esc(row.name)}</span><div class="bt-tl-track">${segs}</div></div>`;
    }).join("");
    const note = mode === "global"
      ? "全局共享锁是正确性基线：读写都要先拿同一把树锁；读可以共享，但写会把其他写与读都串行化。"
      : "悲观 latch crabbing：沿着 root→internal→leaf 逐层加锁，先拿子页再放父页；当后续分裂不会向上传播时提前释放祖先。叶内还有快速路径。";
    const bench = `
      <div class="bt-bench">
        <div class="bt-bench-head">
          <b>同一次基准的真实数字</b>
          <span class="viz-chip">${esc(BTREE.workload)}</span>
        </div>
        ${benchRow("写吞吐", "ops/s", BTREE.global.write, BTREE.crabbing.write, fmtInt, BTREE.crabbing.write, `×${BTREE.writeSpeedup.toFixed(1)}`, "higher")}
        ${benchRow("写 p99", "延迟（越低越好）", BTREE.global.p99Ms, BTREE.crabbing.p99Ms, (v) => fmtMs(v), BTREE.global.p99Ms, `−${Math.abs(BTREE.p99ReductionPct).toFixed(1)}%`, "lower")}
        ${benchRow("总吞吐", "ops/s", BTREE.global.total, BTREE.crabbing.total, fmtInt, BTREE.crabbing.total, pct(BTREE.totalPct), "higher")}
        ${benchRow("读吞吐", "ops/s", BTREE.global.read, BTREE.crabbing.read, fmtInt, BTREE.global.read, pct(BTREE.readPct), "higher")}
        <p class="viz-note">来自 <code>showcase_btree.sh</code> 本次 1 轮实测（<code>write-heavy uniform</code>）；读吞吐下降、混合/热点负载也有回退，不能外推为“全场景加速”。完整 8 组基准见 <code>docs/B+树并发控制_LatchCrabbing实践.md</code>。</p>
      </div>`;
    panel.innerHTML = `
      <div class="viz-card">
        <div class="viz-topline">
          <div>
            <div class="card-label">B+ TREE CONCURRENCY · 逐层加锁</div>
            <h3 class="viz-title">同一棵 B+ 树：整树锁 vs latch crabbing</h3>
            <p class="viz-sub">左侧是机制示意（简化时间轴），右侧是 <code>showcase_btree.sh</code> 现场跑出的基准数字。不是 OLC。</p>
          </div>
          <div class="viz-controls">
            <button class="btn small ${mode === "global" ? "primary" : ""}" data-btree-mode="global">整树锁 kGlobalLock</button>
            <button class="btn small ${mode === "crabbing" ? "primary" : ""}" data-btree-mode="crabbing">逐层加锁 kCrabbing</button>
          </div>
        </div>
        <div class="viz-grid-2">
          <div>${renderBtreeDiagram(mode)}</div>
          <div class="bt-timeline-wrap">
            <div class="card-label">并发时间轴 · 简化示意</div>
            <div class="bt-timeline">${timeline}</div>
            <div class="bt-tl-legend"><span><i class="bt-swatch global"></i>整树锁</span><span><i class="bt-swatch crabbing"></i>逐层锁</span></div>
            <p class="viz-note">${esc(note)}</p>
          </div>
        </div>
        ${bench}
      </div>`;
  }

  /* ======================================================================
   * 3. Crash recovery
   * ==================================================================== */
  const RECOVERY_STAGES = ["Propose", "WAL append", "WAL fsync", "多数派 commit", "apply", "reply / ACK"];
  const RECOVERY_POINTS = [
    {
      id: "P-2", title: "Propose 后、WAL append 前", crashAfter: 0,
      durable: "无 WAL 记录", committed: "未提交", applied: "未 apply",
      recovery: ["内存日志回滚，不产生持久记录", "客户端可重试；不会假成功"],
      result: "没有记录，也没有半条记录。"
    },
    {
      id: "P-3", title: "WAL append 后、fsync 前（可能写一半）", crashAfter: 1,
      durable: "可能有 torn tail", committed: "未提交", applied: "未 apply",
      recovery: ["重启扫描并截断 torn tail", "不产生半条有效记录", "丢弃未提交尾，客户端可重试"],
      result: "旧记录完整；torn tail 被截断。"
    },
    {
      id: "P-4", title: "WAL fsync 后、commit 前", crashAfter: 2,
      durable: "本地 WAL 已持久", committed: "未提交（可能被新 leader 覆盖）", applied: "未 apply",
      recovery: ["恢复时读取本地 WAL", "未提交条目可被覆盖 / 重新协商", "与 P-3 等价覆盖（不是忽略）"],
      result: "fsync ≠ committed；不能把它当作已提交。"
    },
    {
      id: "P-6", title: "apply 后、reply 前", crashAfter: 4,
      durable: "WAL 持久 + 已提交", committed: "已提交", applied: "已 apply",
      recovery: ["重启保留已 apply 结果", "客户端重试由 request_id 去重"],
      result: "已提交写最终可见；不会重复执行。"
    },
    {
      id: "A-2", title: "apply 后、last_applied 前", crashAfter: 4,
      durable: "WAL 持久 + 已提交", committed: "已提交", applied: "可能已 apply，但 last_applied 未推进",
      recovery: ["重启后重新 apply 未确认的条目", "状态机按幂等 / 覆盖语义恢复", "不能跳过 apply，也不能提前报 ACK"],
      result: "恢复后 last_applied 继续追上 commit。"
    },
  ];
  let recPoint = "P-3";

  function renderRecovery() {
    const panel = $("viz-recovery");
    if (!panel) return;
    const p = RECOVERY_POINTS.find((x) => x.id === recPoint) || RECOVERY_POINTS[0];
    const stages = RECOVERY_STAGES.map((name, i) => {
      const state = i <= p.crashAfter ? "passed" : "future";
      return `<div class="rec-stage ${state} ${i === p.crashAfter ? "at-crash" : ""}"><span>${i + 1}</span><b>${esc(name)}</b></div>`;
    }).join("");
    const btns = RECOVERY_POINTS.map((x) =>
      `<button class="viz-chip-btn ${x.id === p.id ? "active" : ""}" data-rec="${x.id}">${x.id} · ${esc(x.title)}</button>`
    ).join("");
    const recList = p.recovery.map((x) => `<li>${esc(x)}</li>`).join("");
    panel.innerHTML = `
      <div class="viz-card">
        <div class="viz-topline">
          <div>
            <div class="card-label">CRASH RECOVERY · 崩溃发生在一笔写的哪一段</div>
            <h3 class="viz-title">崩溃不是“坏了”：看它在哪个边界被截断，重启后恢复什么</h3>
            <p class="viz-sub">代表点示意。完整 <b>28 + 6</b> 个崩溃点（25 真崩 + 3 等价覆盖 + M-1…M-6）在下方 03 / FAILURE MATRIX。</p>
          </div>
        </div>
        <div class="rec-points">${btns}</div>
        <div class="rec-timeline" aria-label="WAL 到 apply 的路径">
          ${stages}
        </div>
        <div class="viz-grid-2">
          <div class="rec-state-grid">
            <div class="rec-state ${p.durable.includes("无") ? "warn" : "ok"}"><span>WAL / 磁盘</span><b>${esc(p.durable)}</b></div>
            <div class="rec-state ${p.committed === "已提交" ? "ok" : "warn"}"><span>commit</span><b>${esc(p.committed)}</b></div>
            <div class="rec-state ${p.applied === "已 apply" ? "ok" : "warn"}"><span>applied</span><b>${esc(p.applied)}</b></div>
          </div>
          <div class="rec-recovery">
            <div class="card-label">重启后发生什么</div>
            <ul class="plain-list">${recList}</ul>
            <div class="rec-result"><b>结果：</b>${esc(p.result)}</div>
          </div>
        </div>
        <p class="viz-note">快照安装的独立边界：<code>I-3</code>（restore 后、install_base 前）崩溃会在重启时识别并 <b>FENCE</b>，不允许半安装；<code>I-4</code>（install_base 后、WAL reset 前）同样 FENCE。这就是 PITR / 恢复为什么需要明确的状态机。</p>
      </div>`;
  }

  /* ======================================================================
   * 4. Network chaos
   * ==================================================================== */
  const CHAOS = {
    healthy: {
      label: "healthy", tag: "基线",
      title: "三节点正常收敛",
      facts: [["seed", "1"], ["ops", "100 / 100"], ["retries", "0"], ["lincheck", "PASS"]],
      steps: [
        { title: "故障前：三节点、一个 leader", nodes: { 0: "follower", 1: "leader", 2: "follower" }, dead: [], cut: [],
          note: "3/3 节点 ready；node 1 是 leader；50 写 + 50 读全部成功，history 交给 lincheck 检查为 PASS。" },
      ],
    },
    "kill-leader": {
      label: "kill-leader", tag: "真实进程 + proxy",
      title: "kill -9 leader：真正换主，旧 leader 重启追平",
      facts: [["old → new leader", "1 → 0"], ["RTO", "509 ms"], ["重启到 ready", "53.2 ms"], ["ops", "100/100 · retries 1"], ["lincheck", "PASS"]],
      steps: [
        { title: "故障前：node 1 是 leader", nodes: { 0: "follower", 1: "leader", 2: "follower" }, dead: [], cut: [],
          note: "三节点稳定，leader=node1；proxies 处于 pass 模式。" },
        { title: "kill -9 node 1（旧 leader 下线）", nodes: { 0: "follower", 2: "follower" }, dead: [1], cut: [],
          note: "旧 leader 的进程被杀；客户端只观察到短暂重试，没有伪造成功。" },
        { title: "剩余多数派重新选主", nodes: { 0: "leader", 2: "follower" }, dead: [1], cut: [],
          note: "node0 成为新 leader：old_leader=1 → new_leader=0；RTO 约 509 ms，客户端重试 1 次。" },
        { title: "旧 leader 从盘重启并追平", nodes: { 0: "leader", 1: "follower", 2: "follower" }, dead: [], cut: [],
          note: "重启到 ready 约 53 ms，kill→收敛约 1.73 s；100/100 ops 成功，lincheck PASS。" },
      ],
    },
    "partition-follower": {
      label: "partition-follower", tag: "真实进程 + proxy",
      title: "隔离 follower：少数派冻结，多数派继续",
      facts: [["minority", "node 2"], ["majority", "[0, 1] · leader 1"], ["RTO", "26.9 ms"], ["ops", "100/100 · retries 0"], ["lincheck", "PASS"]],
      steps: [
        { title: "故障前：node 1 是 leader", nodes: { 0: "follower", 1: "leader", 2: "follower" }, dead: [], cut: [],
          note: "三节点稳定，leader=node1。" },
        { title: "切断 node 2 的四条方向链路", nodes: { 0: "follower", 1: "leader", 2: "isolated" }, dead: [], cut: ["0-2", "1-2"],
          note: "reset：0→2、1→2、2→0、2→1 四条方向链路被切断；node2 只看到自己。" },
        { title: "少数派冻结，多数派继续服务", nodes: { 0: "follower", 1: "leader", 2: "isolated" }, dead: [], cut: ["0-2", "1-2"],
          note: "node2 拿不到多数派，读写不会被确认；{0,1} 仍是多数派，leader=1 继续服务；RTO≈26.9 ms。" },
        { title: "恢复链路，node 2 追平", nodes: { 0: "follower", 1: "leader", 2: "follower" }, dead: [], cut: [],
          note: "愈合后三方收敛；100/100 ops 成功（retries=0）；lincheck 判定历史 PASS。" },
      ],
    },
  };
  let chaosScenario = "healthy";
  let chaosStep = 0;

  function chaosSvg(step) {
    const pos = { 0: [125, 84], 1: [515, 84], 2: [320, 220] };
    const edges = [["0", "1", "0-1"], ["0", "2", "0-2"], ["1", "2", "1-2"]];
    const dead = new Set(step.dead || []);
    const cut = new Set(step.cut || []);
    const edgeHtml = edges.map(([a, b, key]) => {
      const cls = dead.has(Number(a)) || dead.has(Number(b)) ? "down" : cut.has(key) ? "cut" : "up";
      const [x1, y1] = pos[a]; const [x2, y2] = pos[b];
      return `<line class="chaos-edge ${cls}" x1="${x1}" y1="${y1}" x2="${x2}" y2="${y2}"></line>`;
    }).join("");
    const nodeHtml = [0, 1, 2].map((id) => {
      const role = step.nodes[id] || (dead.has(id) ? "dead" : "follower");
      const [x, y] = pos[id];
      const label = role === "leader" ? "★ leader" : role === "isolated" ? "隔离" : role === "dead" ? "已 kill" : role === "follower" ? "follower" : role;
      return `<g class="chaos-node ${role}" transform="translate(${x},${y})">
        <circle r="36"></circle>
        <text class="chaos-id" text-anchor="middle" y="4">node ${id}</text>
        <text class="chaos-role" text-anchor="middle" y="58">${esc(label)}</text>
      </g>`;
    }).join("");
    return `<svg class="chaos-svg" viewBox="0 0 640 280" role="img" aria-label="三节点网络拓扑">
      <text x="320" y="24" text-anchor="middle" class="chaos-svg-title">proxy 级网络拓扑 · 任意链路可 reset</text>
      ${edgeHtml}${nodeHtml}
    </svg>`;
  }

  function renderChaos() {
    const panel = $("viz-chaos");
    if (!panel) return;
    const sc = CHAOS[chaosScenario];
    const st = sc.steps[chaosStep];
    const tabs = Object.entries(CHAOS).map(([id, x]) =>
      `<button class="btn small ${id === chaosScenario ? "primary" : ""}" data-chaos-scenario="${id}">${esc(x.label)}</button>`
    ).join("");
    const facts = sc.facts.map(([k, v]) => `<div><span>${esc(k)}</span><b>${esc(v)}</b></div>`).join("");
    panel.innerHTML = `
      <div class="viz-card">
        <div class="viz-topline">
          <div>
            <div class="card-label">NETWORK CHAOS · 非 root 用户态代理（真实进程）</div>
            <h3 class="viz-title">${esc(sc.title)}</h3>
            <p class="viz-sub">数据来自 <code>showcase_chaos.sh</code> 实测（seed=1，每场景 100 ops = 50 写 + 50 读）。不是 netns/tc 全矩阵。</p>
          </div>
          <div class="viz-controls">${tabs}</div>
        </div>
        <div class="viz-grid-2 chaos-layout">
          <div>${chaosSvg(st)}</div>
          <div class="chaos-side">
            <div class="chaos-facts">${facts}</div>
            <div class="chaos-step-nav">
              <button class="btn small" data-chaos-step="-1">← 上一幕</button>
              <span class="viz-counter">${chaosStep + 1} / ${sc.steps.length}</span>
              <button class="btn small" data-chaos-step="1">下一幕 →</button>
            </div>
            <h4 class="chaos-step-title">${esc(st.title)}</h4>
            <p class="viz-note">${esc(st.note)}</p>
            <div class="chaos-check"><span class="viz-chip ok">lincheck PASS</span><span class="viz-chip">history 100 ops</span><span class="viz-chip">proxy 级故障</span></div>
          </div>
        </div>
        <p class="viz-note">读法：节点为圆形；<span class="chaos-inline up">实线</span> 表示代理链路正常，<span class="chaos-inline cut">红色虚线</span> 表示被 reset / 隔离，<span class="chaos-inline down">灰色虚线</span> 表示节点下线。每一步都由 3 个真实 <code>replicationd</code> 进程 + proxy 驱动；右侧是本次 seed=1 的实测事实。</p>
      </div>`;
  }

  /* ======================================================================
   * Wiring
   * ==================================================================== */
  function switchViz(name) {
    document.querySelectorAll(".viz-tab").forEach((b) => b.classList.toggle("active", b.dataset.viz === name));
    document.querySelectorAll(".viz-panel").forEach((p) => p.classList.toggle("active", p.id === "viz-" + name));
    if (name !== "membership" && memPlaying) { stopMemPlay(); renderMembership(); }
  }

  function initVisuals() {
    const vms = $("viz-membership");
    if (!vms) return;
    const params = new URLSearchParams(window.location.search);
    const memParam = Number(params.get("mem"));
    if (Number.isInteger(memParam) && memParam >= 0 && memParam < MEMBERSHIP_STEPS.length) memStep = memParam;
    const btreeParam = params.get("btreemode");
    if (btreeParam === "global" || btreeParam === "crabbing") btreeMode = btreeParam;
    const recParam = params.get("rec");
    if (recParam && RECOVERY_POINTS.some((x) => x.id === recParam)) recPoint = recParam;
    const chaosParam = params.get("chaos");
    if (chaosParam && CHAOS[chaosParam]) {
      chaosScenario = chaosParam;
      const chaosStepParam = Number(params.get("chaosstep"));
      if (Number.isInteger(chaosStepParam) && chaosStepParam >= 0 && chaosStepParam < CHAOS[chaosScenario].steps.length) chaosStep = chaosStepParam;
    }
    renderMembership();
    renderBtree();
    renderRecovery();
    renderChaos();

    document.querySelectorAll(".viz-tab").forEach((b) => b.addEventListener("click", () => switchViz(b.dataset.viz)));
    const initialViz = params.get("viz");
    if (initialViz && ["membership", "btree", "recovery", "chaos"].includes(initialViz)) switchViz(initialViz);
    if (params.get("scroll") === "visuals") {
      requestAnimationFrame(() => document.getElementById("visuals").scrollIntoView({ block: "start", behavior: "instant" }));
    }

    vms.addEventListener("click", (ev) => {
      const tab = ev.target.closest("[data-mem-tab]");
      if (tab) { stopMemPlay(); setMemStep(Number(tab.dataset.memTab)); return; }
      const stepBtn = ev.target.closest("[data-mem-step]");
      if (stepBtn) { stopMemPlay(); setMemStep(memStep + Number(stepBtn.dataset.memStep)); return; }
      if (ev.target.closest("[data-mem-play]")) { toggleMemPlay(); return; }
    });

    const bt = $("viz-btree");
    bt.addEventListener("click", (ev) => {
      const b = ev.target.closest("[data-btree-mode]");
      if (b) { btreeMode = b.dataset.btreeMode; renderBtree(); }
    });

    const rec = $("viz-recovery");
    rec.addEventListener("click", (ev) => {
      const b = ev.target.closest("[data-rec]");
      if (b) { recPoint = b.dataset.rec; renderRecovery(); }
    });

    const chaos = $("viz-chaos");
    chaos.addEventListener("click", (ev) => {
      const scBtn = ev.target.closest("[data-chaos-scenario]");
      if (scBtn) { chaosScenario = scBtn.dataset.chaosScenario; chaosStep = 0; renderChaos(); return; }
      const stBtn = ev.target.closest("[data-chaos-step]");
      if (stBtn) {
        const sc = CHAOS[chaosScenario];
        chaosStep = Math.max(0, Math.min(sc.steps.length - 1, chaosStep + Number(stBtn.dataset.chaosStep)));
        renderChaos();
      }
    });
  }

  document.addEventListener("DOMContentLoaded", initVisuals);
})();
