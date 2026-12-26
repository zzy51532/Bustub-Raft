cmake_minimum_required(VERSION 3.16)
project(http_load_gen LANGUAGES CXX)

find_package(Threads REQUIRED)

add_executable(http-load-gen http_load_gen.cpp)
target_compile_features(http-load-gen PRIVATE cxx_std_17)
target_link_libraries(http-load-gen PRIVATE Threads::Threads)
