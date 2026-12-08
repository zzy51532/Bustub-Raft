set(LINCHECK_SOURCES lincheck.cpp)
add_executable(lincheck ${LINCHECK_SOURCES})
target_link_libraries(lincheck bustub)
