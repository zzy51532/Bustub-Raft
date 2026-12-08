set(SQL_CLIENT_SOURCES main.cpp)
add_executable(bustub-sql-client ${SQL_CLIENT_SOURCES})
target_link_libraries(bustub-sql-client bustub)
