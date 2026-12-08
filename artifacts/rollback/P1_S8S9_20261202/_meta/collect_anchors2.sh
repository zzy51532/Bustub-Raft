#!/usr/bin/env bash
# P1-S9：补充锚点（wire 常量 / 帧 / codec 函数 / snapshot 函数 / 内部头）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1

echo "== wire_codec.cpp 结构 =="
grep -nE "^(constexpr|const |auto |void |bool |struct |class |enum |Message )|^static |^inline " src/replication/wire_codec.cpp | grep -E "kMagic|kProtocol|MsgType|ByteWriter|ByteReader|WriteFrame|ReadFrame|Encode|Decode|FillAppendEntries|SendAll|SendFrame" | head -40

echo
echo "== wire_codec.cpp 常量/帧 =="
grep -nE "kMagic|kProtocolVersion|kProtocolHello|kFrameHeader|constexpr .*=" src/replication/wire_codec.cpp | head -20

echo
echo "== wire_codec_internal.h 声明 =="
grep -nE "kMagic|kProtocolAs|constexpr|struct |auto WriteFrame|auto ReadFrame|FillAppendEntries" src/replication/wire_codec_internal.h | head -20

echo
echo "== socket_internal.h =="
grep -nE "using Socket|SendAll|CloseSocket|WaitReadable|SetNoDelay|SetNonBlocking|kInvalid" src/replication/socket_internal.h | head -20

echo
echo "== replica_server_internal.h =="
grep -nE "thread_local|Tls|Owner|tls_" src/replication/replica_server_internal.h | head -10

echo
echo "== raft_snapshot.cpp 函数 =="
grep -nE "^(auto|void) RaftNode::" src/replication/raft_snapshot.cpp

echo
echo "== tcp_transport.cpp 文件结构 =="
grep -nE "^===|^//===|^SocketHandle::|^auto SocketHandle::|^void SocketHandle::|^auto TcpTransport::|^void TcpTransport::|^TcpTransport::" src/replication/tcp_transport.cpp | head -50

echo
echo "== RaF 段横幅 =="
grep -nE "^//==|^// [A-Za-z0-9].*" src/replication/raft_node.cpp | head -20

echo
echo "== 测试文件数 =="
ls test/recovery/*.cpp | wc -l; ls test/replica/*.cpp | wc -l
