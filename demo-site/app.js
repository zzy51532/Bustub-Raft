const flowSteps = [
  ["Client", "生成 SqlRequest：sql / client_id / txn_id / read_policy"],
  ["TcpTransport", "wire v3 帧：magic + length + MsgType + body；必要时先做协议版本协商"],
  ["ReplicaServer", "HandleSql：只做 Facade 分发，不解析 SQL"],
  ["SqlReplicaService", "识别 BEGIN / DML / COMMIT / ABORT，处理 session 与事务状态"],
  ["SqlCommand", "编码为 v3 命令：client_id / request_id / txn_id / txn_op"],
  ["RaftNode::Propose", "log_append_latch_ 内：log.Append + WalWriter.Append"],
  ["WAL", "WALR 记录 + WLS1 段；fsync 后等待多数派 ACK"],
  ["StateMachineHost", "commit 后 ApplyCommitted：apply batch 串行执行"],
  ["BusTub", "StorageEngine ExecuteSql：catalog / B+tree / MVCC；返回 SqlReply"]
];

const crashGroups = [
  {
    key: "P", label: "P · Propose 写路径", items: [
      ["P-1", "Propose 前", "无记录，客户端可重试", "真崩"],
      ["P-2", "WAL append 前", "内存日志可回滚", "真崩"],
      ["P-3", "WAL append 后", "torn tail 截断，不产生半条有效记录", "真崩"],
      ["P-4", "WAL fsync 后", "未提交可被覆盖；与 P-3 等价覆盖", "等价"],
      ["P-5", "多数派后、commit 前", "新 leader 必须提交；与 P-3 等价覆盖", "等价"],
      ["P-6", "apply 后", "客户端重试，request_id 去重", "真崩"]
    ]
  },
  {
    key: "F", label: "F · follower 入站", items: [
      ["F-1", "AppendEntries 前", "无变化", "真崩"],
      ["F-2", "内存日志写入后", "失败回滚内存日志", "真崩"],
      ["F-3", "WAL 写一半", "截断 torn tail", "真崩"],
      ["F-4", "WAL fsync 后", "ACK 丢失可重发，幂等", "真崩"],
      ["F-5", "同 term 降级后", "leader 重新告知 commit 后才可见；等价覆盖", "等价"],
      ["F-6", "apply 后", "重放幂等", "真崩"]
    ]
  },
  {
    key: "S", label: "S · 快照生成", items: [
      ["S-1", "序列化中", "临时文件清理，旧快照仍可用", "真崩"],
      ["S-2", "MANIFEST 前", "不发布新快照", "真崩"],
      ["S-3", "rename 前", "不发布，旧代保留", "真崩"],
      ["S-4", "发布后、WAL 回收前", "以新快照恢复", "真崩"],
      ["S-5", "旧代清理中", "至少保留一代可恢复", "真崩"]
    ]
  },
  {
    key: "I", label: "I · 快照安装", items: [
      ["I-1", ".part 写一半", "丢弃 stage", "真崩"],
      ["I-2", "restore 前", "不改变 base", "真崩"],
      ["I-3", "restore 后、install_base 前", "FENCE，不允许半安装", "真崩"],
      ["I-4", "install_base 后、WAL reset 前", "重启识别并 FENCE", "真崩"],
      ["I-5", "WAL reset 失败", "FENCE，不推进 base", "真崩"],
      ["I-6", "重装幂等", "重复安装不改变结果", "真崩"],
      ["I-7", "安装后重启", "从快照 base 恢复", "真崩"]
    ]
  },
  {
    key: "A", label: "A · apply / ACK", items: [
      ["A-1", "apply 中", "不推进 last_applied", "真崩"],
      ["A-2", "apply 后、last_applied 前", "恢复后重新 apply", "真崩"],
      ["A-3", "reply 前", "客户端重试，request_id 去重", "真崩"],
      ["A-4", "ACK 后", "已提交写必须可见", "真崩"]
    ]
  },
  {
    key: "M", label: "M · 成员变更（M-1…M-6，独立扩展）", items: [
      ["M-1", "配置 WAL append 前", "旧 simple 完整；重试 add-learner 成功", "真崩"],
      ["M-2", "follower 配置 fsync 后、reply 前", "重启自动推进到 5-voter simple", "真崩"],
      ["M-3", "leader joint 已提交、C_new 构造前", "重启自动补 C_new 并提交", "真崩"],
      ["M-4", "leader C_new 已追加、未提交", "重启安全提交/覆盖，最终 5-voter simple", "真崩"],
      ["M-5", "快照 CONFIG 发布后、install_base 前", "从 CONFIG+state 恢复，无半配置", "真崩"],
      ["M-6", "C_new 已提交、退位前", "重启保持 retired；新配置选主可写", "真崩"]
    ]
  }
];

const failures = {
  follower: "3 节点挂 1 个 follower：多数派仍可用，写入继续；leader 的 match_index 不前进该 peer，但不阻塞提交。",
  leader: "leader 被 kill：剩余多数派重选，term + 1；旧 leader 回来会被高 term 降级。",
  wal: "WAL 写入失败：Propose 不 ACK，内存日志回滚，match/next 不推进；不产生假成功。",
  snapshot: "快照 state.bin CRC 损坏：恢复时回退上一代；两代都坏则 FENCE，拒绝启动。",
  install: "安装后 WAL reset 失败：状态机已 restore 但 base 未推进，节点 FENCE，禁止继续服务。"
};

function el(id) { return document.getElementById(id); }

/* ---------- flow demo ---------- */
let running = false;
async function runFlow() {
  if (running) return;
  running = true;
  const btn = el("run-demo");
  btn.disabled = true;
  btn.textContent = "运行中…";
  document.querySelectorAll(".node").forEach(n => n.classList.remove("active", "done"));
  el("flow-log").textContent = "$ run data-path demo\n";
  el("hero-state").textContent = "数据流运行中";

  for (let i = 0; i < flowSteps.length; i++) {
    const node = document.querySelector(`.node[data-step="${i}"]`);
    if (node) {
      document.querySelectorAll(".node.active").forEach(n => {
        n.classList.remove("active");
        n.classList.add("done");
      });
      node.classList.add("active");
    }
    el("flow-log").textContent += `[${String(i + 1).padStart(2, "0")}] ${flowSteps[i][0]}\n     ${flowSteps[i][1]}\n`;
    el("flow-log").scrollTop = el("flow-log").scrollHeight;
    await new Promise(r => setTimeout(r, 520));
  }
  document.querySelectorAll(".node.active").forEach(n => {
    n.classList.remove("active");
    n.classList.add("done");
  });
  el("flow-log").textContent += "\n[OK] 主链路完成：SQL → Raft → WAL → commit → apply → BusTub\n[OK] ACK 条件：WAL fsync + 多数派 + commit + apply\n";
  el("hero-state").textContent = "主链路 PASS";
  btn.disabled = false;
  btn.textContent = "↻ 再运行一次";
  running = false;
}

/* ---------- metrics modal ---------- */
function initMetrics() {
  const modal = el("modal");
  document.querySelectorAll(".metric").forEach(card => {
    card.addEventListener("click", () => {
      el("modal-title").textContent = card.dataset.title;
      el("modal-detail").textContent = card.dataset.detail;
      modal.showModal();
    });
  });
  el("modal-close").addEventListener("click", () => modal.close());
  modal.addEventListener("click", e => {
    if (e.target === modal) modal.close();
  });
}

/* ---------- crash matrix ---------- */
function initCrash() {
  const wrap = el("crash-groups");
  crashGroups.forEach(group => {
    const g = document.createElement("div");
    g.className = "crash-group";
    g.innerHTML = `<h4>${group.label}</h4>`;
    const points = document.createElement("div");
    points.className = "crash-points";
    group.items.forEach(([id, title, expect, kind]) => {
      const b = document.createElement("button");
      b.className = "crash-point" + (kind === "等价" ? " eq" : "");
      b.textContent = id;
      b.title = `${title}：${expect}`;
      b.addEventListener("click", () => {
        document.querySelectorAll(".crash-point.active").forEach(x => x.classList.remove("active"));
        b.classList.add("active");
        el("crash-detail").innerHTML = `
          <div class="card-label">CRASH POINT · ${group.key}</div>
          <h3>${id} · ${title}</h3>
          <p>${expect}</p>
          <p><b>覆盖类型：</b>${kind === "等价" ? "等价覆盖（相邻边界可真崩）" : "fork + _exit(9) 真崩"}</p>
        `;
      });
      points.appendChild(b);
    });
    g.appendChild(points);
    wrap.appendChild(g);
  });
}

/* ---------- PITR ---------- */
function initPitr() {
  const range = el("pitr-range");
  const update = () => {
    const target = Number(range.value);
    const replay = Math.max(0, target - 12);
    const trimmed = Math.max(0, 17 - target);
    const visible = 10 + replay;
    el("pitr-target").textContent = target;
    el("pitr-replayed").textContent = replay;
    el("pitr-trimmed").textContent = trimmed;
    el("pitr-visible").textContent = `${visible} 行`;
    el("pitr-replay").textContent = replay === 0 ? "replay 0" : `replay 13–${target}`;
    el("pitr-trim").textContent = trimmed === 0 ? "trim 0" : `trim ${target + 1}–17`;
    el("pitr-replay").style.flex = String(replay + 0.4);
    el("pitr-trim").style.flex = String(trimmed + 0.4);
  };
  range.addEventListener("input", update);
  update();
}

/* ---------- failure semantics ---------- */
function initFailures() {
  document.querySelectorAll(".failure").forEach(btn => {
    btn.addEventListener("click", () => {
      document.querySelectorAll(".failure.active").forEach(x => x.classList.remove("active"));
      btn.classList.add("active");
      el("failure-result").innerHTML = `
        <span class="card-label">预期语义 · ${btn.textContent}</span>
        <p>${failures[btn.dataset.fault]}</p>
      `;
    });
  });
}

document.addEventListener("DOMContentLoaded", () => {
  el("run-demo").addEventListener("click", runFlow);
  initMetrics();
  initCrash();
  initPitr();
  initFailures();
});
