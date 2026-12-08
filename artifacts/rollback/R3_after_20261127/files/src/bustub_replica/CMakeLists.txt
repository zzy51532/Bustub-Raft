add_library(
  bustub_sql_replica
  OBJECT
  sql_command.cpp
  bus_tub_storage_engine.cpp
  sql_replica_service.cpp
  sql_state_machine.cpp)

set(ALL_OBJECT_FILES
  ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:bustub_sql_replica>
  PARENT_SCOPE)
