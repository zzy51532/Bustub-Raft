// 临时探针：验证 Windows SO_EXCLUSIVEADDRUSE 能否让后续 SO_REUSEADDR bind 失败。
#include <winsock2.h>
#include <ws2tcpip.h>
#include <cstdio>
#include <cstring>

static int bind_addr(int port, bool exclusive, bool reuse) {
  SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) {
    std::printf("socket failed err=%d\n", WSAGetLastError());
    return -1;
  }
  if (exclusive) {
    BOOL one = TRUE;
    if (setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&one), sizeof(one)) != 0) {
      std::printf("setsockopt EXCLUSIVE failed err=%d\n", WSAGetLastError());
    }
  }
  if (reuse) {
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&one), sizeof(one));
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<u_short>(port));
  inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
  if (bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
    std::printf("bind port=%d exclusive=%d reuse=%d -> FAIL err=%d\n", port, exclusive, reuse, WSAGetLastError());
    closesocket(s);
    return -1;
  }
  if (listen(s, 4) != 0) {
    std::printf("listen failed err=%d\n", WSAGetLastError());
  }
  std::printf("bind port=%d exclusive=%d reuse=%d -> OK\n", port, exclusive, reuse);
  return static_cast<int>(s);
}

int main() {
  WSADATA data;
  std::printf("WSAStartup=%d\n", WSAStartup(MAKEWORD(2, 2), &data));
  const int port = 28451;
  int holder = bind_addr(port, true, false);
  int reuse_binder = bind_addr(port, false, true);
  std::printf("=== holder=%d reuse_binder=%d (期望 holder>=0, reuse_binder<0)\n", holder, reuse_binder);
  if (holder >= 0) {
    closesocket(static_cast<SOCKET>(holder));
  }
  int after = bind_addr(port, false, true);
  std::printf("=== after close, reuse bind=%d (期望 >=0)\n", after);
  if (after >= 0) {
    closesocket(static_cast<SOCKET>(after));
  }
  return 0;
}
