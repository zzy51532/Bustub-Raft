set(SQL_REPLICA_SOURCES main.cpp options.cpp)
add_executable(bustub-replica ${SQL_REPLICA_SOURCES})
target_link_libraries(bustub-replica bustub)
