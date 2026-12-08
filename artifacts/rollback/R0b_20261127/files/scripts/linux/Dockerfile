# 在 Linux 容器里构建并运行 BusTub + 复制 WAL
# 用法：
#   docker build -t bustub-linux -f scripts/linux/Dockerfile .
#   docker run --rm -p 18301-18303:18301-18303 bustub-linux
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential cmake ninja-build git ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . /src

RUN cmake -S /src -B /build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    && cmake --build /build -j"$(nproc)"

CMD ["/build/bin/replication-demo", "--base-port", "18301"]
