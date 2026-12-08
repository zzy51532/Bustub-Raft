#!/usr/bin/env bash
#
# C12 / P1-4（docs/整合/40 §P1-4.2）：复制/副本层 clang-format 门禁。
#
# P1-4 之前的问题：本机没有 clang-format，脚本直接 `exit 0` skip，format 阶段形同虚设。
# 现在：
#   1) **真实执行**：clang-format 缺失 = 退出码 2（CI 记 FAILED），不再 skip；
#      安装固定版本：bash scripts/linux/install_clang_format.sh（ci.sh 会自动调用）。
#   2) **版本固定**：只接受 19.1.5（仓库 D7 格式化用的同版本，跨版本输出不同会误报）。
#      确需放宽时设 FORMAT_CHECK_ALLOW_VERSION_MISMATCH=1（会打印 WARN）。
#   3) **避免大规模重排**：默认 ratchet 模式，范围只覆盖本项目维护的复制/副本层：
#        - scripts/linux/format_baseline.txt 里 clean 文件：每次 CI 都检查（防回退）；
#        - debt 文件：历史欠账，内容未变则豁免；一旦内容变化（sha256 变）就必须格式化
#          （只收紧、不放宽，新增欠账只能通过 debt 显式登记，且会随改动被迫还账）；
#        - 基线之外的新文件：必须 clang-format 干净。
#   4) --all：忽略基线，对整个范围严格检查（全仓清理时使用；当前会暴露历史欠账）。
#   5) --files <file>...：只检查指定文件（PR 只跑改动文件的场景）。
#   6) --update-baseline：维护者重建基线（不是 CI 路径；改动检查范围/批量格式化后执行一次）。
#
# 退出码：0 = 通过；1 = 有文件需要 clang-format；2 = 工具缺失/版本不符/参数错误。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 1

PINNED_VERSION="19.1.5"
BASELINE="scripts/linux/format_baseline.txt"

MODE="ratchet"
FILES=()
for arg in "$@"; do
  case "$arg" in
    --all) MODE="all" ;;
    --files) MODE="files" ;;
    --update-baseline) MODE="update" ;;
    -h | --help) sed -n '2,30p' "$0"; exit 0 ;;
    -*) echo "[format] unknown argument: $arg" >&2; exit 2 ;;
    *) FILES+=("$arg") ;;
  esac
done
if [ "${#FILES[@]}" -gt 0 ] && [ "$MODE" = "ratchet" ]; then
  MODE="files"
fi

is_pinned() {
  local candidate="$1"
  [ -n "$candidate" ] && [ -x "$candidate" ] || return 1
  case "$("$candidate" --version 2>/dev/null | head -1)" in
    *"version ${PINNED_VERSION}"*) return 0 ;;
    *) return 1 ;;
  esac
}

find_pinned_cf() {
  local candidate path
  if [ -n "${CLANG_FORMAT:-}" ] && is_pinned "${CLANG_FORMAT}"; then
    printf '%s\n' "${CLANG_FORMAT}"
    return 0
  fi
  for candidate in clang-format "clang-format-${PINNED_VERSION%.*}" "clang-format-19" clang-format-18 clang-format-15; do
    path=$(command -v "$candidate" 2>/dev/null || true)
    if [ -n "$path" ] && is_pinned "$path"; then
      printf '%s\n' "$path"
      return 0
    fi
  done
  for candidate in "$HOME/.local/bin/clang-format" "$HOME"/.local/opt/clang-format-*/bin/clang-format; do
    if is_pinned "$candidate"; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done
  return 1
}

find_any_cf() {
  local candidate path
  if [ -n "${CLANG_FORMAT:-}" ] && [ -x "${CLANG_FORMAT}" ]; then
    printf '%s\n' "${CLANG_FORMAT}"
    return 0
  fi
  for candidate in clang-format clang-format-19 clang-format-18 clang-format-17 clang-format-16 clang-format-15; do
    path=$(command -v "$candidate" 2>/dev/null || true)
    if [ -n "$path" ]; then
      printf '%s\n' "$path"
      return 0
    fi
  done
  for candidate in "$HOME/.local/bin/clang-format" "$HOME"/.local/opt/clang-format-*/bin/clang-format; do
    if [ -x "$candidate" ]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done
  return 1
}

if ! CF=$(find_pinned_cf); then
  if [ "${FORMAT_CHECK_ALLOW_VERSION_MISMATCH:-0}" = "1" ] && CF=$(find_any_cf); then
    echo "[format] WARN：未找到固定版本 ${PINNED_VERSION}，按 FORMAT_CHECK_ALLOW_VERSION_MISMATCH=1 使用 $("$CF" --version 2>&1)" >&2
  else
    echo "[format] FAILED：未找到 clang-format ${PINNED_VERSION}（P1-4 起不再 skip）" >&2
    echo "[format] 安装：bash scripts/linux/install_clang_format.sh（ci.sh 的 format 阶段会自动调用）" >&2
    exit 2
  fi
fi

shopt -s nullglob globstar
scope_patterns=(
  src/replication/**/*.cpp
  src/include/replication/**/*.h
  src/legacy/**/*.cpp
  src/include/legacy/**/*.h
  src/bustub_replica/**/*.cpp
  src/include/bustub_replica/**/*.h
  test/replica/**/*.cpp
  test/recovery/**/*.cpp
  test/support/**/*.cpp
  test/support/**/*.h
)
mapfile -t SCOPE < <(printf '%s\n' "${scope_patterns[@]}" | sort -u)
if [ "${#SCOPE[@]}" -eq 0 ]; then
  echo "[format] FAILED：范围模式没有匹配到任何文件（脚本损坏？）" >&2
  exit 2
fi

sha_of() { sha256sum -- "$1" | awk '{print $1}'; }

version_line=$("$CF" --version 2>&1 | head -1)

# ── --update-baseline：重建基线 ────────────────────────────────────────────
if [ "$MODE" = "update" ]; then
  tmp=$(mktemp /tmp/format_baseline.XXXXXX)
  {
    echo "# P1-4 format ratchet 基线（勿手改；由 scripts/linux/format_check.sh --update-baseline 生成）"
    echo "# clang-format: ${PINNED_VERSION}（固定版本；仓库 D7 格式化同版本）"
    echo "#"
    echo "#   clean <sha256> <path>  每次 CI 都要求 clang-format 干净（防止已清理文件回退）。"
    echo "#   debt  <sha256> <path>  历史欠账：内容未变则豁免；内容一变（sha256 变）就要求干净。"
    echo "#"
    local_clean=0
    local_debt=0
    for f in "${SCOPE[@]}"; do
      if "$CF" --dry-run --Werror "$f" >/dev/null 2>&1; then
        echo "clean $(sha_of "$f") $f"
        local_clean=$((local_clean + 1))
      else
        echo "debt $(sha_of "$f") $f"
        local_debt=$((local_debt + 1))
      fi
    done
  } >"$tmp"
  mv "$tmp" "$BASELINE"
  echo "[format] 基线已更新：$BASELINE（clean=${local_clean} debt=${local_debt}，共 ${#SCOPE[@]} 个文件）"
  echo "[format] 已用 $version_line"
  exit 0
fi

# ── 装载基线 ─────────────────────────────────────────────────────────────
declare -A BASE_KIND=()
declare -A BASE_HASH=()
baseline_entries=0
if [ -f "$BASELINE" ]; then
  while read -r kind hash path; do
    [ -z "${kind:-}" ] && continue
    case "$kind" in
      \#*) continue ;;
      clean | debt)
        if [ -n "${path:-}" ] && [ -n "${hash:-}" ]; then
          BASE_KIND["$path"]="$kind"
          BASE_HASH["$path"]="$hash"
          baseline_entries=$((baseline_entries + 1))
        fi
        ;;
    esac
  done <"$BASELINE"
fi
if [ "$MODE" = "ratchet" ] && [ "$baseline_entries" -eq 0 ]; then
  echo "[format] FAILED：缺少基线 $BASELINE（P1-4 ratchet 模式需要）" >&2
  echo "[format] 初始化：bash scripts/linux/format_check.sh --update-baseline" >&2
  exit 2
fi

# ── 选出本次要检查的文件 ─────────────────────────────────────────────────
TO_CHECK=()
gate_clean=0     # 基线 clean 文件（每次必检）
gate_changed=0   # 基线 debt 但内容已变（必须还账）
gate_new=0       # 基线外新增文件
debt_exempt=0    # 内容未变的 debt（豁免）
missing=0        # 基线里登记但文件已删

if [ "$MODE" = "files" ]; then
  for f in "${FILES[@]}"; do
    case "$f" in
      *.cpp | *.h | *.hpp)
        if [ -f "$f" ]; then
          TO_CHECK+=("$f")
        else
          echo "[format] WARN：指定的文件不存在，跳过：$f" >&2
        fi
        ;;
      *) echo "[format] WARN：--files 只检查 C/C++ 源文件，跳过：$f" >&2 ;;
    esac
  done
elif [ "$MODE" = "all" ]; then
  TO_CHECK=("${SCOPE[@]}")
else
  for f in "${SCOPE[@]}"; do
    kind="${BASE_KIND[$f]:-}"
    if [ -z "$kind" ]; then
      TO_CHECK+=("$f")
      gate_new=$((gate_new + 1))
    elif [ "$kind" = "clean" ]; then
      TO_CHECK+=("$f")
      gate_clean=$((gate_clean + 1))
    else
      if [ "$(sha_of "$f")" = "${BASE_HASH[$f]}" ]; then
        debt_exempt=$((debt_exempt + 1))
      else
        TO_CHECK+=("$f")
        gate_changed=$((gate_changed + 1))
      fi
    fi
  done
  # 基线中已删除的文件：只告警，不失败（删除本身由 code review 把关）。
  for path in "${!BASE_KIND[@]}"; do
    [ -e "$path" ] || missing=$((missing + 1))
  done
fi

if [ "${#TO_CHECK[@]}" -eq 0 ]; then
  echo "[format] ok：无需检查的改动文件（基线 clean=${gate_clean} changed=${gate_changed} new=${gate_new}，豁免 debt=${debt_exempt}）— $version_line"
  exit 0
fi

ERR=$(mktemp /tmp/format_check.XXXXXX.err)
if "$CF" --dry-run --Werror "${TO_CHECK[@]}" >/dev/null 2>"$ERR"; then
  if [ "$MODE" = "all" ]; then
    echo "[format] ok（--all 严格模式）：${#TO_CHECK[@]} 个文件全部符合 .clang-format — $version_line"
  elif [ "$MODE" = "files" ]; then
    echo "[format] ok（--files 指定文件）：${#TO_CHECK[@]} 个文件符合 .clang-format — $version_line"
  else
    echo "[format] ok：检查 ${#TO_CHECK[@]} 个文件（clean=${gate_clean} changed=${gate_changed} new=${gate_new}）；豁免历史欠账 ${debt_exempt} 个未改动文件（基线共 ${baseline_entries} 条）— $version_line"
    [ "$missing" -gt 0 ] && echo "[format] WARN：基线中有 $missing 条已删除文件（下次 --update-baseline 清理）" >&2
  fi
  rm -f "$ERR"
  exit 0
fi

echo "[format] FAILED：以下文件需要 clang-format -i（按 .clang-format / ${PINNED_VERSION}）：" >&2
grep -E "error: code should be clang-formatted" "$ERR" 2>/dev/null | sed -E 's/:[0-9]+:[0-9]+:.*//' | sort -u | sed 's/^/  /' >&2
if [ "$MODE" = "ratchet" ]; then
  echo "[format] 其中 changed=${gate_changed} 个是基线 debt 文件被改动后需要还账、new=${gate_new} 个是新增文件。" >&2
fi
echo "[format] 修复：clang-format -i <上列文件>（二进制：$CF）" >&2
head -40 "$ERR" >&2
rm -f "$ERR"
exit 1
