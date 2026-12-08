cmake_minimum_required(VERSION 3.10)

include(GoogleTest)

file(GLOB_RECURSE BUSTUB_TEST_SOURCES "${PROJECT_SOURCE_DIR}/test/*/*test.cpp")

# ── 方向一 C1：test/support 下的测试基础设施实现（crash_point.cpp / crash_harness.cpp）──
# 说明：
#   - 既有 test/support/*.h 是 header-only（如 replica_test_env.h），本 block 用 glob
#     自动发现 support 下的 .cpp，新增支持实现无需再改本文件；
#   - 编成静态库 `bustub_test_support` 挂到每个测试目标上（只被 test/** 使用，不进生产库）；
#   - doc33 §4.3 把 test/CMakeLists.txt 列为"冻结构建面"；C1 只新增本 block，
#     不修改既有测试发现/链接逻辑，回滚副本见 %TEMP%\dir1_c1_backup\test_CMakeLists.txt。
file(GLOB BUSTUB_TEST_SUPPORT_SOURCES "${PROJECT_SOURCE_DIR}/test/support/*.cpp")
if (BUSTUB_TEST_SUPPORT_SOURCES)
    add_library(bustub_test_support STATIC EXCLUDE_FROM_ALL ${BUSTUB_TEST_SUPPORT_SOURCES})
    target_include_directories(bustub_test_support PUBLIC "${PROJECT_SOURCE_DIR}/test")
endif ()

# ── P2-4：legacy replicated_wal harness 测试清单（8 文件 / 35 用例）────────────
# P4b 已把 [[deprecated]] 的 ReplicatedWal 移出生产库 `bustub`；P2-4 把源文件移入
# src/legacy/replication/ 并由 BUSTUB_ENABLE_LEGACY_REPLICATION 控制构建：
#   ON  = 默认 legacy job：保留这 8 个测试 target（35 个用例），链接 bustub_legacy_replication；
#   OFF = 默认生产构建：从 BUSTUB_TEST_SOURCES 过滤掉它们，不生成 target、不链接 legacy 库。
# 显式清单（不再按 include 字符串自动探测）避免"改 include 名字就静默断链"。
set(BUSTUB_LEGACY_TEST_NAMES
        compaction_test
        election_test
        idempotency_test
        log_replication_test
        partition_test
        replication_concurrency_test
        snapshot_test
        wal_file_test)

if (NOT BUSTUB_ENABLE_LEGACY_REPLICATION)
  foreach (bustub_legacy_test ${BUSTUB_LEGACY_TEST_NAMES})
    list(FILTER BUSTUB_TEST_SOURCES EXCLUDE REGEX "/${bustub_legacy_test}\\.cpp$")
  endforeach ()
  message(STATUS "BusTub/main: legacy replication harness OFF -> excluded 8 legacy test targets (${BUSTUB_LEGACY_TEST_NAMES})")
endif ()

# #####################################################################################################################
# MAKE TARGETS
# #####################################################################################################################

# #########################################
# "make check-tests"
# #########################################
add_custom_target(build-tests COMMAND ${CMAKE_CTEST_COMMAND} --show-only)
add_custom_target(check-tests COMMAND ${CMAKE_CTEST_COMMAND} --verbose)
add_custom_target(check-public-ci-tests COMMAND ${CMAKE_CTEST_COMMAND} --verbose -E "\"SQLLogicTest|Trie|ORSet|SkipList|CountMinSketch\"")

# #########################################
# "make XYZ_test"
# #########################################
foreach (bustub_test_source ${BUSTUB_TEST_SOURCES})    # Create a human readable name.
    get_filename_component(bustub_test_filename ${bustub_test_source} NAME)
    string(REPLACE ".cpp" "" bustub_test_name ${bustub_test_filename})

    # Add the test target separately and as part of "make check-tests".
    add_executable(${bustub_test_name} EXCLUDE_FROM_ALL ${bustub_test_source} "${PROJECT_SOURCE_DIR}/tools/backtrace.cpp")
    add_backward(${bustub_test_name})
    add_dependencies(build-tests ${bustub_test_name})
    add_dependencies(check-tests ${bustub_test_name})

    gtest_discover_tests(${bustub_test_name}
            EXTRA_ARGS
            --gtest_output=xml:${CMAKE_BINARY_DIR}/test/${bustub_test_name}.xml
            --gtest_catch_exceptions=0
            DISCOVERY_TIMEOUT 120
            PROPERTIES
            TIMEOUT 120
            )

    target_link_libraries(${bustub_test_name} bustub gtest gmock_main)
    if (TARGET bustub_test_support)
      target_link_libraries(${bustub_test_name} bustub_test_support)
    endif ()

    # ── P2-4：legacy ReplicatedWal harness（显式清单，见文件头 BUSTUB_LEGACY_TEST_NAMES）──
    # 只有清单内的 8 个 legacy 测试链接 `bustub_legacy_replication`（src/CMakeLists.txt，
    # 仅在 BUSTUB_ENABLE_LEGACY_REPLICATION=ON 时存在）；其它测试/生产工具一律不链接。
    if (bustub_test_name IN_LIST BUSTUB_LEGACY_TEST_NAMES)
      if (NOT TARGET bustub_legacy_replication)
        message(FATAL_ERROR "${bustub_test_name} 依赖 legacy harness，但 BUSTUB_ENABLE_LEGACY_REPLICATION=OFF")
      endif ()
      target_link_libraries(${bustub_test_name} bustub_legacy_replication)
    endif ()

    # Set test target properties and dependencies.
    set_target_properties(${bustub_test_name}
            PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test"
            COMMAND ${bustub_test_name}
            )
endforeach ()

# 复制层使用真实 socket（仅 Windows 需要显式链接 winsock）
if (WIN32 AND TARGET log_replication_test)
    target_link_libraries(log_replication_test ws2_32)
endif ()


set(BUSTUB_SLT_SOURCES
        "${PROJECT_SOURCE_DIR}/test/sql/p0.01-lower-upper.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p0.02-function-error.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p0.03-string-scan.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.01-seqscan.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.02-insert.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.03-update.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.04-delete.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.05-index-scan-btree.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.06-empty-table.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.07-simple-agg.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.08-group-agg-1.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.09-group-agg-2.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.10-simple-join.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.11-multi-way-join.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.12-repeat-execute.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.13-nested-index-join.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.14-hash-join.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.15-multi-way-hash-join.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.16-sort-limit.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.17-topn.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.18-integration-1.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.19-integration-2.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.20-window-function.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.leaderboard-q1.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.leaderboard-q2.slt"
        "${PROJECT_SOURCE_DIR}/test/sql/p3.leaderboard-q3.slt"
        )

add_custom_target(test-p3 ${CMAKE_CTEST_COMMAND} -R SQLLogicTest)

# #########################################
# "make XYZ_test"
# #########################################
foreach (bustub_test_source ${BUSTUB_SLT_SOURCES})
    # Create a human readable name.
    get_filename_component(bustub_test_filename ${bustub_test_source} NAME)
    string(REPLACE ".slt" "" bustub_filename_wo_suffix "${bustub_test_filename}")
    string(REPLACE ".slt" "" bustub_test_name "SQLLogicTest.${bustub_filename_wo_suffix}")
    add_test(NAME ${bustub_test_name} COMMAND "${CMAKE_BINARY_DIR}/bin/bustub-sqllogictest" ${bustub_test_source} --verbose -d --in-memory)
    add_custom_target(${bustub_filename_wo_suffix}_test COMMAND "${CMAKE_BINARY_DIR}/bin/bustub-sqllogictest" "${bustub_test_source}" --verbose -d --in-memory)
    add_dependencies(${bustub_filename_wo_suffix}_test sqllogictest)
endforeach ()

add_dependencies(test-p3 sqllogictest)

# Must build sqllogictest before checking tests
add_dependencies(build-tests sqllogictest)
add_dependencies(check-tests sqllogictest)
