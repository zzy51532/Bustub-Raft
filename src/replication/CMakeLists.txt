# Phase 6 S6（OPT）/ P3：可选 S3 ObjectStore Adapter 的编译开关。
#
#   OFF（默认）= 明确 unsupported：MakeS3ObjectStore 返回 nullptr + unsupported，
#                 不引 SDK/curl、不联网、不读凭据（保持 Phase 6 占位语义）；
#   ON         = 真实网络 S3 Adapter：配置阶段二选一后端（优先 AWS SDK for C++，
#                 否则 libcurl + 仓库内 SigV4）；两者都找不到 -> FATAL_ERROR。
#
# 后端探测逻辑在 build_support/cmake/BustubS3Backend.cmake（独立模块，避免把
# 第三方 find_package 直接写进本文件；Phase 6 静态门禁 S4f 仍按"默认构建无 SDK 依赖"断言）。
option(BUSTUB_ENABLE_S3 "P3: build the real S3 ObjectStore adapter (ON requires aws-sdk-cpp or libcurl; OFF keeps the explicit unsupported placeholder)" OFF)

# 后端选择（仅在 ON 时执行 find_package；OFF 不产生任何第三方依赖）：
#   BUSTUB_S3_BACKEND          "AWSSDK" / "CURL" / ""（OFF）
#   BUSTUB_S3_BACKEND_SOURCES  后端实现源文件（相对 src/replication）
#   BUSTUB_S3_BACKEND_LIBS     需要链接的库
#   BUSTUB_S3_BACKEND_INCLUDES 仅编译期 include（SDK/curl 头）
#   BUSTUB_S3_BACKEND_DEFINES  后端编译宏
set(BUSTUB_S3_BACKEND "")
set(BUSTUB_S3_BACKEND_SOURCES "")
set(BUSTUB_S3_BACKEND_LIBS "")
set(BUSTUB_S3_BACKEND_INCLUDES "")
set(BUSTUB_S3_BACKEND_DEFINES "")
if (BUSTUB_ENABLE_S3)
  include(BustubS3Backend)
endif ()
# 传给 src/CMakeLists.txt：真实后端需要的链接库要挂到 libbustub 的传递依赖上。
set(BUSTUB_S3_LINK_LIBS ${BUSTUB_S3_BACKEND_LIBS} PARENT_SCOPE)

# P1-S1（49b §3.3）：平台 socket 原语的实现按平台二选一。
# 声明/常量/RAII 在 socket_internal.h；两个 .cpp 的函数体逐字对应拆分前
# tcp_transport.cpp 的同名 `#ifdef` 分支（非当前平台的实现不参与编译）。
if (WIN32)
  set(BUSTUB_SOCKET_SOURCES socket_win32.cpp)
else ()
  set(BUSTUB_SOCKET_SOURCES socket_posix.cpp)
endif ()

add_library(
  bustub_replication
  OBJECT
  # P4b：`replicated_wal.cpp` 是 [[deprecated]] 的 legacy 进程内 Raft harness，
  # 已移入独立静态库 `bustub_legacy_replication`（见 src/CMakeLists.txt）；
  # 生产 target `bustub` 不再编译/链接它，只有显式链接 legacy 库的测试目标才包含其符号。
  #
  # P1（49b §3）拆分后的源列表按「raft → tcp/服务端 → 平台 → 既有模块」四组排列，
  # 与 docs/代码阅读地图.md 的主表顺序一致，便于按层跳读：
  #   ① raft 层：raft_node.cpp（装配/观测/配置/纯函数）+ 6 个按路径拆出的 TU；
  #   ② tcp 层：客户端 RPC/薄壳 + ReplicaServer 两 TU + wire 编解码；
  #   ③ 平台层：POSIX/Win32 socket 原语二选一；
  #   ④ 既有模块：P1 之前就存在、未参与本次拆分的 WAL/快照/存储/可观测模块。

  # ---- ① raft 层（P1-S4~S7，从 raft_node.cpp 拆出）--------------------------------
  raft_node.cpp
  # S4：持久化 / 启动恢复 / apply 两个 TU；
  # InvokeTestHook 模板移入 raft_node_internal.h（namespace raft_internal），raft_node.h 零改动。
  raft_recovery.cpp
  raft_apply.cpp
  # S5：选举路径（两阶段选举 / 投票 / CheckQuorum 退位 / Raft 线程循环）；
  # 函数体逐字搬移，锁序 / 时序常量 / 调用点不变。
  raft_election.cpp
  # S6：复制 / 写路径（follower AE + leader 复制/commit + Propose）与读路径（ReadIndex + lease）。
  raft_replication.cpp
  raft_read.cpp
  # S7：快照安装 / SnapshotContext 回调 / FENCE 路径；锁序 / 调用点 / 崩溃点钩子不变。
  raft_snapshot.cpp
  # M1：membership 底座（配置编解码/三态/Join+管理 RPC/恢复 helper；默认静态路径不变）。
  raft_membership.cpp
  raft_membership_admin.cpp
  raft_recovery_membership.cpp
  membership.cpp
  # M4：能力协商 / capability gate 评估（纯函数；append-only 能力块在 membership_wire.cpp）。
  membership_capability.cpp
  # M3：remove / replace 配置构造（纯函数，独立 TU 保持文件可读性门禁）。
  membership_ops.cpp

  # ---- ② tcp / 服务端层（P1-S1~S3，从 tcp_transport.cpp 拆出）----------------------
  tcp_transport.cpp
  # S3：ReplicaServer 服务端（装配/生命周期 + 入站 RPC 分发两个 TU）；
  # 线程归属标记在 replica_server_internal.h（inline thread_local）。
  replica_server.cpp
  replica_server_serve.cpp
  replica_server_membership.cpp
  dynamic_tcp_transport.cpp
  membership_wire.cpp
  # S2：wire 编解码（帧头 + 42 组 Encode/Decode + FillAppendEntries）；
  # 声明在 wire_codec_internal.h；常量/帧格式/函数体逐字搬自拆分前的 tcp_transport.cpp。
  wire_codec.cpp

  # ---- ③ 平台层（P1-S1：平台 socket 原语二选一）------------------------------------
  ${BUSTUB_SOCKET_SOURCES}

  # ---- ④ 既有模块（P0 之前；未参与 P1 拆分）----------------------------------------
  # P0-5：/readyz 统一判定（纯函数）。
  readiness.cpp
  # P2-3 S0：统一错误类型（header-only 声明 + 本 TU 实现）
  status.cpp
  # P2-2a（49c §3 方案 A2）：/readyz 的 Facade friend 只读探针独立 TU
  # （唯一为了探针而需要完整 ReplicaServer 定义的文件；readiness.cpp 不再依赖 tcp_transport.h）。
  replica_probe.cpp
  wal_file.cpp
  wal_log.cpp
  hard_state.cpp
  wal_writer.cpp
  wal_timeline.cpp
  snapshot_file.cpp
  snapshot_store.cpp
  snapshot_store_config.cpp
  snapshot_envelope.cpp
  object_store.cpp
  local_object_store.cpp
  s3_object_store.cpp
  # P3 共享层（纯标准库；OFF 也编译，便于单测覆盖）
  s3_object_store_common.cpp
  s3_sigv4.cpp
  # P3 真实后端（由上面 include 的模块按 ON 展开；OFF 时为空）
  ${BUSTUB_S3_BACKEND_SOURCES}
  snapshot_archiver.cpp
  wal_archive.cpp
  state_machine_host.cpp
  snapshot_service.cpp
  snapshot_service_membership.cpp
  snapshot_service_install.cpp
  metrics.cpp
  http_server.cpp
  # Phase 2B：可选的 SQL 客户端事件驱动入口（单 epoll reactor + 有界 ThreadPool；默认关闭）。
  # sql_ingress_server.cpp = 公开 API/生命周期；sql_ingress_reactor.cpp = epoll reactor/协议状态机。
  sql_ingress_server.cpp
  sql_ingress_reactor.cpp
  config.cpp
  startup.cpp
  log.cpp
  file_util.cpp
  filesystem_retry.cpp
  wal_record.cpp
  fault_injection.cpp)

# BUSTUB_ENABLE_S3 默认 0：MakeS3ObjectStore 恒显式 unsupported；ON 时由 CMake 在配置
# 阶段选定真实后端（找不到直接 FATAL_ERROR，见 BustubS3Backend.cmake）。
if (BUSTUB_ENABLE_S3)
  target_compile_definitions(bustub_replication PRIVATE BUSTUB_ENABLE_S3=1 ${BUSTUB_S3_BACKEND_DEFINES})
  if (BUSTUB_S3_BACKEND_INCLUDES)
    target_include_directories(bustub_replication PRIVATE ${BUSTUB_S3_BACKEND_INCLUDES})
  endif ()
  # 真实后端的链接库通过一个 INTERFACE 包装 target 传给 src/CMakeLists.txt：
  # CURL::libcurl / AWS 导入 target 这类 IMPORTED target 只在本目录可见，直接用
  # target 名跨目录会报 "target was not found"；INTERFACE target 是普通 target（全局可见），
  # 可安全挂到 libbustub 的传递依赖上。
  add_library(bustub_s3_backend_deps INTERFACE)
  if (BUSTUB_S3_BACKEND_LIBS)
    target_link_libraries(bustub_s3_backend_deps INTERFACE ${BUSTUB_S3_BACKEND_LIBS})
  endif ()
  set(BUSTUB_S3_LINK_LIBS bustub_s3_backend_deps PARENT_SCOPE)
else ()
  target_compile_definitions(bustub_replication PRIVATE BUSTUB_ENABLE_S3=0)
  set(BUSTUB_S3_LINK_LIBS "" PARENT_SCOPE)
endif ()

set(ALL_OBJECT_FILES
  ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:bustub_replication>
  PARENT_SCOPE)
