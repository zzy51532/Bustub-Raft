# 系统有效性证明页

静态网页，无外网依赖，用来向面试官/同事演示：

1. 主数据流：SQL → Raft → WAL → commit → apply → BusTub
2. 证据指标：19 阶段 CI、64 target、567 用例、28 崩溃点、TSan 0、覆盖率 84.9%
3. 28 个崩溃点矩阵与期望恢复
4. PITR 目标 index 的重放/裁剪示意
5. 故障语义：kill follower/leader、WAL 失败、快照损坏、安装失败
6. 当前边界：单组、静态成员、真实 S3 未验证、非生产级

## 打开方式

### 方式 A：直接打开

双击 `demo-site/index.html` 即可。  
页面本身不依赖网络；但页脚链接到仓库里的 Markdown/evidence，需要通过仓库路径打开。

### 方式 B：本地 HTTP（推荐）

在仓库根目录执行：

```bash
python3 -m http.server 8080
```

然后访问：

```text
http://127.0.0.1:8080/demo-site/
```

如果只想在 `demo-site/` 下起服务：

```bash
cd demo-site
python3 -m http.server 8080
```

此时页脚 `../docs/...` 链接会超出服务根目录；需要证据链接时请用仓库根目录启动。

## 文件

```text
demo-site/
  index.html   页面结构
  styles.css   视觉样式
  app.js       数据流动画 / 崩溃矩阵 / PITR / 故障语义
  README.md
```

## 说明

- 页面里的数字来自 `artifacts/p0_final/SUMMARY.md` 与 `docs/整合/35`；
- PITR 滑块是示意值，真实 e2e 见 `scripts/linux/verify_pitr.sh` 与 `artifacts/p0_6/REPORT.md`；
- 不是实时监控面板，不连接真实集群；
- 不声称生产级。
