set(BUSTUB_PITR_SOURCES main.cpp pitr_restore.cpp)

add_executable(bustub-pitr ${BUSTUB_PITR_SOURCES})
target_link_libraries(bustub-pitr bustub)

# Phase 7 P2b：CLI 内核自测（自造 file:// 归档；覆盖 index/time、缺 timeline、
# 坏归档、--force 等场景）。不依赖 gtest，默认随 tools 一起构建。
add_executable(bustub-pitr-test pitr_test.cpp pitr_restore.cpp)
target_link_libraries(bustub-pitr-test bustub)
add_test(NAME bustub-pitr-test COMMAND bustub-pitr-test)
