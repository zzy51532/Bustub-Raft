#include <gtest/gtest.h>

#include <type_traits>

#include "replication/client_transport.h"
#include "replication/faulty_raft_transport.h"
#include "replication/in_memory_raft_transport.h"
#include "replication/raft_transport.h"
#include "replication/tcp_client_transport.h"
#include "replication/tcp_transport.h"

namespace bustub::replication {
namespace {

class FakeRaftTransport final : public RaftTransport {
 public:
  auto SendAppendEntries(int peer, const AppendEntriesRequest &, AppendEntriesReply *) -> bool override {
    last_peer = peer;
    return true;
  }
  auto RequestVote(int peer, const RequestVoteRequest &, RequestVoteReply *) -> bool override {
    last_peer = peer;
    return true;
  }
  auto InstallSnapshotChunk(int peer, const SnapshotChunkRequest &, SnapshotChunkReply *) -> bool override {
    last_peer = peer;
    return true;
  }
  auto InstallSnapshot(int peer, const SnapshotRequest &, SnapshotReply *) -> bool override {
    last_peer = peer;
    return true;
  }
  void SetNetworkFaults(int, const NetworkFaults &) override {}
  void ClearNetworkFaults() override {}
  auto DroppedCount() const -> std::uint64_t override { return 0; }

  int last_peer{-1};
};

}  // namespace

TEST(TransportPortTest, TcpTransportImplementsRaftTransport) {
  static_assert(std::is_base_of_v<RaftTransport, TcpTransport>);
  static_assert(std::is_base_of_v<RpcMetricsPort, TcpTransport>);
  static_assert(std::is_base_of_v<ClientTransport, TcpClientTransport>);
}

TEST(TransportPortTest, FakeRaftTransportIsUsableThroughPort) {
  FakeRaftTransport fake;
  RaftTransport *port = &fake;
  AppendEntriesReply append_reply;
  EXPECT_TRUE(port->SendAppendEntries(2, AppendEntriesRequest{}, &append_reply));
  EXPECT_EQ(fake.last_peer, 2);
  EXPECT_EQ(port->DroppedCount(), 0U);
}

TEST(TransportPortTest, InMemoryTransportRecordsCalls) {
  InMemoryRaftTransport transport;
  RaftTransport *port = &transport;
  AppendEntriesReply reply;
  EXPECT_TRUE(port->SendAppendEntries(1, AppendEntriesRequest{}, &reply));
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(transport.append_calls, 1);
}

TEST(TransportPortTest, FaultyProxyDropsPartition) {
  InMemoryRaftTransport inner;
  FaultyRaftTransport faulty{&inner, 3};
  NetworkFaults partition;
  partition.partition = true;
  faulty.SetNetworkFaults(1, partition);
  AppendEntriesReply reply;
  EXPECT_FALSE(faulty.SendAppendEntries(1, AppendEntriesRequest{}, &reply));
  EXPECT_EQ(faulty.DroppedCount(), 1U);
  EXPECT_EQ(inner.append_calls, 0);

  EXPECT_TRUE(faulty.SendAppendEntries(2, AppendEntriesRequest{}, &reply));
  EXPECT_EQ(inner.append_calls, 1);
}

}  // namespace bustub::replication
