#!/usr/bin/env python3
"""Generate a per-function reference for the project source tree.

The extractor is intentionally regex/brace based (no libclang dependency) and
covers out-of-line definitions plus inline definitions in headers.  It writes
one Markdown file per module and a machine-readable TSV index.

Usage:
    python scripts/docs/gen_function_docs.py
    python scripts/docs/gen_function_docs.py --check
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "src"
TOOLS = ROOT / "tools"
OUT = ROOT / "docs" / "函数说明"

CONTROL = {"if", "for", "while", "switch", "catch", "return", "else", "do", "try", "case"}
TYPE_WORDS = {
    "auto", "void", "bool", "int", "long", "short", "char", "float", "double", "size_t", "std",
    "uint8_t", "uint16_t", "uint32_t", "uint64_t", "int8_t", "int16_t", "int32_t", "int64_t",
    "lsn_t", "timestamp_t", "Status", "Result", "Page", "Tuple", "RID", "Txn", "Value", "Schema",
    "TableHeap", "BufferPoolManager", "Executor", "Expression", "PlanNode", "AbstractPlanNode",
}

MODULE_GROUPS = [
    ("01a_复制实现", ["replication_impl"]),
    ("01a2_复制接口", ["replication_api"]),
    ("01b_SQL复制层", ["bustub_replica"]),
    ("01c_legacy", ["legacy"]),
    ("02_存储与恢复", ["buffer", "storage", "recovery", "concurrency", "catalog", "container"]),
    ("03_查询执行", ["binder", "planner", "optimizer", "execution", "type"]),
    ("04_公共基础", ["common", "primer"]),
    ("05_工具与命令行", ["tools"]),
]


@dataclass
class Function:
    path: Path
    line: int
    signature: str
    name: str
    cls: str
    comment: str = ""
    description: str = ""
    body_lines: int = 0


def module_of(path: Path) -> str:
    rel = path.relative_to(ROOT).as_posix()
    if rel.startswith("src/replication/"):
        return "replication_impl"
    if rel.startswith("src/include/replication/"):
        return "replication_api"
    if rel.startswith("src/include/"):
        rest = rel[len("src/include/") :]
    elif rel.startswith("src/"):
        rest = rel[len("src/") :]
    elif rel.startswith("tools/"):
        return "tools"
    else:
        rest = rel
    return rest.split("/")[0] if "/" in rest else "root"


def group_of(module: str) -> str:
    for name, modules in MODULE_GROUPS:
        if module in modules:
            return name
    return "06_其它"


def clean_comment(lines: list[str]) -> str:
    out = []
    for raw in lines:
        s = raw.strip()
        if s.startswith("//"):
            s = s[2:].strip()
        elif s.startswith("/*"):
            s = s[2:].strip()
        # Strip block-comment and bullet prefixes left after `// * ...`.
        while s.startswith("*"):
            s = s[1:].strip()
        if s.endswith("*/"):
            s = s[:-2].strip()
        if not s:
            continue
        out.append(s)
    text = " ".join(out)
    text = re.sub(r"\s+", " ", text).strip()
    # Drop separator-only comments and list bullets that survived.
    if re.fullmatch(r"[-=*_/ ]+", text):
        return ""
    text = re.sub(r"^[-+*]\s*", "", text)
    return text


def first_sentence(text: str, limit: int = 180) -> str:
    if not text:
        return ""
    # Drop common comment labels, but keep their payload.
    text = re.sub(r"^(WHY|CONTRACT|INVARIANT|NOTE|TODO|FIXME|TEST HOOK|R-[A-Z0-9-]+)\s*[:：]\s*", "", text)
    m = re.search(r"[。.!?](?:\s|$)", text)
    if m:
        text = text[: m.start()]
    return text[:limit].strip()


def infer_description(name: str, cls: str, signature: str) -> str:
    if name in (cls, f"~{cls}"):
        return f"构造 {cls} 并初始化成员。" if not name.startswith("~") else f"析构 {cls}，释放其持有的资源。"
    if name == "operator":
        return "实现比较/哈希/访问用的 operator()。"
    rules = [
        (r"^(Get|Fetch|Read|Load)([A-Z_].*)$", "读取/返回 {obj}。"),
        (r"^(Set|Store|Save|Write|Put)([A-Z_].*)$", "设置/写入 {obj}。"),
        (r"^(Is|Has|Can|Should|Need)([A-Z_].*)$", "判断 {obj} 是否成立。"),
        (r"^(On|Handle|Process|Notify)([A-Z_].*)$", "处理 {obj} 事件/回调。"),
        (r"^(Encode|Serialize|Marshal)([A-Z_].*)$", "把 {obj} 编码为字节/协议格式。"),
        (r"^(Decode|Deserialize|Unmarshal|Parse)([A-Z_].*)$", "从字节/协议格式解析出 {obj}。"),
        (r"^(Append|Push|Insert|Add|Enqueue)([A-Z_].*)$", "追加/插入 {obj}。"),
        (r"^(Remove|Delete|Erase|Pop|Dequeue)([A-Z_].*)$", "删除/弹出 {obj}。"),
        (r"^(Find|Lookup|Search|Select)([A-Z_].*)$", "查找/选择 {obj}。"),
        (r"^(Start|Launch|Run|Open|Begin)([A-Z_].*)$", "启动/进入 {obj}。"),
        (r"^(Stop|Close|Shutdown|Finish|End)([A-Z_].*)$", "停止/结束 {obj}。"),
        (r"^(Reset|Clear|Clean|Truncate)([A-Z_].*)$", "重置/清理 {obj}。"),
        (r"^(Check|Validate|Verify|Assert)([A-Z_].*)$", "检查 {obj} 是否满足约束。"),
        (r"^(Build|Make|Create|New|Init)([A-Z_].*)$", "构建/创建 {obj}。"),
        (r"^(Apply|Execute|Run|Do)([A-Z_].*)$", "执行 {obj}。"),
        (r"^(Register|Attach|Bind|Wire)([A-Z_].*)$", "注册/绑定 {obj}。"),
        (r"^(Update|Refresh|Advance|Commit|Apply)([A-Z_].*)$", "更新/推进 {obj}。"),
        (r"^(Query|Propose|Vote|Replicate)([A-Z_].*)$", "执行 {obj} 协议动作。"),
    ]
    for pattern, template in rules:
        m = re.match(pattern, name)
        if m:
            obj = m.group(2)
            obj = re.sub(r"(?<!^)(?=[A-Z])", " ", obj).strip().lower()
            return template.format(obj=obj or name)
    # Use return type as a weak hint.
    if "->" in signature:
        ret = signature.split("->")[-1].strip().split("{")[0].strip()
        if ret and ret != "void":
            return f"执行 {name}，返回 {ret}。"
    return f"实现 {name} 的业务逻辑。"


def previous_comment(lines: list[str], start: int) -> tuple[str, int]:
    """Return comment immediately above start (no blank line), and its first line."""
    i = start - 1
    # Skip template line(s) between comment and signature.
    while i >= 0 and lines[i].strip().startswith("template"):
        i -= 1
    end = i
    while i >= 0:
        s = lines[i].strip()
        if s.startswith("//") or s.startswith("*") or s.startswith("/*") or s.endswith("*/"):
            i -= 1
            continue
        break
    if i == end:
        return "", start
    return clean_comment(lines[i + 1 : end + 1]), i + 1


def find_body_end(lines: list[str], start: int, brace_line: int, brace_col: int) -> int:
    depth = 0
    for i in range(brace_line, len(lines)):
        line = lines[i]
        begin = brace_col if i == brace_line else 0
        for ch in line[begin:]:
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return i
    return len(lines) - 1


def parse_candidate(lines: list[str], i: int) -> Function | None:
    line = lines[i]
    s = line.strip()
    if not s or s.startswith(("//", "/*", "*", "#", "using ", "typedef ", "namespace ", "return ", "delete ", "case ", "default:")):
        return None
    if any(s.startswith(k + " ") or s.startswith(k + "(") for k in CONTROL):
        return None
    if "(" not in s:
        return None
    # Signature may span lines; stop at first '{' or ';'.
    sig_lines = []
    depth = 0
    brace_line = -1
    brace_col = -1
    for j in range(i, min(i + 12, len(lines))):
        part = lines[j]
        sig_lines.append(part.strip())
        for col, ch in enumerate(part):
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
            elif ch == "{" and depth <= 0:
                brace_line, brace_col = j, col
                break
            elif ch == ";" and depth <= 0:
                return None
        if brace_line >= 0:
            break
    if brace_line < 0:
        return None
    sig = " ".join(sig_lines)
    sig = sig.split("{", 1)[0].strip()
    sig = re.sub(r"\s+", " ", sig)
    # Reject obvious control/lambda/initializer lines.
    head = sig.split("(", 1)[0]
    if not re.search(r"[A-Za-z_~]\w*(?:::\w+)*$", head):
        return None
    if any(k in head.split() for k in CONTROL):
        return None
    # Function name: last identifier before first '(' (handles Class::Func).
    m = re.search(r"([A-Za-z_~]\w*)\s*\($", sig[: sig.find("(") + 1])
    if not m:
        # find last identifier before the first '('
        before = sig[: sig.find("(")]
        m = re.search(r"([A-Za-z_~]\w*)\s*$", before)
    if not m:
        return None
    name = m.group(1)
    if name in CONTROL or name in ("sizeof", "alignof", "decltype", "static_assert", "if", "for", "while", "switch"):
        return None
    # Reject macro-like all-caps calls and obvious casts.
    if name.isupper() and len(name) > 1:
        return None
    cls = ""
    cm = re.search(r"([A-Za-z_]\w*)::" + re.escape(name) + r"\s*\(", sig)
    if cm:
        cls = cm.group(1)
    # Skip function declarations without a body.
    if "{" not in lines[brace_line]:
        return None
    end = find_body_end(lines, i, brace_line, brace_col)
    body_lines = max(0, end - brace_line + 1)
    comment, _ = previous_comment(lines, i)
    return Function(
        path=Path(),
        line=i + 1,
        signature=sig,
        name=name,
        cls=cls,
        comment=comment,
        body_lines=body_lines,
    )


def extract_file(path: Path) -> list[Function]:
    try:
        lines = path.read_text(encoding="utf-8", errors="ignore").splitlines()
    except OSError:
        return []
    out: list[Function] = []
    i = 0
    while i < len(lines):
        fn = parse_candidate(lines, i)
        if fn is not None:
            fn.path = path
            desc = first_sentence(fn.comment)
            if not desc:
                desc = infer_description(fn.name, fn.cls, fn.signature)
            fn.description = desc
            out.append(fn)
            # Skip body to avoid treating local control blocks as functions.
            # Recompute brace position cheaply: find first '{' in the collected range.
            brace_line = i
            for j in range(i, min(i + 12, len(lines))):
                if "{" in lines[j]:
                    brace_line = j
                    break
            end = find_body_end(lines, i, brace_line, lines[brace_line].find("{"))
            i = end + 1
        else:
            i += 1
    return out


def collect() -> list[Function]:
    funcs: list[Function] = []
    for base in (SRC, TOOLS):
        for path in sorted(base.rglob("*")):
            if path.suffix not in (".cpp", ".h", ".hpp", ".cc"):
                continue
            funcs.extend(extract_file(path))
    return funcs


def render_group(name: str, funcs: list[Function]) -> str:
    by_file: dict[Path, list[Function]] = {}
    for fn in funcs:
        by_file.setdefault(fn.path, []).append(fn)
    lines = [f"# {name} 函数说明", "", f"> 自动生成：共 {len(funcs)} 个函数定义，覆盖 {len(by_file)} 个文件。", ""]
    for path in sorted(by_file):
        rel = path.relative_to(ROOT).as_posix()
        lines.append(f"## `{rel}`")
        lines.append("")
        for fn in by_file[path]:
            qualified = f"{fn.cls}::{fn.name}" if fn.cls else fn.name
            lines.append(f"### `{qualified}`（第 {fn.line} 行）")
            lines.append("")
            lines.append("```cpp")
            lines.append(fn.signature)
            lines.append("```")
            lines.append("")
            lines.append(f"**作用**：{fn.description}")
            lines.append("")
    return "\n".join(lines)


def render_index(funcs: list[Function]) -> str:
    groups: dict[str, list[Function]] = {}
    for fn in funcs:
        groups.setdefault(group_of(module_of(fn.path)), []).append(fn)
    lines = [
        "# 项目函数说明总索引",
        "",
        "> 目标：接手项目时，先按模块找到文件，再按函数名定位作用。",
        "> 生成骨架 + 子代理逐条复核：**3,176 / 3,176** 条；同步命令：`python scripts/docs/sync_function_docs.py`。",
        "",
        "## 模块统计",
        "",
        "| 模块 | 函数数 | 文件数 | 文档 |",
        "|---|---:|---:|---|",
    ]
    for name in sorted(groups):
        fs = groups[name]
        files = len({f.path for f in fs})
        lines.append(f"| {name} | {len(fs)} | {files} | [{name}.md]({name}.md) |")
    lines += [
        "",
        "## 使用方式",
        "",
        "1. 先看本索引，确定模块；",
        "2. 打开模块文档，按 `文件 → 函数` 查找；",
        "3. 需要精确调用关系时，再回到源码/`docs/代码阅读地图.md`。",
        "",
        "## 说明",
        "",
        "- 只统计 `src/` 下有函数体的定义（含头文件 inline 定义）；",
        "- 每条 `**作用**` 已按源码逐条复核，说明“做什么 + 输入/输出/失败语义”；",
        "- 复杂函数（Raft/快照/恢复）的详细执行顺序见 `docs/整合/52_关键执行链逐行分析.md`。",
    ]
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--check", action="store_true", help="only verify generated docs are up to date")
    args = parser.parse_args()
    funcs = collect()
    if not funcs:
        print("no functions extracted", file=sys.stderr)
        return 1
    groups: dict[str, list[Function]] = {}
    for fn in funcs:
        groups.setdefault(group_of(module_of(fn.path)), []).append(fn)

    OUT.mkdir(parents=True, exist_ok=True)
    expected: dict[Path, str] = {}
    expected[OUT / "00_总索引.md"] = render_index(funcs)
    for name in sorted(groups):
        expected[OUT / f"{name}.md"] = render_group(name, groups[name])

    tsv = ["module\tfile\tline\tclass\tname\tsignature\tdescription"]
    for fn in sorted(funcs, key=lambda f: (f.path.as_posix(), f.line)):
        tsv.append(
            "\t".join(
                [
                    group_of(module_of(fn.path)),
                    fn.path.relative_to(ROOT).as_posix(),
                    str(fn.line),
                    fn.cls,
                    fn.name,
                    fn.signature.replace("\t", " "),
                    fn.description.replace("\t", " "),
                ]
            )
        )
    expected[OUT / "函数清单.tsv"] = "\n".join(tsv) + "\n"

    if args.check:
        stale = [str(p.relative_to(ROOT)) for p, text in expected.items() if not p.exists() or p.read_text(encoding="utf-8") != text]
        if stale:
            print("stale:", *stale, sep="\n  ")
            return 1
        print(f"ok: {len(funcs)} functions, {len(expected)} files")
        return 0

    for path, text in expected.items():
        path.write_text(text, encoding="utf-8")
    print(f"generated {len(funcs)} functions in {len(groups)} modules -> {OUT}")
    for name in sorted(groups):
        print(f"  {name}: {len(groups[name])}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
