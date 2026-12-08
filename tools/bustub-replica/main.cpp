//===----------------------------------------------------------------------===//
//
//                         BusTub SQL replication replica
//
// Phase 1–5 MVP（S5 起 main 只做 composition-root 的"最外层"）：
//   - 每个进程 = 一个 Raft 副本 + 一个 BusTub 实例
//   - leader 接收 SQL；写命令先进 Raft，多数派 commit 后才执行并返回
//   - follower 在 state machine 里按序执行同一条 SQL
//   - 快照 = 已执行 SQL 命令日志（Phase 4 MVP；后续换整库 checkpoint）
//
// S5 分工（doc22 §7）：
//   options.h/.cpp  = CLI 解析 / 默认路径 / --check-config
//   ReplicaBuilder  = 装配全部运行时组件（owned runtime）并移交 ReplicaApp
//   ReplicaApp      = 生命周期（Start/Stop）+ one-shot / interactive / serve 三种运行模式
//   main            = parse → Builder → App::Run → 返回码（启动失败由 App 析构 RAII 兜底）
//
// Phase 7 P1：`--archive-now` 在 Build 之后、Start 之前触发一轮同步归档后退出（0/1），
// 不启动 server / 网络 / Raft，也不常驻。
//
//===----------------------------------------------------------------------===//

#include <iostream>
#include <string>

#include "options.h"

#include "bustub_replica/archive_coordinator.h"
#include "bustub_replica/replica_app.h"
#include "bustub_replica/replica_builder.h"
#include "replication/log.h"

auto main(int argc, char **argv) -> int {
  bustub::replica::Options options;
  std::string error;
  if (!bustub::replica::ParseOptions(argc, argv, &options, &error)) {
    std::cerr << "bustub-replica: " << error << "\n";
    return 2;
  }
  if (options.help) {
    bustub::replica::PrintUsage(std::cout);
    return 0;
  }
  if (options.version) {
    bustub::replica::PrintVersion(std::cout);
    return 0;
  }

  auto config = bustub::replica::MakeReplicaConfig(options);
  if (options.check_config) {
    return bustub::replica::CheckConfig(options);  // 0 = ok，2 = invalid（不启动任何服务）
  }

  // 进程级副作用：日志格式与 pid 文件（旧 main.cpp 位置不变，先于任何组件构造）。
  bustub::replication::Logger::Configure(false, config.node_id, bustub::replication::LogLevel::kInfo);
  bustub::replica::WritePidFile(options);

  // Build：创建并移交全部运行时组件（WAL/快照/硬状态/transport/HTTP/SQL 服务）。
  // 失败路径没有需要 Shutdown 的线程：Builder 的局部 unique_ptr 已逆序清理。
  auto app = bustub::replica::ReplicaBuilder()
                 .WithConfig(config)
                 .WithOwnedRuntime()
                 .Build(&error);
  if (app == nullptr) {
    std::cerr << "bustub-replica: " << error << "\n";
    return 2;
  }

  // Phase 7 P1：`--archive-now` 一次性归档后退出（0 = 成功 / 1 = 失败）。
  // 走归档调度器的同步 RunOnce（与后台周期路径同源：扫描 + 上传 + archive_state.json 持久化）；
  // 未配置对象存储时 Coordinator() == nullptr，退回 ArchiveNow() 给出明确错误并退出 1。
  if (options.archive_now) {
    std::string archive_error;
    const bool archived =
        app->Coordinator() != nullptr ? app->Coordinator()->RunOnce(&archive_error) : app->ArchiveNow(&archive_error);
    if (!archived) {
      std::cerr << "bustub-replica: archive-now failed: " << archive_error << "\n";
      return 1;
    }
    std::cout << "bustub-replica: archive-now ok\n";
    return 0;
  }

  // Start 失败：App 内部逆序回滚到 kFailed，析构再兜底（不再手写 shutdown_and_fail）。
  if (!app->Start(&error)) {
    std::cerr << "bustub-replica: " << error << "\n";
    return 1;
  }

  bustub::replica::ReplicaRunOptions run_options;
  run_options.sql = options.sql;
  run_options.interactive = options.interactive;
  run_options.serve = options.serve;
  run_options.wait_ms = options.wait_ms;
  return app->Run(run_options);  // one-shot / interactive / serve：输出与退出码逐字保持
}
