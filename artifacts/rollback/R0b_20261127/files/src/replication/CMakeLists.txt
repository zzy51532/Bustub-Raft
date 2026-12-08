add_library(
  bustub_replication
  OBJECT
  replicated_wal.cpp
  raft_node.cpp
  tcp_transport.cpp
  wal_file.cpp
  wal_log.cpp
  hard_state.cpp
  wal_writer.cpp
  snapshot_file.cpp
  snapshot_store.cpp
  state_machine_host.cpp
  snapshot_service.cpp
  metrics.cpp
  http_server.cpp
  config.cpp
  startup.cpp
  log.cpp
  file_util.cpp
  wal_record.cpp
  fault_injection.cpp)

set(ALL_OBJECT_FILES
  ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:bustub_replication>
  PARENT_SCOPE)
