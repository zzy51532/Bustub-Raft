set(SHELL_SOURCES shell.cpp)
add_executable(shell ${SHELL_SOURCES})

# linenoise 只在 POSIX 上可用（依赖 termios.h）。Windows 上不链接它，
# shell.cpp 会用 BUSTUB_NO_LINENOISE 宏切到 std::getline 回退路径。
if(WIN32)
  target_link_libraries(shell bustub argparse utf8proc)
  target_compile_definitions(shell PRIVATE BUSTUB_NO_LINENOISE)
else()
  target_link_libraries(shell bustub bustub_linenoise argparse utf8proc)
endif()

set_target_properties(shell PROPERTIES OUTPUT_NAME bustub-shell)
