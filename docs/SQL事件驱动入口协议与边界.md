# SQL 事件驱动入口：协议、背压与生命周期

> 对应实现：[sql_ingress_server.h](../src/include/replication/sql_ingress_server.h)、[sql_ingress_server.cpp](../src/replication/sql_ingress_server.cpp)、[sql_ingress_reactor.cpp](../src/replication/sql_ingress_reactor.cpp)、[sql_ingress_internal.h](../src/replication/sql_ingress_internal.h)。
>
> 本文承接原先放在 `sql_ingress_server.h` 文件头中的完整契约说明；头文件只保留摘要和指向本文的链接。内容已按 2026-12-29 的当前实现核对。

## 1. 定位与启用

- `SqlIngressServer` 是可选的“事件驱动 SQL 入口”，**默认关闭**；`ReplicaServer` 只有在 `sql_ingress_port > 0` 时才创建并启动它，也可以单独构造用于测试。
- 单个 Linux **epoll reactor** 线程独占 listener、epoll、eventfd、全部连接、输入/输出缓冲与截止时间，并负责 SQL 帧解析和应答编码；`SqlHandler` 提交给有界 `ThreadPool`（`worker_threads` 个 worker）执行，因为 handler 可能在 Raft 共识上阻塞。
- Raft 对端 RPC **仍只走原有主端口/阻塞路径**；本入口只接收 SQL 客户端帧，不接受 Raft 对端或管理 RPC，也不把任何帧路由到 Raft。
- 仅 Linux epoll 后端可用；其他平台调用 `Start()` 会返回 `false` 并写入明确 error（当前实现为 `sql ingress requires Linux epoll (unsupported platform)`），不会留下线程或 fd。
- 组件支持 `Start→Stop→Start`（`Stop()` 后再次 `Start()`）；它所属的 `ReplicaServer` 本身仍是一次性生命周期（`Stop()` 后不可重启）。

## 2. 配置项与夹取范围

构造时拷贝 `SqlIngressOptions` 并夹取到安全区间：

| 字段 | 允许范围 | 默认值 | 说明 |
|---|---|---:|---|
| `worker_threads` | `[1, 64]` | `4` | 有界线程池的 worker 数 |
| `max_pending_tasks` | `>= 1` | `128` | 只限制尚未开始的排队任务；正在执行的不计入 |
| `max_connections` | `>= 1` | `128` | 超出的新连接按 `kBusy` 背压拒绝 |
| `read_timeout_ms` | `[1 ms, 24 h]` | `3000` | 每帧固定读预算 |
| `write_timeout_ms` | `[1 ms, 24 h]` | `3000` | 应答入队后的固定写预算 |
| `bind_address` | IPv4 字面量，或空 / `"0.0.0.0"` | `"127.0.0.1"` | 空或 `"0.0.0.0"` 表示监听所有 IPv4 地址；其他值必须是合法 IPv4 字面量 |

端口必须是 `1..65535`。handler 为空时运行期按异常处理（返回 `sql ingress handler error\n` 错误）。

## 3. 接入协议与帧处理

本入口的 wire 行为与 `replica_server_serve.cpp` 的 `ServeConnection` 逐条一致：帧头 magic/version、长度上限与 `wire_codec.cpp` 相同；版本状态、错误文案及 v1/v2 编解码布局也保持一致。

- 帧头校验使用 12 字节帧头；magic、协议版本或声明的 body 超过单帧 **8 MiB** 上限时直接拒绝，不按声明的长度分配内存。
- **鉴权**：构造时提供非空 `auth_token` 时，每条连接的第一帧必须是合法 `kAuth`，并用常量时间比较；失败或畸形时直接关闭连接、不给应答。`auth_token` 为空时连接初始即为已认证状态，此时 `kAuth` 是意外帧并导致关闭。
- **帧类型白名单**：认证后只接受 `kProtocolHello`（版本协商）和 `kSqlQuery`（legacy v1 或协商后的 v2）。任何其他帧类型（Raft 对端 RPC、管理 RPC、重复 `kAuth` 等）都直接关闭连接，绝不路由到 Raft。
- **版本与错误**：版本状态、错误文案、v1/v2 编解码布局与 `ServeConnection` 完全一致；畸形帧或版本不匹配会先返回明确错误，再关闭连接。handler 返回的 `protocol_version` 由本入口按该连接的协商版本覆写；handler 的其余语义仍与 `ReplicaServer::HandleSql` 相同（leader/follower、term、错误文案等）。
- 已完整读入并分发的帧（`kAuth`、`kProtocolHello`、`kSqlQuery`）计入 `RequestCount()`；因帧头校验被拒的字节不计入。

## 4. 线程、背压与超时语义

### 4.1 单连接顺序与工作池

- reactor 独占连接、输入/输出缓冲与截止时间；`SqlHandler` **永远不在 reactor 或调用线程上执行**，而是提交给 `ThreadPool`（有界工作池）。
- 每个连接同一时刻最多只有 **一个在途 SQL 帧**；在途期间不读取下一帧。内核里已到达的流水线字节留到本帧应答发完后，再继续解析，从而保证连接内顺序与连接级版本状态一致。
- `ThreadPool` 最多跟踪 `max_pending_tasks` 个尚未开始的排队任务；正在执行的任务不计入该上限。

### 4.2 背压、异常与超限

- **工作池队列满 / 线程池已停止**：不阻塞 reactor，立即按该连接当前版本编码一个 `kSqlQueryReply`，内容为 `success=false`、`error="sql ingress busy\n"`，随后关闭连接；`BusyCount()` 增加。若还没成功入队，也释放预占的 queued 计数。
- **handler 抛异常**：worker 不会被杀死；返回 `success=false`、`error="sql ingress handler error\n"`，连接保持可用。
- **应答过大**：应答体上限为 8 MiB（与单帧 body 上限一致）；handler 返回的应答超过上限时，替换为合法的错误应答 `success=false`、`error="sql reply too large\n"`，连接保持可用。
- **连接数达到 `max_connections`**：新连接按主监听路径的背压语义处理，尽力以非阻塞方式发送 `kBusy`（body 为 `{u8 1}`）后关闭，`RejectedCount()` 增加；该新连接不计入被跟踪连接集合。

### 4.3 超时、对端断开与缓冲区

- 每帧有固定的 `read_timeout_ms` 读预算，起点为：accept 成功、上一帧处理完、或上一应答写完后；慢速滴灌不会续期该项预算。
- 应答入队后开始固定的 `write_timeout_ms` 写预算；部分写不会续期。
- handler 在途期间不设读写截止时间：不会因为 handler 慢而断开连接。reactor 仍持续观察对端的 EOF/RST；若客户端在 handler 运行期间断开，连接会被及时清理，迟到的 handler 结果按连接 token 丢弃。
- 超时、EOF、读/写错误、对端重置或写失败都会关闭连接并释放缓冲。
- 每连接输出只保留一个待写应答帧，最大为 `8 MiB + 12 字节帧头`；空闲时不注册 `EPOLLOUT`；eventfd 唤醒计数每次排空，避免忙轮询；listen backlog 为 128。

## 5. 生命周期与线程归属

- `Start()` 在 Linux 上创建 epoll 实例、eventfd、非阻塞 listener、有界 `ThreadPool` 和 reactor 线程；失败返回 `false` 并写 error（包括绑定失败、地址非法、端口非法、非 Linux、无法建线程等），且不残留线程或 fd。
- 已运行时再次 `Start()` 返回 `false`（错误文案包含 `sql ingress already running on port ...`）。
- `Start()` 失败不留线程/fd；`Stop()` 可从外部线程调用且幂等：先置停止标志并写 eventfd 唤醒 reactor，join reactor 线程（其退出时销毁 `ThreadPool`：丢弃排队任务、等待正在执行的 handler 结束并 join 所有 worker），再关闭全部连接、listener、epoll 实例和 eventfd。因此 `Stop()` 的耗时上界主要是正在执行的 handler 的剩余时间，而不是读/写超时。组件支持 `Start → Stop → Start`。
- **不要从本对象的 reactor 线程或 handler 所在 worker 线程中同步调用 `Stop()` 或析构**：这两类线程内调用只登记停止请求并立即返回，由之后外部线程的 `Stop()`/析构完成 join。对象本身只能由外部线程析构。`SqlHandler` 必须线程安全（可被多个 worker 并发调用）；`ReplicaServer` 传入的 `HandleSql` 满足这一点。
- `ReplicaServer` 在 `Stop()` 中先停本入口，再拆主监听/worker，保证 handler 捕获的 `this` 及其依赖在回调全部结束后才失效。

## 6. 观测口径

`RequestCount()`、`BusyCount()`、`RejectedCount()` 等只统计本入口自身的帧或背压计数，不会回填到 `ReplicaServer::RequestCount()`/`Stats()`；主端口计数器语义保持不变。

- `RejectedCount()`：因 `max_connections` 背压被 `kBusy` 拒绝的连接数，累计统计（含 `Start → Stop → Start` 全程）。
- `BusyCount()`：因工作池队列满或已停止而返回 `sql ingress busy\n` 的次数。
- `RequestCount()`：已完整读入并分发的帧数（含 `kAuth`/`kProtocolHello`/`kSqlQuery`；不含被帧头校验拒绝的字节）。
- `ConnectionCount()`：当前被跟踪的连接数（仅运行中的入口；`Stop()` 后为 0）。
- `QueuedHandlerTasks()` / `RunningHandlers()`：已成功提交等待 worker 的任务数 / 正在 worker 上执行的 handler 数（运行中有效；`Stop()` 后为 0）。

## 7. 实现分布

- `sql_ingress_server.h`：公开 API、选项和指标访问器；只保留摘要与本文链接。
- `sql_ingress_server.cpp`：构造/析构、`Start`/`Stop`、选项夹取与 Linux 资源生命周期。
- `sql_ingress_reactor.cpp`：epoll reactor、连接/缓冲管理、帧解析与协议状态机。
- `sql_ingress_internal.h`：reactor 与公开 API 共享的内部类型。
