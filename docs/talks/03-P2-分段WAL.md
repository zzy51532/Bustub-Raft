# 讲解稿 03 · P2：分段 WAL 与整段回收

> **时长**：12 分钟（可压到 4 分钟，见 §5）
> **受众**：关心磁盘增长、压缩、恢复速度的人
> **对应主文档**：§6（P2）、附录 D、附录 M.3
> **开场前打开**：`src/replication/wal_log.cpp`、`wal_log.h`、`wal_storage.h`

---

## 0. 开场（25 秒）

> “P0 的 WAL 是单个文件：越写越大，压缩时要整体重写，重写期间写被阻塞。
> P2 把它改成按 `start_index` 分段的目录 + 一个 `CURRENT` manifest：
> 回收变成 unlink 整段，恢复只读快照之后的段，回退只截目标段。”

一句话钩子：**“回收不是重写，是删除。”**

---

## 0.5 三分钟项目介绍（面试口气）

**定位**：P2 把 WAL 从“一个越写越大的文件”变成“可回收、可回退、可恢复的段链”。

**为什么需要**：单文件 WAL 有两个硬伤：日志无限增长；冲突回退只能重写整个文件。快照能截断前缀，但磁盘上仍然需要一个能“整段删除、只截最后一段”的结构。

**我具体做了五件事**：

- **段命名与 manifest**：`wal-<start_index>.log`，段名带起始下标；`CURRENT` 只缓存 base 和段列表，恢复以目录扫描为准，manifest 写一半也不会丢日志。
- **懒切段**：写之前判满，满了才 `Rotate`，不产生空段；段数约等于 `ceil(条数/每段条数)`，运维看文件数能对上账。
- **恢复**：全段扫描、跳过 `<= base` 的记录；只有最后一段允许截断 torn tail，中间段缺段/CRC 错误直接 FENCE。
- **回收**：GC 只删整段，不重写活动段；`RewindTo` 只定位目标段、截断该段、删后续段，不碰前面的段。
- **批量落盘**：`AppendBatch` 把整批记录拼进 buffer，段内一次 `fwrite+fflush+fsync`，跨段每段一次；`fsync_count_` 按 flush 计，不再按记录计。

**怎么证明**：`wal_log_test` 23 个用例（切段、重开、整段回收、段内回退、尾段截断、中间段拒绝），以及崩溃矩阵 S 类“快照/段回收”点位。

**边界**：段大小默认 64 MiB，没有段内偏移索引，按 index 查要扫段；GC 只回收整段，目标段只截断不重写；跨段回退仍要扫段头。

**如果只给 1 分钟**：P2 的核心是“回收不是重写，是删除；恢复不是跳过，是拒绝坏段”。

---

## 1. 一张图（板书）

```text
<data-dir>/
  CURRENT                      # version / base_index / segment 列表（提示）
  wal-000000001.log            # 段头 20B + 记录…
  wal-000000031.log
  wal-000000061.log            # 活动段（FILE* active_ 指向它）
```

下标是隐式的：段内第 j 条 = `start_index + j`，没有索引表。

---

## 2. 讲解卡片

### 卡 1 · 为什么分段（1 分钟）

- **口播**：
  > “单文件的问题不是‘大’，而是‘压缩要整体重写’：重写 O(日志)、阻塞写、崩溃窗口大。
  > 分段之后：回收 = 删整段；恢复 = 只读尾部；段名自带起始下标。”
- **板书**：`重写 O(log) → unlink O(1) 段`

### 卡 2 · 磁盘格式（1 分钟）

- **代码**：`wal_log.cpp:342-381`；M.3.6
- **口播**：
  > “段头 20 字节：magic `WLS1`、version、start_index、base_term、CRC。
  > 记录格式和单文件完全一样（24B 头 + payload + CRC），所以两种实现共用编解码。”
- **追问**：base_term 现在有实际用途吗？→ 预留；读端目前只依赖 start_index。

### 卡 3 · `Open` 三步：目录 → manifest → 扫描（1.5 分钟）

- **代码**：`wal_log.cpp:117-153`；M.3.3
- **口播**：
  > “先建目录；有 manifest 就只读 `base_index`；然后**以目录扫描为准**重建段列表。
  > 这样 manifest 写一半崩了也不会丢日志——最坏是 base 旧一点，多恢复一些记录。”
- **板书**：`manifest 只信 base_index；段列表信磁盘`

### 卡 4 · `ScanDirectory`：只有最后一段允许截断（1.5 分钟）

- **代码**：`wal_log.cpp:232-260`；M.3.4
- **口播**：
  > “扫描时只有最后一段允许‘坏尾截断’；中间段坏了直接拒绝启动。
  > 悄悄丢一段日志，恢复出来的状态一定是错的，宁可不可用。”
- **板书**：`last segment → truncate；middle → refuse`

### 卡 5 · `ScanSegmentFile`：CRC 与截断边界（1.5 分钟）

- **代码**：`wal_log.cpp:287-335`；M.3.5
- **口播**：
  > “逐条读 24B 头、payload、CRC；offset 只在完整记录后前进。
  > 允许截断时把文件截到最后一条完整记录并 fsync，下次从干净边界开始。”
- **追问**：为什么不跳过坏记录？→ 后面的字节不可信，跳过等于把垃圾当记录。

### 卡 6 · 懒切段：写之前判断（1 分钟）

- **代码**：`wal_log.cpp:425-432`；M.3.7
- **口播**：
  > “当前段满没满是在‘写之前’判断的：满了先换新段再写。
  > 这样不会留下空的下一个段，段数 = ceil(条数/每段条数)，运维看文件数就能对账。”
- **板书**：`full? → Rotate → write`

### 卡 7 · 整批 write + fsync，manifest 不随记录刷（1.5 分钟）

- **代码**：`wal_log.cpp` 的 `AppendBatch`；M.3.8
- **口播**：
  > “`WalWriter` 先在 500µs 窗口合并上层任务，`WalLog::AppendBatch` 把整批记录拼进 buffer：
  > 段内一次 write+fsync，跨段才每段多一次；manifest 不随记录同步——
  > 它只缓存 base_index，段列表恢复时重扫。这样既摊薄了 fsync，也省掉每条一次 manifest fsync。”
- **追问**：manifest 的 segment 行过时怎么办？→ 恢复时不使用它，只用于排障。

### 卡 8 · `Rotate` 的顺序（1 分钟）

- **代码**：`wal_log.cpp:467-479`；M.3.9
- **口播**：
  > “关旧段 → 用旧段起点+条数算新段起点 → 建新段（段头 fsync）→ 写 manifest → 刷目录。
  > 每一步崩溃，恢复时要么看到旧段、要么看到完整新段。”
- **板书**：`close → create(new_start) → manifest → dir fsync`

### 卡 9 · 回收：`TruncateBefore`（1.5 分钟）

- **代码**：`wal_log.cpp:624-650`；M.3.11
- **口播**：
  > “回收只删‘非活动且 end_index ≤ index’的整段；活动段永远保留。
  > 同时把 base_index 推到 index——能被回收就说明已经进快照了。”
- **板书**：`end ≤ index && !active → unlink`；`base_index = max(base, index)`

### 卡 10 · 重置：`Reset` / `ResetAtBase` 链（1 分钟）

- **代码**：`wal_log.cpp:606-620`、`wal_writer.cpp:123/219-229`；M.3.12
- **口播**：
  > “安装快照/压缩时走 `WalWriter::ResetAtBase`：任务里先 SetBaseIndex 再 Reset，
  > 新段从 base+1 开始。顺序很重要：base 没设就 Reset，下标会整体错位。”
- **板书**：`SetBaseIndex(base) → Reset() → CreateSegment(base+1)`

### 卡 11 · 回退：段内截断（2 分钟，P2 收尾的重点）

- **代码**：`wal_log.cpp:503-604`；M.3.13、M.3.14
- **口播**：
  > “冲突回退保留前 N 条：先重扫每段真实条数，定位目标段，只对目标段 ftruncate 到记录边界，
  > 后面的段整段删。**前面的段一个字节都不动**——之前是‘Reset + 重写全部保留记录’。”
- **板书**：`定位段 → 只截该段 → 删后续 → 保留前缀不变`
- **追问**：怎么证明前面的段没被重写？→ 测试断言文件大小/路径前后一致。

### 卡 12 · 指标与兼容（1 分钟）

- **代码**：`wal_log.cpp:652`、`wal_file.h`；M.3.15、M.3.16
- **口播**：
  > “`tracked_bytes_/tracked_segments_` 是原子量，HTTP 线程读它们不会和切段竞争；
  > `WalFile` 也实现同一个 `WalStorage` 接口，单文件用于测试/兼容，不重写 GC 相关函数。”
- **追问**：两种实现怎么切换？→ daemon 里 `--data-dir` 用 WalLog，`--wal` 用 WalFile。

---

## 3. 常见追问

| 追问 | 答法 |
|---|---|
| “段大小怎么定？” | 默认 64MiB / 100 万条；越大恢复越慢但文件少；`--segment-bytes` 可调 |
| “为什么 manifest 不写记录数？” | 记录数以扫描为准，避免第一条过时数字骗人；每条都写太贵 |
| “回收会丢数据吗？” | 只删 `end ≤ snapshot_index` 的段；活动段永远保留；快照更旧则拒绝启动 |
| “段边界崩溃怎么办？” | Rotate 先建新段（段头 fsync）再改 manifest；crash_matrix 覆盖段边界 |
| “回退为什么还是 O(n)？” | 只读 24B 头定位，不读 payload/不重写；冲突回退不频繁 |
| “和 etcd 的 WAL 比？” | 思路相同（段文件+manifest）；我们额外做了段内回退和原子指标 |

---

## 4. 5 分钟精简路线

讲 **卡 1 → 2 → 3/4 → 6 → 9 → 11**：

> “分段让回收变成 unlink；扫描以磁盘为准；只有最后一段可截断；懒切段保证段数可对账；
> 回收只删整段；回退只截目标段。”

---

## 5. 收尾与过渡（20 秒）

> “分段解决‘磁盘随写入增长’，但快照内容还是日志前缀——快照大小等于日志。
> P3 把状态机抽出来，快照只存状态；落后副本用 64KiB 分块安装。”

---

## 6. 动手验证

```bash
./build-linux/test/wal_log_test --gtest_brief=1   # 15 项
ls build-linux/../tmp 2>/dev/null || true
# 关键用例：
./build-linux/test/wal_log_test --gtest_filter='WalLogTest.RewindToOnlyTruncatesAffectedSegment'
./build-linux/test/wal_log_test --gtest_filter='WalLogTest.TruncateBeforeDeletesWholeSegments'
./build-linux/test/wal_log_test --gtest_filter='WalLogTest.CorruptMiddleSegmentIsRejected'
```
