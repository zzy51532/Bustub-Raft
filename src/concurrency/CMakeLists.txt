add_library(
  bustub_concurrency
  OBJECT
  # lock_manager.cpp 原先不在源文件列表里（属于上游默认 DISABLE_LOCK_MANAGER 的历史遗留），
  # 已接入构建：现在它与 transaction_manager / watermark 一起编译，
  # 只要 config.h 不再定义 DISABLE_LOCK_MANAGER，2PL 锁与死锁检测就会真正生效。
  lock_manager.cpp
  transaction_manager.cpp
  transaction_manager_impl.cpp
  watermark.cpp)

set(ALL_OBJECT_FILES
  ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:bustub_concurrency>
  PARENT_SCOPE)
