#!/usr/bin/env python3
"""注释规范检查器（见 docs/程序注释规范.md）。

用法：
  python tools/check_comments.py                # 全 src 检查，打印汇总
  python tools/check_comments.py --fix          # 只做机械修复：R1 行尾空白、R2 `//` 缺空格
  python tools/check_comments.py --path src/replication
  python tools/check_comments.py --top 20 --fail-on R5,R6
退出码：--fail-on 命中时为 1，否则 0。
"""
import argparse
import os
import re
import sys
from collections import Counter, defaultdict

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CJK = "\u4e00-\u9fff"
RE_CJK = re.compile(f"[{CJK}]")
RE_BANNER = re.compile(r"^//=+")
RE_SEP_OK = re.compile(r"^\s*//\s*(-{2,}|={2,})")
RE_NOSPACE = re.compile(r"^(?P<indent>\s*)//(?P<ch>[^\s/!=\-])")
RE_TODO = re.compile(r"//\s*(TODO|FIXME|XXX|HACK)\b(?!\s*\()")
RE_SLASHES = re.compile(r"^\s*///{3,}")
RE_COMMENTED_CODE = re.compile(
    r"^\s*//\s*(return\b|if\s*\(|for\s*\(|while\s*\(|switch\s*\(|else\b|auto\s|void\s|int\s|bool\s|"
    r"std::|class\s|struct\s|#include|delete\b|free\(|insert\b|push_back|emplace_back)")
RE_CJK_LATIN = re.compile(f"[{CJK}][A-Za-z]|[A-Za-z][{CJK}]")
RE_PATH_TOKEN = re.compile(r"[\w./\\-]*[\w-]\.(?:md|cpp|h|hpp|pdf|zip|txt|json|log|cc|py)\b|docs/[^\s，；）]*")
RE_METHOD = re.compile(
    r"^  (?:virtual\s+|explicit\s+|static\s+)*(?:auto|void|bool|int|std::|const\s|size_t|uint\d+_t|lsn_t|"
    r"[\w:<>]+\s)[^;=]*\([^;]*\)[^;]*[;{]\s*$")
RE_EXEMPT = re.compile(r"^(Get|Set|Is|Has)[A-Z]?\w*$")
RE_CTOR = re.compile(r"^  (?:explicit\s+)?[A-Z][A-Za-z0-9_]*\s*\([^;]*\)[^;]*[;{]\s*$")
RE_CTOR_START = re.compile(r"^  (?:explicit\s+)?[A-Z][A-Za-z0-9_]*\(")
RE_DTOR = re.compile(r"^  ~[A-Z][A-Za-z0-9_]*\s*\([^;]*\)[^;]*[;{]\s*$")
RE_PUBLIC = re.compile(r"^\s*public\s*:")
RE_NONPUBLIC = re.compile(r"^\s*(private|protected)\s*:")
RE_PROCESS_LABEL = re.compile(
    r"(?<![A-Za-z0-9])(?:C15-[0-9A-Za-z]+|S5[a-e]|P1-S\d+|P0-\d+[a-z]?|P1-\d+[a-z]?|P2a|P3(?:-B)?|"
    r"P4[abc]?|Phase\s+[0-9A-Z]+|方向一|docs/整合|doc\s?\d+|R-(?:INV|SNAP|TH)-\d+|"
    r"W[1-4](?![0-9A-Za-z])|M[1-6](?![0-9A-Za-z])|B6|T0[56]|T18|C[2-7](?![0-9A-Za-z_]))")
RE_STRING = re.compile(r'"(?:\\.|[^"\\])*"')
SELF_DEV_PREFIXES = (
    "src/replication/",
    "src/include/replication/",
    "src/bustub_replica/",
    "src/include/bustub_replica/",
    "test/replica/",
    "test/recovery/",
)
RULES = {
    "R1": "trailing whitespace",
    "R2": "missing space after //",
    "R3": "TODO without owner (use `// TODO(name): action`)",
    "R4": "comment line > 120 cols",
    "R5": "commented-out code (delete it, or `#if 0` + reason)",
    "R6": "public method missing /** one-liner */",
    "R7": "`/////` separator (use `// ---- title ----`)",
    "R8": "missing space between CJK and latin",
    "R9": "missing file banner `//===`",
    "R10": "internal process label in comment (rewrite semantically; keep crash point IDs)",
}


def walk(paths):
    for base in paths:
        base = os.path.join(ROOT, base) if not os.path.isabs(base) else base
        if os.path.isfile(base):
            yield base
            continue
        for dp, dn, fn in os.walk(base):
            dn[:] = [d for d in dn if d not in (".git", "build")]
            for f in fn:
                if f.endswith((".h", ".cpp")):
                    yield os.path.join(dp, f)


def check_file(path, text):
    issues = []
    lines = text.split("\n")
    rel = os.path.relpath(path, ROOT).replace("\\", "/")
    check_process_labels = rel.startswith(SELF_DEV_PREFIXES)
    if not any(RE_BANNER.match(l) for l in lines[:12]):
        issues.append((1, "R9", "缺文件头 banner"))
    in_public = False
    prev_code = ""
    for i, line in enumerate(lines, 1):
        if line.rstrip() != line:
            issues.append((i, "R1", ""))
        m = RE_NOSPACE.match(line)
        if m:
            issues.append((i, "R2", ""))
        if RE_TODO.search(line):
            issues.append((i, "R3", ""))
        if line.lstrip().startswith("//") and len(line) > 120:
            issues.append((i, "R4", ""))
        if RE_SLASHES.match(line) and not RE_BANNER.match(line):
            issues.append((i, "R7", ""))
        stripped = line.strip()
        if (stripped.startswith("//") and RE_COMMENTED_CODE.match(line)
                and not RE_CJK.search(line) and not stripped.endswith(("。", "）", ".", "…"))):
            issues.append((i, "R5", ""))
        probe = RE_PATH_TOKEN.sub(" ", line) if stripped.startswith("//") else line
        if stripped.startswith("//") and RE_CJK_LATIN.search(probe):
            issues.append((i, "R8", ""))
        if check_process_labels:
            comment_part = ""
            if stripped.startswith("//"):
                comment_part = stripped
            elif stripped.startswith("*") or stripped.startswith("/*"):
                comment_part = stripped
            else:
                no_strings = RE_STRING.sub('""', line)
                slash = no_strings.find("//")
                if slash >= 0:
                    comment_part = no_strings[slash:]
            if comment_part and RE_PROCESS_LABEL.search(comment_part):
                issues.append((i, "R10", ""))
        if path.endswith(".h"):
            if RE_PUBLIC.match(line):
                in_public = True
            elif RE_NONPUBLIC.match(line):
                in_public = False
            elif in_public and (RE_METHOD.match(line) or RE_CTOR.match(line)
                                or RE_DTOR.match(line) or (RE_CTOR_START.match(line) and not line.rstrip().endswith((";", "{")))):
                name = stripped.split("(")[0].split()[-1].replace("~", "")
                exempt = ("override" in stripped or "= 0" in stripped or "= default" in stripped
                          or "= delete" in stripped or "operator" in stripped or RE_EXEMPT.match(name))
                if not exempt and not prev_code.endswith("*/"):
                    issues.append((i, "R6", stripped.split("(")[0][:40]))
        if stripped and not stripped.startswith("//"):
            prev_code = stripped
    return issues


def fix_file(path, text):
    lines = text.split("\n")
    out, changed = [], 0
    for line in lines:
        new = line.rstrip()
        m = RE_NOSPACE.match(new)
        if m:
            new = m.group("indent") + "// " + m.group("ch") + new[m.end():]
        if new != line:
            changed += 1
        out.append(new)
    return "\n".join(out), changed


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--path", nargs="*", default=["src"])
    ap.add_argument("--fix", action="store_true")
    ap.add_argument("--top", type=int, default=8)
    ap.add_argument("--fail-on", default="")
    args = ap.parse_args()

    per_rule = Counter()
    per_rule_files = defaultdict(list)
    fixed = 0
    files = list(walk(args.path))
    for f in files:
        text = open(f, encoding="utf-8", errors="replace").read()
        if args.fix:
            new, n = fix_file(f, text)
            if n:
                open(f, "w", encoding="utf-8", newline="\n").write(new)
                fixed += n
                text = new
        rel = os.path.relpath(f, ROOT).replace("\\", "/")
        for line, rule, _ in check_file(f, text):
            per_rule[rule] += 1
            if len(per_rule_files[rule]) < 400:
                per_rule_files[rule].append((rel, line))
    print(f"扫描 {len(files)} 个文件" + (f"；机械修复 {fixed} 行" if args.fix else ""))
    print("-" * 62)
    for r in sorted(RULES):
        print(f"{r}  {per_rule.get(r, 0):6d}  {RULES[r]}")
    print("-" * 62)
    for r in sorted(RULES):
        if not per_rule.get(r):
            continue
        print(f"\n[{r}] 前 {args.top} 处：")
        for rel, line in per_rule_files[r][:args.top]:
            print(f"   {rel}:{line}")
    fails = [r.strip() for r in args.fail_on.split(",") if r.strip()]
    if fails and any(per_rule.get(r) for r in fails):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
