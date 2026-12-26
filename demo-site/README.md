# 系统有效性证明 + 本地演示台

`demo-site/` 是仓库的浏览器展示页：前半部分保留数据流、证据指标、28 崩溃点矩阵、PITR 示意、故障语义与边界；新增 **00 / DEMO LAUNCHER** 区块，把 `scripts/demo/` 的七套演示脚本直接接进页面。

## 电商并发演示页（ecommerce.html）

`ecommerce.html` 是独立的电商并发证据页（`ecommerce.css`、`ecommerce.js`、`data/ecommerce-showcase.js` / `.json`），不依赖运行按钮或 `/api/*`：直接双击 `ecommerce.html`，或在仓库根目录 `python3 -m http.server 8080` 后打开 `http://127.0.0.1:8080/demo-site/ecommerce.html` 均可。首页 hero 与 `#ecommerce-showcase` 卡片提供入口。

- 内容：订单事件数据流与 220 事件账本、真实 PTY 终端看板帧回放、8/32/64 并发阶梯、`kill -9` leader 与同请求重放、日终对账与 PITR 硬边界（完整 220 事件在本构建失败，仅演示 160 事件前缀，失败证据保留）、SQL 入口 A/B（功能全 PASS，性能不下结论）、HTTP 慢客户端隔离（独立 harness）。页面不访问网络，不依赖 CDN / 外部字体 / 第三方库。
- 数据：`data/ecommerce-showcase.json` 与 `.js` 同内容，由 `scripts/demo/build_ecommerce_site_data.py` 从 `artifacts/ecommerce-showcase/` 真实 summary JSON 校验后生成；任一项状态或关键字段不符，生成器非零退出。**它是按固定 run ID 严格校验的归档快照工具，不是 clean-clone 一键 bootstrap**：默认需要保留主运行 `all_20261226_130028`、`125701` 重复、`123035` ingress、两次全量 PITR 失败证据与 `recording_20261226_131855` 等本地证据（可用 `--*-run`/`--failure-run` 覆盖，见脚本 `--help`）；当前 PITR 脚本默认只跑 160 前缀成功路径，不会自动重建全量失败对照。干净 clone 请把 `data/ecommerce-showcase.js/.json` 当作主运行 `130028` 的归档快照，或按“快速开始”跑出自己的证据后再生成站点数据。
- 重新录制真实终端帧并更新页面数据（本机保留上述证据时；WSL2，仓库根目录）：

  ```bash
  python3 scripts/demo/record_ecommerce_demo.py --op-delay-ms 160
  python3 scripts/demo/build_ecommerce_site_data.py --require-recording
  ```

- 本次录制：`artifacts/ecommerce-showcase/recording_20261226_131855/`（真实交互运行 `live_20261226_131855`，PASS 61/61；会话 20.06 s，去重 28 个整屏，回放嵌入 14 帧；原始 ANSI、去控制码帧与 manifest 均已保存；本地未入库）。不生成 MP4：录屏交付物是 PTY 原始 ANSI + 页面可播放的真实帧回放。
- **25 秒看懂版（推荐给非专业观众，作者侧自检、尚未做真人盲测）：** `ecommerce.html` hero 下方展示区并列“看懂版 · 25 秒”卡片，封面为 `ecommerce-motion-plain-poster.png`（点击打开 `ecommerce-motion-plain.gif`）。质量规格 **960×540 · 300 帧 · 名义 12 fps · 25 s · 无声循环 · 2.05 MB**（2,045,133 字节），真实运行数据驱动机制动画（非实时录屏），主运行 `all_20261226_130028`；写入按 **2/3 多数派确认（主节点落盘 + 至少一台备份确认）即可提交并回复成功，第三台随后追平**，白话字幕与三层信息规则，保留全量恢复边界说明；页面含 167 项数据/文案断言，可暂停动效页是 `ecommerce-motion-plain.html`。分镜、口径与复现见 [`docs/展示方案/12_科普版动图分镜与说明.md`](../docs/展示方案/12_科普版动图分镜与说明.md)。
- **18 秒工程版（完整指标与技术边界，保持原样）：** 原“18 秒看懂”动效，**960×540 · 216 帧 · 名义 12 fps · 18 s · 无声循环 · 2.46 MB**，可暂停动效页 `ecommerce-motion.html`；GIF/海报/页面字节级未改，供逐项核对。制作、历史验证与口径见 [`docs/展示方案/11_功能动图制作说明.md`](../docs/展示方案/11_功能动图制作说明.md)。
- 重新生成动图（Windows PowerShell；需要 Node 20 以支持 `--experimental-websocket`、Microsoft Edge（可用 `--edge` 指定）与带 Pillow 的 Python；抓帧走 `file://`，不依赖静态服务器；以下假定 `node` / `python` 在 PATH，否则替换为实际可执行文件路径）：

  ```powershell
  # 看懂版（25 s / 300 帧）
  $runDir = "artifacts/ecommerce-showcase/motion_plain_$(Get-Date -Format yyyyMMdd_HHmmss)"
  node --experimental-websocket scripts\demo\capture_showcase_motion.mjs --page demo-site/ecommerce-motion-plain.html --duration-ms 25000 --fps 12 --out-dir $runDir --keep-frames
  python scripts\demo\assemble_showcase_motion_gif.py --profile plain --frames "$runDir\frames" --out demo-site/ecommerce-motion-plain.gif --poster demo-site/ecommerce-motion-plain-poster.png --manifest-out "$runDir\gif_manifest.json" --keyframes-dir "$runDir\keyframes" --contact-sheet "$runDir\contact_sheet.png" --poster-frame 282
  # 工程版（18 s / 216 帧；默认口径与输出路径不变）
  $runDir18 = "artifacts/ecommerce-showcase/motion_$(Get-Date -Format yyyyMMdd_HHmmss)"
  node --experimental-websocket scripts\demo\capture_showcase_motion.mjs --out-dir $runDir18 --fps 12 --duration-ms 18000 --keep-frames
  python scripts\demo\assemble_showcase_motion_gif.py --profile engineering --frames "$runDir18\frames" --out demo-site\ecommerce-motion.gif --poster demo-site\ecommerce-motion-poster.png --manifest-out "$runDir18\gif_manifest.json"
  ```

  只抓抽检帧用 `--frames 60,62,96,132,146,282`（看懂版）或 `--frames 6,58,98,150,172,210`（工程版）及 `--start-frame/--end-frame`；部分抓帧清单标记 `complete=false`，合成脚本会拒绝。合成脚本不传 `--profile` 时会从抓帧清单时长自动识别 18 s 或 25 s。看懂版最终证据在 `artifacts/ecommerce-showcase/motion_plain_20261226_182351/`，工程版历史证据在 `artifacts/ecommerce-showcase/motion_20261226_153314/`（本地未提交）。
- 文件：`ecommerce.html`、`ecommerce.css`、`ecommerce.js`、`ecommerce-motion.html`、`ecommerce-motion.gif`、`ecommerce-motion-poster.png`、`ecommerce-motion-plain.html`、`ecommerce-motion-plain.gif`、`ecommerce-motion-plain-poster.png`、`data/ecommerce-showcase.js`、`data/ecommerce-showcase.json`、`scripts/demo/build_ecommerce_site_data.py`、`scripts/demo/record_ecommerce_demo.py`、`scripts/demo/capture_showcase_motion.mjs`、`scripts/demo/assemble_showcase_motion_gif.py`、`docs/展示方案/07_录屏脚本与讲稿.md`、`docs/展示方案/11_功能动图制作说明.md`、`docs/展示方案/12_科普版动图分镜与说明.md`。主证据来自 `all_20261226_130028`（6/6 幕、785/785 检查、127.93 s）。

## 七套演示

| 套件 | 脚本 | 本次实测 | 性质 |
|---|---|---:|---|
| 静态 SQL 基线 | `showcase_system.sh` | 84/84 | 真实进程（5 幕） |
| SQL / Raft 专项 | `sql_raft_checks.sh` | 27/27 | 真实进程（3 幕） |
| 动态成员 SQL 演示 | `showcase_membership.sh` | 141/141 | 真实进程（6 幕） |
| B+ 树并发专项 | `showcase_btree.sh` | 40/40 | 进程内 gtest + benchmark |
| 崩溃矩阵专项 | `showcase_crash.sh` | 44/44 | gtest（28 个既有崩溃点 + WAL 矩阵） |
| 网络混沌专项 | `showcase_chaos.sh` | 32/32 | 真实进程 + 用户态代理（3 场景） |
| 动态成员边界 | `showcase_membership_boundaries.sh` | 49/49 | 3 个 gtest 边界 + 1 个真实进程负例 |

最近一次全量实测：**7 套、417/417 断言、85.70 s（2026-12-19，WSL）**；命令是 `bash scripts/demo/showcase_full.sh --extended --ci --out /var/tmp/demo_full_extended_check --deadline 300 --timeout 15 --pace 0`。页面初始展示的基线结果来自 `data/latest-results.json`。

## 交互式可视化讲解

页面新增 **01.5 / VISUAL EXPLAINER**，四个可切换标签页，用图和控制按钮解释“它到底怎么工作”：

| 标签 | 可视化内容 | 数据口径 |
|---|---|---|
| 动态成员变更 | 6 步剧本（3 voter → learner join → promote/joint → failover/remove → join 5 → replace/retired），显示 latest/committed/applied、quorum、voter/learner/retired 角色；下方是 4 个安全闸门 | 状态从 `showcase_membership.sh` 的本次实测 `membership.json` 抽取；joint 过渡窗口严格标注为“机制示意”（采样没硬抓到） |
| B+ 树并发 | 整树锁 vs latch crabbing 的树示意图 + 并发时间轴切换；真实 benchmark 条形图（写吞吐、写 p99、总吞吐、读吞吐） | `showcase_btree.sh` 本次实跑的 `btree.json`（write-heavy uniform，8 线程、100k keys、1.5s+0.3s warmup、seed 424242） |
| 崩溃与恢复 | 从 Propose → WAL append → fsync → commit → apply → reply 的时间轴；选 P-2 / P-3 / P-4 / P-6 / A-2 查看崩溃后磁盘/commit/applied 状态与重启恢复动作 | 崩溃语义来自崩溃矩阵与 `docs/整合/34_崩溃矩阵与恢复语义.md`；代表点示意，完整 28+6 点在 03 / FAILURE MATRIX |
| 网络混沌 | 三节点拓扑（leader / follower / 隔离 / 已 kill、正常/切断/下线链路）分幕演示；healthy → kill-leader → partition-follower | `showcase_chaos.sh` 本次实测 `chaos.json`（seed=1）：kill-leader old 1→new 0、RTO 509ms；partition-follower minority=2、RTO 26.9ms；均 100/100 ops、lincheck PASS |

这些组件是**离线讲解可视化**，不连接真实集群；树/时间轴/拓扑动画是简化机制示意，数字和结论来自上面标注的真实测试输出。页面另有真实运行按钮（方式 A）可重新生成结果。

可直接分享标签页：`http://127.0.0.1:8080/demo-site/?viz=membership`，`?viz=btree`、`?viz=recovery`、`?viz=chaos`。进阶状态可用 `btreemode=global`、`rec=A-2`、`chaos=kill-leader&chaosstep=2` 等 query 参数预置。

## 打开方式

### 方式 A：本地演示服务器（推荐，运行按钮可用）

需要 WSL2/Linux（七套脚本是 bash 脚本；页面运行 API 也用它们驱动真实进程/gtest）。只用 Python 标准库，不需要第三方包。

```bash
bash demo-site/serve.sh 8080
# 打开 http://127.0.0.1:8080/demo-site/
```

`serve.sh` 启动 `serve.py`，服务仓库根目录（所以 `../docs/...`、`../scripts/...` 链接可用），并暴露三个仅本机（127.0.0.1）的接口：

```text
GET  /api/state           最近结果、基线、当前任务
POST /api/run             {"suite": "full"|"system"|"sql"|"membership"|"btree"|"crash"|"chaos"|"membership_boundaries"}
GET  /api/job/<job_id>    进度、日志尾部、结果 JSON
```

- 页面按钮会调用上述 API；服务端只接受白名单里的套件名，只执行 `scripts/demo/` 下对应脚本，不接受任意命令。
- 同一时刻只跑一个任务；`full` 运行 `showcase_full.sh --extended`，约 86 秒。
- 运行产物写到系统临时目录 `/var/tmp/bustub-demo-site-runs/<job_id>/`（没有 `/var/tmp` 的平台回退到 Python 的临时目录），不写仓库。服务重启后任务记录消失，但文件还在。
- 这是 localhost 的本地工具，没有认证；不要暴露到公网，也不要在不需要时让浏览器保持运行页。

### 方式 B：纯静态查看（运行按钮禁用）

```bash
python3 -m http.server 8080
# 打开 http://127.0.0.1:8080/demo-site/
```

或者直接双击 `index.html`。页面仍展示 `data/latest-results.json` 基线、数据流动画、证据矩阵、崩溃点、PITR 与边界；但 `fetch` 不到 `/api/*`，所以七套演示卡片只显示最近实测，不能触发运行。页脚 `../docs/...` 链接需要从仓库根目录起服务或直接打开文件。

## 文件

```text
demo-site/
  index.html   页面结构（证据、数据流、00 / DEMO LAUNCHER 七套演示启动区）
  styles.css   视觉样式（含演示卡片/日志控制台）
  app.js       数据流动画 / 崩溃矩阵 / PITR / 故障语义
  visuals.js   动态成员 / B+ 树并发 / 崩溃恢复 / 网络混沌 交互讲解
  runner.js    七套演示卡片、API 轮询、结果与日志展示
  serve.py     本地演示服务器 + 白名单 runner API
  serve.sh     WSL/Linux 启动包装：bash demo-site/serve.sh [port]
  data/latest-results.json  最近一次全量实测基线
  README.md
```

## 边界与说明

- 七套脚本不全是“独立进程 e2e”：B+ 树是进程内 gtest + benchmark，崩溃矩阵是 gtest，成员边界前三项是 gtest；只有 `membership_boundaries` 的第 4 项是真实 `bustub-replica` 负例。页面卡片与 `scripts/demo/README.md` §2.5 已标注。
- 网络混沌是**非 root 用户态代理**三场景（healthy / kill-leader / partition-follower），不是 netns/tc netem 全矩阵，也不覆盖 SQL 成员混沌。
- 页面所有数字来自仓库内代码/脚本或下方证据文件；“本次实测”是 2026-12-19（扩展全量）与 2026-12-18（M5 CI/成员混沌）的记录；运行按钮产生的结果会以服务当次输出为准。
- 仍不是生产级：单 Raft 组、无多组分片、无 leader transfer、无 ID 重用、真实 S3 未验证；详见页面 05.5 / 06 区块和 `docs/动态成员变更.md` §9。
- 旧的 `scripts/linux/showcase.sh` + `tools/showcase/` 是 KV 静态实时控制台（legacy），本页是仓库证据/七套脚本的一站式入口，不替代旧控制台。
