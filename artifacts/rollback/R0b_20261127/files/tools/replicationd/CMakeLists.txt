set(REPLICATIOND_SOURCES replicationd.cpp)
add_executable(replicationd ${REPLICATIOND_SOURCES})
target_link_libraries(replicationd bustub)
