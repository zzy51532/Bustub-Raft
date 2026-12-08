add_subdirectory(murmur3)
add_subdirectory(libpg_query)

set(gtest_force_shared_crt ON CACHE BOOL "" FORCE) # don't override our compiler/linker options when building gtest
add_subdirectory(googletest)

add_subdirectory(fmt)

# linenoise 是 POSIX 行编辑器（依赖 termios.h），Windows 上不编译；
# tools/shell 在 Windows 上走 --disable-tty 的 std::getline 回退路径。
if(NOT WIN32)
  add_subdirectory(linenoise)
endif()

set(FORT_ENABLE_TESTING OFF CACHE INTERNAL "")
add_subdirectory(libfort)

add_subdirectory(argparse)

add_subdirectory(utf8proc)

add_subdirectory(backward-cpp)

add_subdirectory(readerwriterqueue)
