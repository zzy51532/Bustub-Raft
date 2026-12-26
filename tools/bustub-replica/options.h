//===----------------------------------------------------------------------===//
//
//                         BusTub SQL replication replica
//
// options.h
//
// Identification: tools/bustub-replica/options.h
//
// Phase 5 S5：把 `main.cpp` 的命令行解析 / 默认路径推导迁出（doc22 §7）。
// 15 个既有 flag 的语义与 `main.cpp` 逐字保持；`--check-config` 是新增只读模式。
// Phase 7 P1：追加 `--archive-now`（一次性归档后退出，0 = 成功 / 1 = 失败）。
// Phase 2B：追加 `--sql-ingress-port` / `--sql-ingress-workers`（可选事件驱动 SQL 入口，默认关闭）。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <iosfwd>
#include <string>
#include <vector>

#include "replication/config.h"

namespace bustub::replica {

/**
 * `bustub-replica` 的命令行选项（旧 `main.cpp` 的局部变量集合，字段名与语义不变）。
 *
 * 解析规则与旧实现一致：`--flag value` 形态、同名 flag 第一次出现生效、未知参数
 * 忽略（老脚本兼容）、`--interactive/--serve` 按整串精确匹配。
 */
struct Options {
  int id{0};                                ///< --id（默认 0）
  int port{0};                              ///< --port（必填，<=0 报错退出 2）
  std::vector<int> ports;                   ///< --peers 解析结果（空 → {port}；ports[id]==0 → port）
  std::string db_path;                      ///< --db（默认 artifacts/sql-replica/node<id>/bustub.db）
  std::string raft_dir;                     ///< --raft-data（默认 .../raft）
  std::string snapshot_dir;                 ///< --snapshot-dir（默认 .../snap）
  std::string hard_state_path;              ///< --hard-state（默认 .../hard_state.bin）
  std::string sql;                          ///< --sql（one-shot 语句；空 = interactive/serve）
  std::string auth_token;                   ///< --auth-token（transport 与 server 双端）
  std::string pid_file;                     ///< --pid-file（写当前进程 pid）
  std::string archive_dir;                  ///< --archive-dir（WAL 归档目录）
  std::string object_store_uri;             ///< --object-store-uri（Phase 6：对象存储 URI；空 = 关闭归档）
  std::string archive_prefix;               ///< --archive-prefix（Phase 6：远端归档命名空间前缀）
  int wait_ms{15000};                       ///< --wait-ms（等待选主的最长毫秒数）
  int metrics_port{0};                      ///< --metrics-port（0 = 关）
  int sql_ingress_port{0};                  ///< --sql-ingress-port（可选事件驱动 SQL 入口；0 = 关）
  int sql_ingress_workers{4};               ///< --sql-ingress-workers（1..64；默认 4）
  bool interactive{false};                  ///< --interactive（stdin 逐条执行）
  bool serve{false};                        ///< --serve（stdin 结束后常驻）
  bool archive_now{false};                  ///< --archive-now（Phase 7 P1：一次性归档后退出，0/1）
  bool check_config{false};                 ///< --check-config（新增：只校验配置/目录后退出）
  bool membership_enabled{false};           ///< M1/M4 --membership（默认关 = 静态 owned SQL runtime）
  std::string join_endpoint;                ///< M1/M4 --join host:port（implies --membership）
  std::string advertise_host{"127.0.0.1"};  ///< M1/M4 --advertise-host
  bool help{false};                         ///< --help / -h（新增：打印 usage 退出 0）
  bool version{false};                      ///< --version（新增：打印版本退出 0）
};

/**
 * 解析命令行。
 *
 * 返回 false 时 `error` 是**不含** `"bustub-replica: "` 前缀的原因（旧 main 的文案，
 * 如 `"--port is required"`），调用方统一加前缀并返回 2。`--help/--version` 成功解析后
 * 跳过端口/id 校验（由调用方优先处理）。
 */
auto ParseOptions(int argc, char **argv, Options *options, std::string *error) -> bool;

/**
 * Options → ReplicaConfig（doc22 §3.5 的工具层默认值）：
 *   - `state_machine = "sql"`（库层默认仍是 "log"，replicationd 不受影响）；
 *   - 默认路径 `artifacts/sql-replica/node<id>/{bustub.db,raft,snap,hard_state.bin}`；
 *   - 创建父目录（旧 main 的 `create_directories` 副作用，失败交给 ValidateConfig 报错）。
 */
auto MakeReplicaConfig(const Options &options) -> replication::ReplicaConfig;

/**
 * `--check-config`：只做 `ValidateConfig`（会探测/创建目录，不启动任何服务）。
 * 返回进程退出码：0 = 合法；2 = 配置非法（错误/警告按 `FormatConfigCheck` 打印）。
 */
auto CheckConfig(const Options &options) -> int;

/** 写 `--pid-file`（进程级副作用；空路径/打开失败静默忽略，与旧 main 一致）。 */
void WritePidFile(const Options &options);

/** usage 文本（`--help`）。 */
void PrintUsage(std::ostream &out);

/** 版本行（`--version`）：`bustub-replica <version> (protocol v<N>)`，与 replicationd 同风格。 */
void PrintVersion(std::ostream &out);

}  // namespace bustub::replica
