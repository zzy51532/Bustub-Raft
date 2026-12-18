set(CHAOS_CLIENT_SOURCES chaos_client.cpp)
add_executable(chaos-client ${CHAOS_CLIENT_SOURCES})
target_link_libraries(chaos-client bustub)
