add_subdirectory(binder)
add_subdirectory(buffer)
add_subdirectory(catalog)
add_subdirectory(common)
add_subdirectory(concurrency)
add_subdirectory(container)
add_subdirectory(execution)
add_subdirectory(recovery)
add_subdirectory(storage)
add_subdirectory(type)
add_subdirectory(planner)
add_subdirectory(primer)
add_subdirectory(optimizer)
add_subdirectory(replication)
add_subdirectory(bustub_replica)

add_library(bustub STATIC ${ALL_OBJECT_FILES})

set(BUSTUB_LIBS
        bustub_binder
        bustub_buffer
        bustub_catalog
        bustub_common
        bustub_concurrency
        bustub_execution
        bustub_recovery
        bustub_type
        bustub_container_disk_hash
        bustub_storage_disk
        bustub_storage_index
        bustub_storage_page
        bustub_storage_table
        bustub_planner
        bustub_primer
        bustub_optimizer
        bustub_replication
        )

find_package(Threads REQUIRED)

set(BUSTUB_THIRDPARTY_LIBS
        bustub_murmur3
        duckdb_pg_query
        fmt
        libfort::fort
        Threads::Threads
        )

# 复制层（src/replication/tcp_transport.cpp）使用真实 socket：
# 把 winsock 作为 bustub 的 PUBLIC 依赖，所有链接 libbustub 的目标都自动带上。
if (WIN32)
  set(BUSTUB_THIRDPARTY_LIBS ${BUSTUB_THIRDPARTY_LIBS} ws2_32)
endif ()

# P3：BUSTUB_ENABLE_S3=ON 时真实后端（AWS SDK for C++ / libcurl）的链接库由
# src/replication/CMakeLists.txt 经 PARENT_SCOPE 传出；挂到 libbustub 的传递依赖上，
# 这样所有链接 libbustub 的测试/工具都会自动带上（OFF 时为空，行为不变）。
if (DEFINED BUSTUB_S3_LINK_LIBS AND BUSTUB_S3_LINK_LIBS)
  list(APPEND BUSTUB_THIRDPARTY_LIBS ${BUSTUB_S3_LINK_LIBS})
endif ()

target_link_libraries(
        bustub
        ${BUSTUB_LIBS}
        ${BUSTUB_THIRDPARTY_LIBS})

target_include_directories(
        bustub PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

# ── P4b：legacy 进程内 Raft harness（[[deprecated]] 的 ReplicatedWal）────────────
#
# 单独编成一个静态库，而不是放进 `bustub` 的对象列表：
#   - `bustub`（生产 target）= 生产代码 + ReplicaServer/Builder/App，不含 ReplicatedWal 符号；
#   - `bustub_legacy_replication` 只有显式链接它的测试目标（test/recovery 中仍用该
#     harness 的 9 个 legacy 回归）才拉进来；生产工具/库一律不链接；
#   - 依赖方向：legacy → bustub（PUBLIC），避免 bustub 反向依赖 legacy。
#
# 不改 wire（帧格式/版本）、disk（WAL/快照字节布局）与 ReplicaServer 的 61 个公有 API。
add_library(bustub_legacy_replication STATIC ${CMAKE_CURRENT_SOURCE_DIR}/replication/replicated_wal.cpp)
target_link_libraries(bustub_legacy_replication PUBLIC bustub)
