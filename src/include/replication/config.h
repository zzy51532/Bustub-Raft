//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// config.h
//
// Identification: src/include/replication/config.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <vector>

namespace bustub::replication {

/**
 * 复制层配置（Phase 5 起是**单一配置源**：工具层 CLI → 本结构体 → Builder/App）。
 *
 * 为什么不是 JSON：本仓库没有 JSON 依赖，key=value 足够表达当前这些字段，
 * 解析器 20 行、可测、不会因为一个逗号启动失败；等字段多了再换。
 *
 * 结构只能**追加字段**（旧字段相对顺序不变）：`ReplicaConfig config;` 是全仓唯一用法，
 * 无聚合初始化；追加后旧字段默认值与 `replicationd` 的 key 语义保持不变（doc22 §3.6）。
 *
 * 字段默认值 = 文档 §3.3 的默认值；校验在 `startup.h::ValidateConfig`（错误 = 启动失败，
 * 警告 = 只记录不阻塞）。
 */
struct ReplicaConfig {
  // ── 身份 / 网络 ────────────────────────────────────────────────
  int node_id{-1};
  int port{0};
  std::vector<int> peers;  // peers[id] = port；空 = 单节点 {port}
  /** 与 peers 同下标的对端主机名/IP；空项非法（Phase 5 新增，交给 TcpTransport::SetPeerAddress）。 */
  std::vector<std::string> peer_hosts;
  /** 入站监听地址（Phase 5 新增）；只接受 IPv4 字面量（127.0.0.1 / 0.0.0.0 / 具体网卡地址）。 */
  std::string bind_address{"127.0.0.1"};
  /** 双端共享密钥（Phase 5 新增）；空 = 关闭认证。 */
  std::string auth_token;
  /** 背压上限：同时接纳的连接数（Phase 5 新增）。 */
  int max_connections{128};
  /** 远程 SetPeerFaults 准入（Phase 5 新增；演示/测试用途）。 */
  bool fault_injection_enabled{false};

  // ── 持久化路径 ────────────────────────────────────────────────
  std::string wal_path;
  /** 分段 WAL 目录（给了它就用 `wal-<start>.log` + CURRENT，忽略 wal_path）。 */
  std::string data_dir;
  /** 段大小上限（字节）：满了就切段，回收才有整段可删。 */
  int wal_segment_bytes{64 * 1024 * 1024};
  std::string hard_state_path;
  std::string snapshot_path;
  /** 快照目录（v2 世代目录）；给了它就用状态机快照，忽略 snapshot_path。 */
  std::string snapshot_dir;
  /** WAL 归档目录（Phase 5 新增）；空 = 不归档。 */
  std::string archive_dir;
  /** SQL 状态机的 BusTub 数据库路径（Phase 5 新增）；`state_machine == "sql"` 时必填。 */
  std::string db_path;

  // ── 状态机 / 快照节流 ─────────────────────────────────────────
  /** 状态机类型：`log`（状态=日志前缀，兼容）| `kv`（payload = k=v / -k）| `sql`（BusTub）。 */
  std::string state_machine{"log"};
  /** 自动打快照的间隔（毫秒，0 = 关）。 */
  int snapshot_interval_ms{0};
  /** 单次快照分块预算（Phase 5 新增；避免一次快照长时间占住 apply 路径）。 */
  int snapshot_chunk_budget{8};

  // ── 观测 ──────────────────────────────────────────────────────
  int metrics_port{0};
  /** HTTP metrics 监听地址（Phase 5 新增）。 */
  std::string metrics_bind{"127.0.0.1"};

  // ── 时序 / lease ──────────────────────────────────────────────
  int election_timeout_ms{300};
  int heartbeat_ms{50};
  /** 开 leader-lease 快速读（Phase 5 新增；安全性由 lease_duration/drift/election 共同约束）。 */
  bool lease_read{false};
  /** lease 长度（毫秒，Phase 5 新增）。 */
  int lease_duration_ms{150};
  /** 假定最大时钟漂移（毫秒，Phase 5 新增）。 */
  int max_clock_drift_ms{20};

  // ── Phase 6：对象存储归档（可选；空 = 关闭）──────────────────
  /**
   * 对象存储 URI（Phase 6 S5 激活）：空 = 关闭归档能力；
   * 非空必须是合法 `file:///abs/root`（本 build 支持）或 `s3://bucket/prefix`
   * （语法合法；本 build 的 ObjectStore 工厂对 s3 显式 unsupported）。
   * 校验只做格式检查（`ValidateConfig` 不探测目录、不做网络 IO）。
   */
  std::string object_store_uri;
  /**
   * 远端归档命名空间前缀（Phase 6 S5 追加）：空 = 直接放在 URI 根下；
   * 非空必须是合法对象 key 前缀（无首尾 '/'、无 `..`/反斜杠/控制字符）。
   * 快照落在 `<archive_prefix>/snapshots/...`，WAL 落在 `<archive_prefix>/wal/...`；
   * `object_store_uri` 为空时本字段被忽略（ValidateConfig 给 warning）。
   */
  std::string archive_prefix;

  // ── Phase 7 P2a：WAL 时间线 sidecar（纯旁路；不改 WAL 磁盘格式）──────────────
  /**
   * 是否在每次 WAL append 成功后追加 `{index,term,ts_ms}` 到时间线文件（默认**开**）。
   *
   * 时间线只是诊断/审计用的旁路：写失败只告警 + 计 metric，不会让 append 失败，
   * 也不会改变 `WalRecord`/`WalLog` 的任何磁盘字节。
   */
  bool wal_timeline_enabled{true};
  /**
   * 时间线文件路径覆盖（Phase 7 P2a）。空 = 由 `wal_dir` 推导：
   * `data_dir` 非空 → `<data_dir>/wal_timeline.jsonl`；否则 `wal_path` 的父目录下同名文件。
   */
  std::string wal_timeline_path;
  /** 每追加一条时间线记录后 fsync（默认 false：sidecar 不该拖慢组提交）。 */
  bool wal_timeline_fsync{false};

  // ── M1：成员模式（默认关闭；关闭时旧 --peers 静态行为逐字保留）──────────
  /** 打开 learner-only simple membership：配置进日志/快照 CONFIG，动态 endpoint 表。 */
  bool membership_enabled{false};
  /** 空盘 learner 的 seed/leader 地址（host:port）；非空时节点启动后主动 Join。 */
  std::string join_endpoint;
  /** 对外公布的主机名/IP（写进配置 endpoint 与 Join 请求；默认回环）。 */
  std::string advertise_host{"127.0.0.1"};

  // ── Phase 2B：可选事件驱动 SQL 入口（默认关闭，原有主端口路径逐字不变）──────────
  /**
   * SQL 客户端入口监听端口（0 = 关闭）。非 0 时由 ReplicaServer 在 Start() 里另起
   * SqlIngressServer（Linux epoll reactor + 有界 ThreadPool 执行 SqlHandler）；只接受
   * SQL 客户端协议帧，Raft 对端 RPC 仍只走主端口 port。必须与 port 不同、在 1..65535。
   */
  int sql_ingress_port{0};
  /** SQL 入口 worker 线程数（1..64；默认 4）。仅 sql_ingress_port != 0 时生效。 */
  int sql_ingress_workers{4};

  /** 读取并解析；文件不存在/格式错误返回 false 并填 error。 */
  auto LoadFromFile(const std::string &path, std::string *error) -> bool;
};

/**
 * 推导 WAL 时间线文件路径（Phase 7 P2a）。
 *
 * 规则（与 `ReplicaConfig` 字段注释一致）：
 *   1. `wal_timeline_enabled == false` → 空串（关闭）；
 *   2. `wal_timeline_path` 非空 → 原样返回；
 *   3. `data_dir` 非空 → `<data_dir>/wal_timeline.jsonl`；
 *   4. 否则 `wal_path` 非空 → `<wal_path 父目录>/wal_timeline.jsonl`；
 *   5. 都没有 → 空串（未配置 WAL 持久化 = 没有时间线可维护）。
 *
 * 纯函数：不建目录、不做 IO；Builder 用它决定是否把时间线注入 WalStorage。
 */
auto ResolveWalTimelinePath(const ReplicaConfig &config) -> std::string;

}  // namespace bustub::replication
