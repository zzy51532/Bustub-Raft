#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""T16 / S6：RaftCore 解散 + ReplicaServer friend / 私有转发删除 + 历史注释清理。

用法：python3 apply_s6.py <root>
      <root> 下应为 R6_before（S5e 完成树）的 4 个文件：
        src/include/replication/raft_node.h
        src/replication/raft_node.cpp
        src/include/replication/tcp_transport.h
        src/replication/tcp_transport.cpp

原则：
  - 断言式替换：每个 old 串必须恰好命中声明次数，否则拒绝写文件（避免半改状态）；
  - S6 只做“字段归属 / friend / 死转发 / 注释”四类机械改动，不移动任何方法体、
    不改临界区、不改 wire / disk / CMake / snapshot_service；
  - 完成后全文不含 RaftCore / core_ / raft_core_ / friend class ReplicaServer。
"""
import sys
from pathlib import Path

SRC = Path(sys.argv[1]).resolve() / "src"
FILES = {
    "raft_node_h": SRC / "include/replication/raft_node.h",
    "raft_node_cpp": SRC / "replication/raft_node.cpp",
    "tcp_h": SRC / "include/replication/tcp_transport.h",
    "tcp_cpp": SRC / "replication/tcp_transport.cpp",
}


def read_utf8(p):
    """按原样读（不转换换行符）：本仓源码统一 LF，避免 Windows 下被写成 CRLF。"""
    with open(p, "r", encoding="utf-8", newline="") as f:
        return f.read()


def write_utf8(p, text):
    with open(p, "w", encoding="utf-8", newline="") as f:
        f.write(text)


ORIG = {k: read_utf8(v) for k, v in FILES.items()}
TEXT = dict(ORIG)


def rep(key, old, new, count=1):
    """恰好命中 count 次的字面替换。"""
    t = TEXT[key]
    n = t.count(old)
    assert n == count, f"[{key}] 期望命中 {count} 次，实际 {n} 次：{old[:100]!r}"
    TEXT[key] = t.replace(old, new)


def replace_span(key, start_marker, end_marker, new):
    """把 [start_marker, end_marker) 之间的文本整体替换为 new。"""
    t = TEXT[key]
    i = t.index(start_marker)
    j = t.index(end_marker, i + len(start_marker))
    assert i < j, f"[{key}] span 顺序错误：{start_marker[:60]!r} / {end_marker[:60]!r}"
    TEXT[key] = t[:i] + new + t[j:]


def delete_span(key, start_marker, end_marker):
    """删除 [start_marker, end_marker) 之间的文本。"""
    replace_span(key, start_marker, end_marker, "")


# =========================================================================
# 0. raft_node.h：抽出 struct RaftCore 的字段体，删除结构定义
# =========================================================================
h = TEXT["raft_node_h"]
lines = h.split("\n")
i_struct = lines.index("struct RaftCore {")
i_doc = i_struct - 1
while lines[i_doc] != "/**":
    i_doc -= 1
    assert i_doc > 0
i_end = i_struct + 1
while lines[i_end] != "};":
    i_end += 1
fields = "\n".join(lines[i_struct + 1 : i_end])
# 字段内部两处历史注释：不再提聚合结构（在迁入 RaftNode 前先改写）
fields = fields.replace(
    "S4a 自 ReplicaServer 原样搬入；S4b 随 RaftCore 原样迁到 raft_node.h",
    "S4a 自 ReplicaServer 原样搬入；S6 起直接是 RaftNode 成员",
)
fields = fields.replace(
    "RaftCore 常驻，地址稳定",
    "RaftNode 常驻，地址稳定",
)
assert "LogStore log_;" in fields
assert "Counter appends_total_;" in fields
assert "std::thread raft_thread_;" in fields
assert "core_." not in fields
assert "RaftCore" not in fields
assert lines[i_end + 1] == ""
del lines[i_doc : i_end + 2]
TEXT["raft_node_h"] = "\n".join(lines)

# =========================================================================
# 1. raft_node.h：RaftMetricRefs doc / 类 doc / 构造 doc / 装配注释
# =========================================================================
rep(
    "raft_node_h",
    " * RaftCore 常驻 RaftNode（不重建），这些 Counter / Histogram 的地址稳定；ReplicaServer::SetMetrics\n"
    " * 与构造期的 SnapshotMetrics 直接用这里的指针注册，注册的仍是原来 `&raft_core_.xxx_` 的同一对象。",
    " * Raft 指标对象常驻 RaftNode（不重建），这些 Counter / Histogram 的地址稳定；ReplicaServer::SetMetrics\n"
    " * 与构造期的 SnapshotMetrics 直接用这里的指针注册，注册的仍是原来 `&xxx_` 的同一对象。",
)

replace_span(
    "raft_node_h",
    "/**\n * RaftNode：Raft 状态的所有者 + 纯算法内核。",
    "\nclass RaftNode {",
    """/**
 * RaftNode：Raft 状态的所有者 + 纯算法内核。
 *
 * S4b 起本类拥有全部 Raft 状态 / 唯一 Raft 锁 / Raft 指标对象；S6 删除过渡聚合结构后，这些
 * 字段直接是本类的私有成员（latch_ 是唯一保护 RaftState 的锁，全仓只有一份，doc15 C15-1）。
 * ReplicaServer 以 `RaftNode raft_node_;` 持有本类，只经本类的访问器 / 命令访问同一份内存与
 * 同一把 mutex——不存在第二份状态、第二把 Raft 锁。
 *
 * 本阶段进度：S4b 完成状态/锁/指标所有权迁移，S5a 完成观测/配置/lease 方法体迁移，
 * S5b 完成持久化 / commit / apply / 日志 GC / v1 快照安装 / 启动恢复方法体迁移，
 * S5c 完成 follower 入站（Vote / AppendEntries / StepDown·BecomeFollower 降级收口）方法体迁移，
 * S5d 完成 leader 循环与客户端路径（RaftLoop / StartElection / ReplicateOnce / Propose / Query）
 * 以及 Raft 线程启停（StartRaft / StopRaft）方法体迁移（线程对象 raft_thread_ 归本类）；
 * S5e 删除 ReplicaServer 的引用别名，Facade 访问全部收敛为本类的访问器 / 命令；
 * S6 把过渡聚合结构的字段直接并入本类，并删除 ReplicaServer 的 friend 与私有转发声明。
 * 纯函数（MajorityIndex / AdvanceCommitIndex / ResetElectionDeadline）不依赖成员状态，可独立单测。
 *
 * 装配方式：
 *   - 默认构造：RaftNode 拥有日志 log_；ReplicaServer 用这一种；
 *   - `RaftNode(LogStore &, RaftDeps)`：日志由调用方借用（S2 单测 / 显式装配），
 *     其余 Raft 状态仍是本类直接成员。
 *
 * 线程 / 锁约定：
 *   - 本类除 atomic 外的 Raft 字段由 latch_ 保护；S5d 之后 leader 循环 / 客户端路径 /
 *     follower 入站的获取点都在本类方法里，S5e 之后 Facade 也只在装配 / SQL / 指标路径经
 *     访问器 / 命令进入同一把锁；ReplicaServer 只剩装配、网络与公有方法转发；
 *   - 持有该锁时禁止任何 RPC、WAL fsync、StateMachineHost 调用与文件 IO。
 */""",
)

rep(
    "raft_node_h",
    "  /** 默认构造：RaftNode 拥有 RaftCore（含日志 core_.log_ 与唯一 Raft 锁 core_.latch_）。 */",
    "  /** 默认构造：RaftNode 拥有日志 log_、全部 Raft 状态与唯一 Raft 锁 latch_。 */",
)
rep(
    "raft_node_h",
    "   * 其余 Raft 状态仍在 RaftNode 自己的 core_ 里。",
    "   * 其余 Raft 状态仍是本类的直接成员。",
)
rep(
    "raft_node_h",
    "  //   - 配置 setter 只做\"启动前装配\"语义：取 core_.latch_ 写 core_ 字段，不做 RPC /",
    "  //   - 配置 setter 只做\"启动前装配\"语义：取 latch_ 写 Raft 字段，不做 RPC /",
)
rep(
    "raft_node_h",
    "  //   - 状态访问前缀 raft_core_ → core_；ReplicaServer 成员依赖 → deps_ 里借来的指针；",
    "  //   - 状态访问 = 本类直接成员（S6 起不再有引用别名）；ReplicaServer 成员依赖 → deps_ 里借来的指针；",
)

# =========================================================================
# 2. raft_node.h：S5e 访问器段头 / 访问器注释 / *Locked 注释 / friend
# =========================================================================
replace_span(
    "raft_node_h",
    "  // ===== S5e：Facade 去别名后的访问器 / 命令（不移动方法体，只封装原有临界区）=====",
    "  /** 唯一 Raft 锁借用访问器",
    """  // ===== S5e：Facade 去别名后的访问器 / 命令（不移动方法体，只封装原有临界区）=====
  //
  // 背景：S4b–S5d 期间 ReplicaServer 用引用别名直接读写本类的 Raft 状态；S5e 删除该别名，
  // S6 把过渡聚合结构的字段直接并入本类后，Facade 只允许经下列方法触达同一份状态 / 同一把锁。
  // 所有方法都是原内联代码的等价封装：访问器自取 latch_（临界区范围与原实现一致，调用方不得
  // 持锁），命令自取对应锁并完成一次状态变更；带 *Locked 后缀的命令要求调用方已持
  // Latch() / ApplyLatch()。禁止借这些方法改写锁序、合并临界区，或绕过命令直接访问 Raft 字段。

""",
)
rep(
    "raft_node_h",
    "  /** 唯一 Raft 锁借用访问器（原 raft_core_.latch_ 的临界区）。 */",
    "  /** 唯一 Raft 锁借用访问器（本类 latch_ 的临界区）。 */",
)
rep(
    "raft_node_h",
    "  /** apply_latch_ 借用访问器（原 raft_core_.apply_latch_ 的临界区；分块安装全程持锁）。 */",
    "  /** apply_latch_ 借用访问器（本类 apply_latch_ 的临界区；分块安装全程持锁）。 */",
)
rep(
    "raft_node_h",
    "  /** 落盘失败次数（原 `raft_core_.persist_errors_.load()`；原子 load，不加锁）。 */",
    "  /** 落盘失败次数（原 `persist_errors_.load()`；原子 load，不加锁）。 */",
)
rep(
    "raft_node_h",
    "  /** WAL 已回收到下标（原 `raft_core_.wal_base_index_.load()`；原子 load，不加锁）。 */",
    "  /** WAL 已回收到下标（原 `wal_base_index_.load()`；原子 load，不加锁）。 */",
)
rep(
    "raft_node_h",
    "  /** lease 读次数（原 `raft_core_.lease_reads_total_.Value()`；原子 load，不加锁）。 */",
    "  /** lease 读次数（原 `lease_reads_total_.Value()`；原子 load，不加锁）。 */",
)
rep(
    "raft_node_h",
    "  /** ReadIndex 回退次数（原 `raft_core_.readindex_fallbacks_total_.Value()`；不加锁）。 */",
    "  /** ReadIndex 回退次数（原 `readindex_fallbacks_total_.Value()`；不加锁）。 */",
)
rep(
    "raft_node_h",
    "  /** 出站 transport（装配期读取；与原 raft_core_.transport_ 读取一样不加锁）。 */",
    "  /** 出站 transport（装配期读取；与直接读取 transport_ 一样不加锁）。 */",
)

replace_span(
    "raft_node_h",
    " private:\n  /**\n   * S5e：ReplicaServer 仍通过一行转发调用本类的 private 方法",
    "  /** lease 失效（调用方必须持有",
    """ private:
  // S6：ReplicaServer 的 friend 已删除；Facade 只允许经上面的访问器 / 命令触达 Raft 状态。
  // S5b–S5d 的私有转发声明（RaftLoop / StartElection / ReplicateOnce / *Locked 等）已随之删除，
  // 这些 private 方法只由本类内部调用。

""",
)
rep(
    "raft_node_h",
    "  /** 重算选举 deadline（原 ReplicaServer::ResetElectionDeadlineLocked；S3 纯函数 + 写回 core_）。 */",
    "  /** 重算选举 deadline（原 ReplicaServer::ResetElectionDeadlineLocked；S3 纯函数 + 写回 latch_ 保护的状态）。 */",
)
rep(
    "raft_node_h",
    "  /** 多数派已复制到的最大下标（原 ReplicaServer::MajorityIndexLocked；S3 纯函数 + core_ 状态）。 */",
    "  /** 多数派已复制到的最大下标（原 ReplicaServer::MajorityIndexLocked；S3 纯函数 + latch_ 保护的状态）。 */",
)

# =========================================================================
# 3. raft_node.h：tail 处 RaftCore core_ 声明 → 字段直接成为 RaftNode 成员
# =========================================================================
fields_header = """  // ===== S6：Raft 状态 / 锁 / 指标字段（过渡聚合结构解散后直接归本类）=====
  //
  // S4a/S4b 用过渡聚合结构承载 Raft 状态 / 唯一 Raft 锁 / Raft 指标对象，S5e 删除 ReplicaServer
  // 的引用别名，S6 删除该聚合结构：以下字段直接是本类的私有成员，字段名 / 类型 / 初值与迁移前
  // ReplicaServer 成员完全一致，替换完整性由编译器验证。
  //
  // 单锁不变量（doc15 C15-1）：
  //   - 全仓只有一把保护 RaftState 的锁：本类的 latch_，它就是原来的 ReplicaServer::latch_
  //     （同一个 mutex 对象，不存在"新锁 + 旧锁"并存窗口）；
  //   - apply_latch_ / apply_mutex_ / log_append_latch_ 的分工与偏序见 tcp_transport.h 顶部
  //     C15-2；字段名与搬迁前 ReplicaServer 成员完全一致。
  //
  // 不进入本类：网络、装配、SQL、生命周期字段仍留在 ReplicaServer；S5d 起 raft_thread_ 的
  // 创建 / join 也由本类的 StartRaft/StopRaft 负责（线程对象始终在本类里，线程所有权不外移）。
  //
  // 注意：以下字段的声明顺序保持原聚合结构内的顺序（S6 只改归属，不改语义）。
"""
rep(
    "raft_node_h",
    "  /** 本节点唯一的 RaftCore：Raft 状态 + 唯一 Raft 锁 + Raft 指标对象。 */\n  RaftCore core_;",
    fields_header + fields,
)
rep(
    "raft_node_h",
    "  /** LogStore 绑定：默认 = &core_.log_（拥有）；借用构造 = 外部日志（不拥有）。 */\n"
    "  LogStore *log_{nullptr};",
    "  /** LogStore 绑定：默认 = &log_（本类拥有）；借用构造 = 外部日志（不拥有）。 */\n"
    "  LogStore *bound_log_{nullptr};",
)

# =========================================================================
# 4. raft_node.cpp：构造 / Log() / 历史注释
# =========================================================================
rep(
    "raft_node_cpp",
    "/** S4b：默认构造，RaftNode 拥有 RaftCore（含 core_.log_）。 */\n"
    "RaftNode::RaftNode() : log_(&core_.log_) {}",
    "/** 默认构造：RaftNode 拥有日志 log_、全部 Raft 状态与唯一 Raft 锁 latch_。 */\n"
    "RaftNode::RaftNode() : bound_log_(&log_) {}",
)
rep(
    "raft_node_cpp",
    "/** S4b：借用外部日志（S2 单测 / 显式装配）；其余 Raft 状态仍在 core_ 里。 */\n"
    "RaftNode::RaftNode(LogStore &log, RaftDeps deps) : log_(&log), deps_(deps) {}",
    "/** S4b：借用外部日志（S2 单测 / 显式装配）；其余 Raft 状态仍是本类直接成员。 */\n"
    "RaftNode::RaftNode(LogStore &log, RaftDeps deps) : bound_log_(&log), deps_(deps) {}",
)
rep(
    "raft_node_cpp",
    "auto RaftNode::Log() -> LogStore & { return *log_; }",
    "auto RaftNode::Log() -> LogStore & { return *bound_log_; }",
)
rep(
    "raft_node_cpp",
    "auto RaftNode::Log() const -> const LogStore & { return *log_; }",
    "auto RaftNode::Log() const -> const LogStore & { return *bound_log_; }",
)
rep(
    "raft_node_cpp",
    "只把状态前缀 raft_core_ 换成 core_、ReplicaServer 成员依赖换成 deps_ 借来的指针）",
    "只把状态前缀换成 RaftNode 直接成员、ReplicaServer 成员依赖换成 deps_ 借来的指针）",
    count=2,
)
rep(
    "raft_node_cpp",
    "// 错误路径 / 时序常量逐字保留，只把状态前缀 raft_core_ 换成 core_、ReplicaServer\n"
    "// 成员依赖换成 deps_ 借来的指针 / 钩子；Raft 线程对象仍由本类拥有）",
    "// 错误路径 / 时序常量逐字保留，只把状态前缀换成 RaftNode 直接成员、ReplicaServer\n"
    "// 成员依赖换成 deps_ 借来的指针 / 钩子；Raft 线程对象仍由本类拥有）",
)
rep(
    "raft_node_cpp",
    "// （ReplicaServer 删除 `RaftCore &raft_core_` 后，原先直接读写 core_ 的内联代码与快照回调\n"
    "//   收敛到本段；每个方法都是原临界区的等价封装，不引入新锁、不改变临界区范围）",
    "// （ReplicaServer 删除引用别名、S6 解散过渡聚合结构后，原先直接读写 Raft 状态的内联代码与\n"
    "//   快照回调收敛到本段；每个方法都是原临界区的等价封装，不引入新锁、不改变临界区范围）",
)
rep(
    "raft_node_cpp",
    "  // RaftCore 常驻，指标对象地址稳定；与迁移前 `&raft_core_.xxx_` 注册的是同一对象、同一地址。",
    "  // Raft 指标对象常驻 RaftNode，地址稳定；与迁移前 `&xxx_` 注册的是同一对象、同一地址。",
)

# =========================================================================
# 5. tcp_transport.h：删除死转发声明 + 注释更新
# =========================================================================
delete_span(
    "tcp_h",
    "  /**\n   * 把 `core_.last_applied_+1 .. core_.commit_index_` 交给状态机（调用方不持 core_.latch_）。",
    "  /** leader 侧：把本地最新快照分块发给某个 follower",
)
delete_span(
    "tcp_h",
    "  /**\n   * R-INV-04：所有\"没有更高 term\"的降级收口（调用方必须持有 core_.latch_）。",
    "  // ---- B6/T05：生命周期状态机（契约见文件头 C15-6）----",
)
delete_span(
    "tcp_h",
    "  // S5d：以下三个 leader 循环方法体已迁到 RaftNode（ReplicaServer 为 friend，保留私有一行转发，",
    "};\n\n/** Client side: sends AppendEntries to remote replicas over TCP. */",
)
# 收尾：删掉私有段末尾多出的空行（成员声明与 `};` 之间不留空行）
rep("tcp_h", "  Histogram snapshot_send_latency_;\n\n};", "  Histogram snapshot_send_latency_;\n};")

replace_span(
    "tcp_h",
    "// 本文件仍把网络服务（socket/accept/worker）与 Facade 装配放在 ReplicaServer 里；",
    "// ── C15-1 唯一 Raft 锁对象",
    """// 本文件仍把网络服务（socket/accept/worker）与 Facade 装配放在 ReplicaServer 里；S4a/S4b 已把
// Raft 状态 / 唯一 Raft 锁 / Raft 指标对象搬进 RaftNode，S5d 又把 leader 循环 / 客户端路径的
// 方法体与 Raft 线程启停迁进 RaftNode（线程对象 raft_thread_ 归 RaftNode 所有），S5e 删除
// ReplicaServer 的引用别名（Facade 只经 RaftNode 的访问器 / 命令触达同一份状态与锁），S6 解散
// 过渡聚合结构、字段直接归 RaftNode 并删除 friend / 私有转发声明。
// 下面几条契约在后续搬运时仍必须逐条保持（doc15 §7）。
//
// 记号：下文直接出现的 Raft 字段名（latch_ / apply_latch_ / log_append_latch_ / apply_mutex_ /
// raft_thread_ / raft_state_ / transport_ 等）均指 RaftNode 的私有字段（同一份状态 / 同一把
// mutex；ReplicaServer 侧统一经 RaftNode::Latch() / 各访问器与命令借用）。
//
""",
)
rep(
    "tcp_h",
    "// 迁移动作：S4a/S4b 只做字段/所有权的机械搬迁（不得合并相邻临界区、不得改常量）；\n"
    "// 方法体迁移在 S5（S5a–S5d 已完成方法体 + 一行转发）；S5e 已删除引用别名（Facade 剩余 core_ 访问\n"
    "// 全部收敛为 RaftNode 访问器 / 命令）；S6 再做 Facade 定型（删私有转发声明、加 Raft() 访问器）。",
    "// 迁移动作：S4a/S4b 只做字段/所有权的机械搬迁（不得合并相邻临界区、不得改常量）；\n"
    "// 方法体迁移在 S5（S5a–S5d 已完成方法体 + 一行转发）；S5e 已删除引用别名（Facade 访问全部\n"
    "// 收敛为 RaftNode 访问器 / 命令）；S6 解散过渡聚合结构并删除 friend / 私有转发声明\n"
    "//（61 个公有方法保持签名与行为兼容）。",
)
rep(
    "tcp_h",
    "  // S5a：方法体已迁到 RaftNode（心跳/选举超时是 core_ 字段的配置 setter），这里只做转发。",
    "  // S5a：方法体已迁到 RaftNode（心跳/选举超时是 RaftNode 字段的配置 setter），这里只做转发。",
)
replace_span(
    "tcp_h",
    "  /**\n   * S4b 所有权迁移：RaftCore（Raft 状态 + 唯一 Raft 锁 + Raft 指标对象）的唯一实例在",
    "  RaftNode raft_node_;",
    """  /**
   * S4b 所有权迁移：全部 Raft 状态 / 唯一 Raft 锁 / Raft 指标对象的唯一实例在 RaftNode。
   * S4b–S5d 期间本类用引用别名保持原访问面；S5e 删除该别名（doc12 §4-R1），S6 解散过渡聚合
   * 结构：本类只经 RaftNode 的访问器 / 命令访问同一份内存、同一把 mutex（doc15 C15-1），不存在
   * 第二份状态或第二把 Raft 锁；RaftNode 常驻不重建（指标注册保存的是 Raft 字段的地址）。
   * 本类只保留生命周期 / 网络 / SQL / 装配方法体与公有方法转发。
   */
""",
)

# =========================================================================
# 6. tcp_transport.cpp：删除死转发定义 + 注释更新
# =========================================================================
delete_span(
    "tcp_cpp",
    "// S5b：apply 驱动方法体已迁到 RaftNode（apply_mutex_ 串行化与\"锁内取区间 -> 锁外 ApplyBatch ->",
    "void ReplicaServer::SetSnapshotStore(SnapshotStore *snapshot_store) {",
)
replace_span(
    "tcp_cpp",
    "// S5b：三个 *Locked 辅助方法体已迁到 RaftNode（S3 纯函数 + core_ 状态写回），",
    "auto ReplicaServer::Propose(const std::string &payload, lsn_t lsn) -> ProposeReply {",
    """// S6：S5b/S5d 的私有转发已删除（RaftLoop / StartElection / ReplicateOnce /
// ResetElectionDeadlineLocked / MajorityIndexLocked / AdvanceCommitLocked 只由 RaftNode
// 内部调用，ReplicaServer 侧无调用者；RaftNode 的 friend 一并删除）。

""",
)
replace_span(
    "tcp_cpp",
    "// S5b：hard state 落盘方法体已迁到 RaftNode（锁内 fsync 的 E1 例外不变），Facade 只保留一行转发。",
    "// S5c：follower 侧投票方法体已迁到 RaftNode（PreVote 分支 / 先 fsync 再 granted=true /",
    """// S6：S5b/S5c 的私有转发已删除（PersistHardStateLocked / BecomeFollowerLocked / StepDownLocked
// 只由 RaftNode 内部调用，ReplicaServer 侧无调用者）。

""",
)
rep(
    "tcp_cpp",
    "  // S5e：Raft 指标对象的借用视图（地址与迁移前 `&core_.xxx_` 相同；RaftCore 常驻不重建）。",
    "  // S5e：Raft 指标对象的借用视图（地址与迁移前 `&xxx_` 相同；Raft 指标对象常驻 RaftNode 不重建）。",
)
rep(
    "tcp_cpp",
    "  //   core_.apply_latch_ → SnapshotService::snapshot_stage_latch_ → ReplicaServer::latch_",
    "  //   apply_latch_ → SnapshotService::snapshot_stage_latch_ → RaftNode::latch_",
)

# =========================================================================
# 7. 全局：core_.x → x（4 个文件）
# =========================================================================
for key in TEXT:
    TEXT[key] = TEXT[key].replace("core_.", "")
    assert "raft_core_" not in TEXT[key], f"[{key}] 仍残留 raft_core_"

# =========================================================================
# 8. 断言：新形态
# =========================================================================
for key, t in TEXT.items():
    assert "struct RaftCore" not in t, key
    assert "RaftCore" not in t, key
    bad = [ln for ln in t.split("\n") if "core_" in ln]
    assert not bad, (key, bad[:5])
    assert "friend class ReplicaServer" not in t, key
assert "LogStore log_;" in TEXT["raft_node_h"]
assert "LogStore *bound_log_{nullptr};" in TEXT["raft_node_h"]
assert "RaftNode::RaftNode() : bound_log_(&log_) {}" in TEXT["raft_node_cpp"]
assert "auto RaftNode::Latch() -> std::mutex & { return latch_; }" in TEXT["raft_node_cpp"]
assert "auto RaftNode::ApplyLatch() -> std::mutex & { return apply_latch_; }" in TEXT["raft_node_cpp"]

# =========================================================================
# 9. 写回（先临时文件再重命名，避免半写）
# =========================================================================
for key, path in FILES.items():
    tmp = path.with_suffix(path.suffix + ".s6tmp")
    write_utf8(tmp, TEXT[key])
    tmp.replace(path)
print("apply_s6: OK（4 文件已改写）")
