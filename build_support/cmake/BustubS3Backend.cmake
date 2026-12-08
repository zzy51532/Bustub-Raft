#===----------------------------------------------------------------------===#
#
#                         BusTub
#
# BustubS3Backend.cmake
#
# P3：BUSTUB_ENABLE_S3=ON 时的真实 S3 客户端后端探测。
#
# 只从 `src/replication/CMakeLists.txt` 以 `include(BustubSchBackend)` 形式使用；
# 探测逻辑放在本模块里，避免把第三方 find_package 直接写在 replication 的 CMakeLists
# （Phase 6 的静态门禁 S4f 断言该文件不出现 AWS SDK 依赖；P3 用独立模块把
# "OFF 无依赖 / ON 显式依赖" 的边界表达清楚）。
#
# 规则（与 P3 需求一致，**不静默**）：
#   1. 优先 AWS SDK for C++（find_package(AWSSDK COMPONENTS s3)）；
#   2. 否则 libcurl（find_package(CURL)），由仓库内 SigV4 实现完成签名；
#   3. 两者都找不到 => message(FATAL_ERROR ...) 并在配置阶段明确提示需要 SDK/
#      curl 开发包与安装指引（绝不退化成占位、绝不"配置成功但不可用"）。
#
# 输入变量：
#   BUSTUB_ENABLE_S3            ON/OFF（由 replication/CMakeLists.txt 的 option 定义）
#
# 输出变量（在 include 者的作用域内可见）：
#   BUSTUB_S3_BACKEND           "AWSSDK" / "CURL" / ""（OFF）
#   BUSTUB_S3_BACKEND_SOURCES   后端实现源文件（相对 src/replication）
#   BUSTUB_S3_BACKEND_LIBS      链接库（IMPORTED target 或库路径）
#   BUSTUB_S3_BACKEND_INCLUDES  仅编译期 include 目录（SDK 头文件）
#   BUSTUB_S3_BACKEND_DEFINES   编译定义
#
#===----------------------------------------------------------------------===#

set(BUSTUB_S3_BACKEND "")
set(BUSTUB_S3_BACKEND_SOURCES "")
set(BUSTUB_S3_BACKEND_LIBS "")
set(BUSTUB_S3_BACKEND_INCLUDES "")
set(BUSTUB_S3_BACKEND_DEFINES "")

if (NOT BUSTUB_ENABLE_S3)
  return()
endif ()

# ---------------------------------------------------------------------------
# 1) 首选：AWS SDK for C++（aws-cpp-sdk-s3 + aws-cpp-sdk-core）
# ---------------------------------------------------------------------------
# 不通过 PATH 环境变量搜索第三方 SDK：WSL 会继承 Windows 的 PATH（如 Anaconda），
# 可能把 Windows 版 aws-sdk-cpp 误当成 Linux 依赖（其 config 甚至会直接报错）。
# 显式指定的 CMAKE_PREFIX_PATH / AWSSDK_DIR / CURL_*_DIR 仍然生效。
set(_bustub_s3_use_path_env ${CMAKE_FIND_USE_SYSTEM_ENVIRONMENT_PATH})
set(CMAKE_FIND_USE_SYSTEM_ENVIRONMENT_PATH FALSE)
find_package(AWSSDK COMPONENTS s3 QUIET)
set(CMAKE_FIND_USE_SYSTEM_ENVIRONMENT_PATH ${_bustub_s3_use_path_env})

set(BUSTUB_S3_AWS_FOUND FALSE)
if (TARGET AWS::aws-cpp-sdk-s3)
  set(BUSTUB_S3_AWS_FOUND TRUE)
  set(_bustub_s3_aws_libs AWS::aws-cpp-sdk-s3)
  if (TARGET AWS::aws-cpp-sdk-core)
    list(APPEND _bustub_s3_aws_libs AWS::aws-cpp-sdk-core)
  endif ()
  # 编译 s3_object_store_aws.cpp 需要 SDK 头文件；imported target 的 include dirs 只在
  # link 时传递，这里显式取出来给 bustub_replication 的 PRIVATE include dirs。
  foreach (_bustub_s3_aws_target IN ITEMS AWS::aws-cpp-sdk-s3 AWS::aws-cpp-sdk-core)
    if (TARGET ${_bustub_s3_aws_target})
      get_target_property(_bustub_s3_target_includes ${_bustub_s3_aws_target} INTERFACE_INCLUDE_DIRECTORIES)
      if (_bustub_s3_target_includes)
        list(APPEND _bustub_s3_aws_includes ${_bustub_s3_target_includes})
      endif ()
    endif ()
  endforeach ()
  list(APPEND _bustub_s3_aws_includes ${AWSSDK_INCLUDE_DIRS})
  if (_bustub_s3_aws_includes)
    list(REMOVE_DUPLICATES _bustub_s3_aws_includes)
  endif ()
elseif (AWSSDK_FOUND AND AWSSDK_LINK_LIBRARIES)
  # 兼容没有导出 AWS:: 别名 target 的旧 aws-sdk-cpp 安装。
  set(BUSTUB_S3_AWS_FOUND TRUE)
  set(_bustub_s3_aws_libs ${AWSSDK_LINK_LIBRARIES})
  list(APPEND _bustub_s3_aws_includes ${AWSSDK_INCLUDE_DIRS})
endif ()

if (BUSTUB_S3_AWS_FOUND)
  message(STATUS "BUSTUB_ENABLE_S3=ON: using AWS SDK for C++ backend (aws-cpp-sdk-s3)")
  set(BUSTUB_S3_BACKEND "AWSSDK")
  set(BUSTUB_S3_BACKEND_SOURCES "s3_object_store_aws.cpp")
  set(BUSTUB_S3_BACKEND_LIBS ${_bustub_s3_aws_libs})
  set(BUSTUB_S3_BACKEND_INCLUDES ${_bustub_s3_aws_includes})
  set(BUSTUB_S3_BACKEND_DEFINES "BUSTUB_S3_BACKEND_AWSSDK=1")
  return()
endif ()

if (AWSSDK_FOUND)
  message(STATUS "BUSTUB_ENABLE_S3=ON: AWSSDK found but the 's3' component is missing; trying libcurl")
endif ()

# ---------------------------------------------------------------------------
# 2) 回退：libcurl 开发包（仓库内实现 SigV4 签名 + HTTP 传输）
# ---------------------------------------------------------------------------
set(_bustub_s3_use_path_env ${CMAKE_FIND_USE_SYSTEM_ENVIRONMENT_PATH})
set(CMAKE_FIND_USE_SYSTEM_ENVIRONMENT_PATH FALSE)
find_package(CURL QUIET)
set(CMAKE_FIND_USE_SYSTEM_ENVIRONMENT_PATH ${_bustub_s3_use_path_env})

if (CURL_FOUND)
  message(STATUS "BUSTUB_ENABLE_S3=ON: using libcurl backend (in-tree SigV4 signer, curl ${CURL_VERSION_STRING})")
  set(BUSTUB_S3_BACKEND "CURL")
  set(BUSTUB_S3_BACKEND_SOURCES "s3_object_store_curl.cpp")
  if (TARGET CURL::libcurl)
    set(BUSTUB_S3_BACKEND_LIBS CURL::libcurl)
  else ()
    set(BUSTUB_S3_BACKEND_LIBS ${CURL_LIBRARIES})
  endif ()
  set(BUSTUB_S3_BACKEND_INCLUDES ${CURL_INCLUDE_DIRS})
  if (NOT BUSTUB_S3_BACKEND_INCLUDES AND CURL_INCLUDE_DIR)
    set(BUSTUB_S3_BACKEND_INCLUDES ${CURL_INCLUDE_DIR})
  endif ()
  set(BUSTUB_S3_BACKEND_DEFINES "BUSTUB_S3_BACKEND_CURL=1")
  return()
endif ()

# ---------------------------------------------------------------------------
# 3) 都没有：配置阶段显式失败（不静默、不降级为占位）
# ---------------------------------------------------------------------------
message(FATAL_ERROR
  "\n"
  "BUSTUB_ENABLE_S3=ON requires an S3 client SDK, but none was found.\n"
  "\n"
  "Need ONE of the following:\n"
  "  1) AWS SDK for C++ (preferred backend), with the s3 component:\n"
  "       find_package(AWSSDK COMPONENTS s3) must succeed.\n"
  "       Build/install aws-sdk-cpp (BUILD_ONLY=\"s3\"), then reconfigure with\n"
  "       -DCMAKE_PREFIX_PATH=<aws-sdk-cpp-install-prefix>\n"
  "       (or -DAWSSDK_DIR=<prefix>/lib/cmake/AWSSDK).\n"
  "  2) libcurl development headers (fallback backend; SigV4 implemented in-tree):\n"
  "       Debian/Ubuntu : sudo apt install libcurl4-openssl-dev\n"
  "       macOS         : brew install curl\n"
  "       Windows       : vcpkg install curl  (or build with curl headers)\n"
  "       then reconfigure (optionally -DCURL_INCLUDE_DIR=... -DCURL_LIBRARY=...).\n"
  "\n"
  "Do NOT enable this option expecting a placeholder: BUSTUB_ENABLE_S3=ON means a\n"
  "real network S3 adapter. Reconfigure with -DBUSTUB_ENABLE_S3=OFF (default) to\n"
  "keep the explicitly-unsupported placeholder (no SDK dependency, every operation\n"
  "fails with 'unsupported: ...').\n")
