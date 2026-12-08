import re, sys
from pathlib import Path

def read(p):
    with open(p, "r", encoding="utf-8", newline="") as f:
        return f.read()

def strip_comments(s):
    s = re.sub(r"/\*.*?\*/", "", s, flags=re.S)
    s = re.sub(r"//[^\n]*", "", s)
    return s

def replica_server_public(t):
    m = re.search(r"class\s+ReplicaServer\b", t)
    if not m:
        raise SystemExit("class ReplicaServer not found")
    i = t.find("public:", m.end())
    j = t.find("private:", i)
    return t[i:j if j != -1 else len(t)]

def methods(sec):
    sec = strip_comments(sec)
    stmts, cur, depth = [], [], 0
    for ch in sec:
        cur.append(ch)
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                stmts.append("".join(cur)); cur = []
        elif ch == ";" and depth == 0:
            stmts.append("".join(cur)); cur = []
    out = []
    for s in stmts:
        s = re.sub(r"\s+", " ", s).strip()
        if s.startswith("public:"):
            s = s[len("public:"):].strip()
        if not s or s.startswith("using ") or s.startswith("enum "):
            continue
        if "(" in s:
            out.append(s)
    return out

before = read(sys.argv[1]); after = read(sys.argv[2])
sb = replica_server_public(before); sa = replica_server_public(after)
b = methods(sb); a = methods(sa)
bb = re.sub(r"\s+", "", strip_comments(sb)); aa = re.sub(r"\s+", "", strip_comments(sa))
print("ReplicaServer public decls:", len(b), "->", len(a), "| compat(61):", len(b)-4, len(a)-4)
print("PUBLIC_METHODS_EQUAL:", b == a)
print("PUBLIC_BODY_EQUAL:", bb == aa)
if b != a:
    for x in sorted(set(a) ^ set(b)):
        print("DIFF:", x)
sys.exit(0 if b == a and bb == aa and len(b) - 4 == 61 else 1)
