#!/usr/bin/env python3
"""P2-0 预格式化自证 v2：证明 clang-format 19.1.5 只改格式、不改代码语义。

证明口径（对每个文件比较 before/after）：
  1. code_tokens_equal   ：剥离注释与 #include 行后，C++ token 流逐 token 相等（核心证据）；
  2. include_set_equal   ：#include 指令集合逐字相等（只允许按 .clang-format 排序）；
  3. comment_words_equal ：注释中的"文字词"序列相等（允许重排/换行/加 * 装饰，不允许改字）；
  4. api_61（仅 tcp_transport.h）：ReplicaServer 公有声明 65 条 / 兼容 61 条，且与
     artifacts/ci/t16_s6/public_api_61.txt 逐字相等（忽略 [[deprecated]]）；
  5. 附加统计：字节/行数、unified diff 的 +/- 行数、CRLF 行数、整文件去空白是否相等、
     token 多重集是否相等（include 排序时会不等，仅参考）。

用法（在仓库根）：
  python3 artifacts/rollback/P2_B0_20261202/_meta/check_pure_format.py \
      --before artifacts/rollback/P2_B0_20261202/files \
      --after  . \
      --files  src/include/replication/raft_node.h ...
退出码：0 = 全部通过；1 = 有失败；2 = 参数/文件错误。
"""
import argparse
import difflib
import json
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[4]


def read_text(p: Path) -> str:
    return p.read_bytes().decode("utf-8", errors="strict")


def strip_comments(text: str) -> str:
    """剥离 // 与 /* */ 注释，同时保留字符串/字符字面量（含其中的 // 和 /*）。"""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if c == '"' or c == "'":
            quote = c
            out.append(c)
            i += 1
            while i < n:
                out.append(text[i])
                if text[i] == "\\" and i + 1 < n:
                    out.append(text[i + 1])
                    i += 2
                    continue
                if text[i] == quote:
                    i += 1
                    break
                i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            if j < 0:
                break
            out.append("\n")
            i = j + 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            if j < 0:
                break
            out.append("\n")
            i = j + 2
            continue
        out.append(c)
        i += 1
    return "".join(out)


def extract_comments(text: str):
    """提取注释原文（保留内容，不含定界符）。同样尊重字符串字面量。"""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if c == '"' or c == "'":
            quote = c
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == quote:
                    i += 1
                    break
                i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(text[i + 2:j])
            i = j + 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j
            out.append(text[i + 2:j])
            i = j + 2
            continue
        i += 1
    return out


def include_lines(text: str):
    out = []
    for line in text.replace("\r\n", "\n").replace("\r", "\n").splitlines():
        s = line.strip()
        if re.match(r"^#\s*include\b", s):
            out.append(re.sub(r"\s+", " ", s))
    return out


def strip_includes(text: str) -> str:
    return "\n".join(
        line for line in text.replace("\r\n", "\n").replace("\r", "\n").splitlines()
        if not re.match(r"^\s*#\s*include\b", line)
    )


TOKEN_RE = re.compile(
    r'"(?:\\.|[^"\\])*"'      # 字符串字面量
    r"|'(?:\\.|[^'\\])*'"     # 字符字面量
    r"|[A-Za-z_]\w*"          # 标识符 / 关键字
    r"|[0-9][0-9a-fA-FxX._eEpP+-]*"  # 数字（近似）
    r"|::|->|<<=|>>=|<<|>>|<=|>=|==|!=|&&|\|\||\+\+|--|[-+*/%&|^!~<>=?:;,.()\[\]{}#\\]",
    re.S,
)


def code_tokens(text: str):
    t = strip_comments(text)
    t = strip_includes(t)
    t = t.replace("\\\n", "")
    return TOKEN_RE.findall(t)


def normalize_no_ws(text: str) -> str:
    t = text.replace("\r\n", "\n").replace("\r", "\n")
    t = t.replace("\\\n", "")
    return re.sub(r"\s", "", t)


def comment_words(text: str) -> str:
    joined = " ".join(extract_comments(text))
    return re.sub(r"[^0-9A-Za-z_\u4e00-\u9fff]", "", joined)


def diff_stats(before: str, after: str) -> dict:
    a = before.replace("\r\n", "\n").splitlines()
    b = after.replace("\r\n", "\n").splitlines()
    added = removed = 0
    for line in difflib.unified_diff(a, b, lineterm="", n=0):
        if line.startswith(("---", "+++", "@@")):
            continue
        if line.startswith("+"):
            added += 1
        elif line.startswith("-"):
            removed += 1
    return {"lines_before": len(a), "lines_after": len(b), "added": added,
            "removed": removed, "hunks": count_hunks(a, b)}


def count_hunks(a, b) -> int:
    n = 0
    for line in difflib.unified_diff(a, b, lineterm="", n=0):
        if line.startswith("@@"):
            n += 1
    return n


# ---------------- 61 API 解析（与 verify_dir1.sh / verify_phase6.sh 同逻辑） ----------------
def public_section(text: str) -> str:
    start = text.index("class ReplicaServer {") + len("class ReplicaServer {")
    end = text.index("\n private:", start)
    return text[start:end]


def strip_comments_keep_len(section: str) -> str:
    # 与门禁脚本等价的注释剥离（用于 public 段）
    out, i = [], 0
    while i < len(section):
        if section.startswith("//", i):
            j = section.find("\n", i)
            i = len(section) if j < 0 else j
        elif section.startswith("/*", i):
            j = section.find("*/", i + 2)
            i = len(section) if j < 0 else j + 2
        else:
            out.append(section[i])
            i += 1
    return "".join(out)


def declarations(section: str):
    section = strip_comments_keep_len(section)
    statements, current, depth = [], [], 0
    for ch in section:
        current.append(ch)
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                statements.append("".join(current))
                current = []
        elif ch == ";" and depth == 0:
            statements.append("".join(current))
            current = []
    out = []
    for statement in statements:
        statement = re.sub(r"\s+", " ", statement).strip()
        if statement.startswith("public:"):
            statement = statement[len("public:"):].strip()
        if not statement or statement.startswith("using ") or statement.startswith("enum "):
            continue
        if "(" in statement:
            out.append(statement)
    return out


def strip_deprecated(decl: str) -> str:
    return re.sub(r"\[\[deprecated\([^]]*\)\]\]\s*", "", decl).strip()


def check_61_api(before: str, after: str, api_base: Path) -> dict:
    baseline = []
    for line in read_text(api_base).replace("\r\n", "\n").splitlines():
        m = re.match(r"^\s*(\d+)\.\s+(.*)$", line)
        if m:
            baseline.append(re.sub(r"\s+", " ", m.group(2)).strip())
    before_decls = [strip_deprecated(x) for x in declarations(public_section(before))]
    after_decls = [strip_deprecated(x) for x in declarations(public_section(after))]
    diffs = [f"base[{i}]={b!r} != after[{i}]={c!r}"
             for i, (b, c) in enumerate(zip(baseline, after_decls)) if b != c]
    return {
        "decls_before": len(before_decls),
        "decls_after": len(after_decls),
        "compat_after": len(after_decls) - 4,
        "decls_unchanged": before_decls == after_decls,
        "equals_public_api_61": len(baseline) == len(after_decls) and not diffs,
        "first_diff": diffs[0] if diffs else "",
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--before", required=True, help="原始副本根目录（镜像仓库相对路径）")
    ap.add_argument("--after", required=True, help="格式化后文件根目录（仓库根）")
    ap.add_argument("--api-base", default="artifacts/ci/t16_s6/public_api_61.txt")
    ap.add_argument("--json-out", default="")
    ap.add_argument("--files", nargs="+", required=True)
    args = ap.parse_args()

    before_root = Path(args.before)
    after_root = Path(args.after)
    if not before_root.is_absolute():
        before_root = (Path.cwd() / before_root).resolve()
    if not after_root.is_absolute():
        after_root = (Path.cwd() / after_root).resolve()
    api_base = Path(args.api_base)
    if not api_base.is_absolute():
        api_base = REPO / api_base

    results, failed = {}, 0
    for rel in args.files:
        b = before_root / rel
        a = after_root / rel
        if not b.is_file() or not a.is_file():
            print(f"[FAIL] missing file: {b} / {a}")
            failed += 1
            continue
        bt, at = read_text(b), read_text(a)
        inc_b, inc_a = include_lines(bt), include_lines(at)
        comments_b, comments_a = comment_words(bt), comment_words(at)
        r = {
            "before_bytes": b.stat().st_size,
            "after_bytes": a.stat().st_size,
            "before_crlf": bt.count("\r\n"),
            "after_crlf": at.count("\r\n"),
            "diff": diff_stats(bt, at),
            "code_tokens_equal": code_tokens(bt) == code_tokens(at),
            "include_set_equal": sorted(inc_b) == sorted(inc_a),
            "include_order_changed": inc_b != inc_a,
            "comment_words_equal": comments_b == comments_a,
            "no_ws_equal": normalize_no_ws(bt) == normalize_no_ws(at),
            "tokens_multiset_equal": sorted(TOKEN_RE.findall(bt.replace("\\\n", ""))) ==
                                     sorted(TOKEN_RE.findall(at.replace("\\\n", ""))),
        }
        if "tcp_transport.h" in rel:
            r["api_61"] = check_61_api(bt, at, api_base)
        checks = [r["code_tokens_equal"], r["include_set_equal"], r["comment_words_equal"]]
        if "api_61" in r:
            checks.append(r["api_61"]["decls_unchanged"] and r["api_61"]["equals_public_api_61"])
        r["ok"] = all(checks)
        if not r["ok"]:
            failed += 1
        results[rel] = r
        api_txt = ""
        if "api_61" in r:
            api_txt = (f"\n       API: decls {r['api_61']['decls_before']}->{r['api_61']['decls_after']}"
                       f" (compat {r['api_61']['compat_after']}), equals_public_api_61="
                       f"{r['api_61']['equals_public_api_61']}")
        print(f"[{'OK' if r['ok'] else 'FAIL'}] {rel}\n"
              f"       bytes {r['before_bytes']}->{r['after_bytes']}, lines "
              f"{r['diff']['lines_before']}->{r['diff']['lines_after']}, "
              f"+{r['diff']['added']}/-{r['diff']['removed']} ({r['diff']['hunks']} hunks), "
              f"CRLF {r['before_crlf']}->{r['after_crlf']}\n"
              f"       code_tokens_equal={r['code_tokens_equal']} include_set_equal="
              f"{r['include_set_equal']} (order_changed={r['include_order_changed']}) "
              f"comment_words_equal={r['comment_words_equal']} no_ws_equal={r['no_ws_equal']} "
              f"token_multiset_equal={r['tokens_multiset_equal']}{api_txt}")
        if not r["ok"]:
            print("       [WARN] 有非格式差异，需人工复核")

    if args.json_out:
        Path(args.json_out).write_text(json.dumps(results, ensure_ascii=False, indent=2) + "\n",
                                       encoding="utf-8")
    print(f"\n[summary] files={len(results)} failed={failed} -> {'PASS' if failed == 0 else 'FAIL'}")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
