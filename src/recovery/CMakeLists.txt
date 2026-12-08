add_library(
  bustub_recovery
  OBJECT
  # checkpoint_manager.cpp 原先不在源文件列表里（上游默认 DISABLE_CHECKPOINT_MANAGER 的历史遗留），
  # 已接入构建；只要 config.h 不再定义 DISABLE_CHECKPOINT_MANAGER，检查点就会真正生效。
  checkpoint_manager.cpp
  log_manager.cpp
  log_recovery.cpp)

set(ALL_OBJECT_FILES
  ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:bustub_recovery>
  PARENT_SCOPE)
