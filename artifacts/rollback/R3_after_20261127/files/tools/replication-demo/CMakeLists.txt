set(REPLICATION_DEMO_SOURCES replication-demo.cpp)
add_executable(replication-demo ${REPLICATION_DEMO_SOURCES})
target_link_libraries(replication-demo bustub)
