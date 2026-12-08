# 私有仓库使用说明

> 目的：把完整项目代码放在 **GitHub 私有仓库**，面试时邀请面试官或提供压缩包。
> 不要公开：BusTub 课程实现、`artifacts/`、`面试资料/`、`.resume-workbench/`。

## 1. 当前仓库包含什么

已纳入 Git：

```text
src/ test/ tools/ scripts/ docs/ demo-site/ third_party/
build_support/ annotations/ .github/
CMakeLists.txt README.md HOW_TO_RUN.md LICENSE
.clang-format .clang-tidy .gitattributes .dockerignore
evidence/ PRIVATE_REPO.md
```

不纳入 Git：

```text
build/ build-*/
artifacts/
面试资料/
.resume-workbench/
.vscode/
*.pdf *.docx b.log
```

## 2. 在 GitHub 创建私有仓库

GitHub 网页：

```text
New repository
→ Repository name: bustub-sql-replication
→ Visibility: Private
→ 不要勾选 Add README / .gitignore / license
→ Create repository
```

本机没有 `gh` CLI，所以用网页创建。

## 3. 推送到私有仓库

```bash
cd /path/to/bustub-master

git remote add origin git@github.com:<your-account>/bustub-sql-replication.git
# 或 HTTPS：
# git remote add origin https://github.com/<your-account>/bustub-sql-replication.git

git push -u origin main
```

如果使用 HTTPS，GitHub 需要 Personal Access Token，不要用账号密码。

## 4. 面试时怎么给

推荐顺序：

1. **邀请 collaborator**：GitHub 仓库 → Settings → Collaborators → Add people；
2. 面试前把面试官 GitHub 账号加为 **Read** 权限；
3. 面试后移除权限；
4. 或者导出压缩包：

```bash
git archive --format=zip --output ../bustub-sql-replication.zip HEAD
```

压缩包不包含 `.git`，适合邮件发送；不要包含 `artifacts/` 和 `面试资料/`。

## 5. 验证

```bash
git ls-files | wc -l
git ls-files | grep -E 'build-|artifacts/|面试资料|resume-workbench' || echo "clean"
du -sh .git
```

预期：

- `git ls-files` 只有源码/文档/脚本/evidence；
- 不出现 `build-*`、`artifacts/`、`面试资料/`；
- `.git` 体积远小于完整工作目录。

## 6. 注意

- BusTub 课程 README 请求不要公开实现；本仓库保持 **Private**；
- 不要在 commit 里写真实 token/密码；
- `docs/` 里有本机绝对路径，私有仓库可接受；如果以后公开，先清理路径。
