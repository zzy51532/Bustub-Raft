set(RAFTCTL_SOURCES raftctl.cpp)
add_executable(raftctl ${RAFTCTL_SOURCES})
target_link_libraries(raftctl bustub)
