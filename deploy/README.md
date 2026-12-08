# 部署与运维（P4）

这里放的是**可以照着做**的部署材料：systemd unit、K8s StatefulSet、以及一套
从进程外部验收的脚本（`scripts/linux/verify_p4.sh`）。

## 0. 先确认版本与配置

```bash
replicationd --version
# replicationd 0.4.0 (protocol v4)

replicationd --config /etc/replicationd/config --check-config
# replicationd: config ok (node=0 port=7000 peers=3 wal=segmented snapshot=v2)
```

`--check-config` 会：校验端口/节点 id/peers、创建并探测目录可写、检查快照与 WAL 配置是否自洽。
**建议把它放进 systemd 的 `ExecStartPre` 或 K8s 的 initContainer**，别等到第一次写盘才发现目录不可写。

## 1. systemd（单机 3 进程 / 或每机 1 进程）

```bash
install -m 0755 build/bin/replicationd /usr/local/bin/replicationd
useradd --system --home /var/lib/replicationd --shell /usr/sbin/nologin replication
install -d -o replication -g replication /var/lib/replicationd /etc/replicationd

cp deploy/systemd/replicationd.service /etc/systemd/system/
cp deploy/systemd/config.example /etc/replicationd/config
# 每个节点改 node_id / port / peers

systemctl daemon-reload
systemctl enable --now replicationd
journalctl -u replicationd -f        # --log-json 时是一行一个 JSON
```

- 停止：`systemctl stop replicationd` 发 SIGTERM；进程会
  `StopRaft → Stop(监听/连接) → 排空组提交 → exit 0`（`TimeoutStopSec=30`）。
- 重启：`systemctl restart` 会先走同一条停机路径，再重新恢复（快照 + WAL 尾部）。
- 只读根文件系统：unit 里 `ProtectSystem=strict` + `ReadWritePaths=/var/lib/replicationd`，
  所以 **数据/快照/硬状态三类路径都必须在 `/var/lib/replicationd` 下**。

## 2. Kubernetes

```bash
# 先把 replicationd 打进镜像（镜像里需要有 /usr/local/bin/replicationd）
kubectl apply -f deploy/k8s/service.yaml
kubectl apply -f deploy/k8s/statefulset.yaml
kubectl rollout status statefulset/replication
```

- **headless Service + `publishNotReadyAddresses`**：节点之间靠
  `replication-<i>.replication.<ns>.svc.cluster.local:<7000+i>` 互相访问；
  `--peers i:host:port` 里带主机名（P4 给 `TcpTransport` 加了 DNS 解析）。
- **每个 Pod 一个 PVC**（`volumeClaimTemplates`），挂到 `/var/lib/replicationd`。
- **探针**：`/readyz`（有 leader 才 200）做 readiness，`/healthz` 做 liveness；
  监控端口和 Raft 端口分开（`--metrics-port 9100`）。
- **PDB `minAvailable: 2`**：节点维护/滚动升级最多打掉 1 个副本。
- **滚动升级**：`kubectl rollout restart statefulset/replication`。
  StatefulSet 默认从大到小滚，leader 可能被换掉一次；Raft 会重新选主，
  客户端重试即可（`Propose` 返回的 `leader_id` 就是重试目标）。
- 版本不兼容时：先确认所有 Pod 都能通过 `--version` 报同一个 protocol version；
  状态查询的尾部字段是"有就读、没有就用默认值"，滚动期间新旧混跑不会挂。

## 3. 备份 / 恢复演练

一个节点的全部持久状态 = 两个目录 + 一个文件：

```
<data_dir>/CURRENT + wal-*.log        # 分段 WAL
<snapshot_dir>/snap-<index>/...       # 快照世代（保留 2 代）
<hard_state>                          # term / voted_for
```

演练（脚本里已自动化，见 `verify_p4.sh` 第 6 步）：

```bash
systemctl stop replicationd                     # 或 kubectl delete pod（先等 PDB 允许）
cp -a /var/lib/replicationd/wal      /backup/wal
cp -a /var/lib/replicationd/snapshot /backup/snapshot
cp -a /var/lib/replicationd/hard_state /backup/hard_state

# 从备份起一个单节点，验证日志能读到
replicationd --id 0 --port 7600 --peers 0:7600 \
  --data-dir /backup/wal --snapshot-dir /backup/snapshot --hard-state /backup/hard_state
raftctl --port 7600 --status
```

注意：恢复出来的是**日志**；`commit_index` 不落盘（Raft 语义），单节点恢复后
需要一次新提案把当前任期的提交点推进，旧尾部才会被 Apply。

## 4. 验收脚本

```bash
bash scripts/linux/verify_p4.sh 21000
```

它按顺序验：

1. `--check-config` 拒绝坏配置（metrics 端口与 Raft 端口相同）；
2. 3 节点起来、提交 20 条、全部副本追平；
3. `SIGTERM` follower → 退出码 0、日志里有 `shutdown_complete`、重启后 20 条还在；
4. `kill -9` leader → 记录重新选主耗时（本机实测 ~0.9s）；
5. 滚动重启 3 个节点，全程有 leader，重启后继续提交；
6. 备份恢复：从 node0 的数据目录副本起单节点，日志条数对得上。

## 5. 已知限制（部署前必读）

- 目前 `Propose` 只接受 leader；客户端要自己做"找 leader → 重试"（`raftctl` 就是这么做的）。
- 没有 mTLS/认证：默认只绑 `127.0.0.1`；跨机必须显式 `--bind 0.0.0.0`，并自己加网络层隔离。
- 快照发送是同步的：大状态机会拖慢心跳，见设计文档 §5.8 的欠债清单。
- 磁盘满没有"只读降级"：写失败会累加 `raft_persist_errors`，建议对该指标告警。
