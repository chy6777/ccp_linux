"""校验《代码数据流_从界面到数据库.md》里所有 `文件名:行号 函数名()` 节点。

判定标准（宽松但能抓到真错）：
  1) 行号不能越界，文件名必须真实存在；
  2) 节点旁边（前或后）的那个标识符必须是被引文件里**真实定义的函数**；
  3) 引用的行号要么落在该函数的函数体范围内（树里常引分支那一行，方便直接下断点），
     要么该函数名出现在引用行的 ±8 行内（定义行的常见写法）。
"""
import re, os, glob

ROOT = r"E:/school/network_protocol_design_practice/lab3/ccp"
DOC = r"E:/school/network_protocol_design_practice/lab3/辅助理解/代码数据流_从界面到数据库.md"

paths = {}
for pat in ("src/*.c", "include/*.h", "sql/*.sql"):
    for f in glob.glob(os.path.join(ROOT, pat)):
        paths[os.path.basename(f)] = f
files = {k: open(v, encoding="utf-8", errors="replace").read().splitlines() for k, v in paths.items()}
doc = open(DOC, encoding="utf-8").read().splitlines()

DEF = re.compile(r"^[A-Za-z_][A-Za-z0-9_ \*]*\b([A-Za-z_][A-Za-z0-9_]*)\s*\([^;{]*\)?\s*\{?\s*$")

def func_ranges(name):
    """返回 {函数名: [(起, 止), ...]}，止 = 花括号配平的那一行。"""
    out = {}
    lines = files[name]
    i = 0
    while i < len(lines):
        m = DEF.match(lines[i])
        if m and "{" in "".join(lines[i:i + 3]):
            fn = m.group(1)
            depth = 0
            started = False
            j = i
            while j < len(lines):
                for ch in lines[j]:
                    if ch == "{":
                        depth += 1
                        started = True
                    elif ch == "}":
                        depth -= 1
                if started and depth <= 0:
                    break
                j += 1
            out.setdefault(fn, []).append((i + 1, min(j + 1, len(lines))))
            i = j + 1
            continue
        i += 1
    return out

RANGES = {k: func_ranges(k) for k in files}

FULL = re.compile(r"(?<![A-Za-z0-9_/])([A-Za-z_0-9]+\.(?:c|h|sql)):(\d{1,5})")
LETTER = re.compile(r"(?<![A-Za-z0-9_])([GSMPUNT]):(\d{1,5})")
POST = re.compile(r"^\s*[*`\u3010\u3011]*\s*([A-Za-z_][A-Za-z_0-9]{2,})")
PRE = re.compile(r"([A-Za-z_][A-Za-z_0-9]{2,})\s*(?:\([^)]*\))?\s*[*`\u3010\u3011]*\s*$")

out_of_range, suspect, unknown_file, letter_left, bad_symbol = [], [], [], [], []
total = 0

for i, line in enumerate(doc, 1):
    for m in LETTER.finditer(line):
        letter_left.append((i, m.group(0), line.strip()[:110]))
    for m in FULL.finditer(line):
        key, num = m.group(1), int(m.group(2))
        total += 1
        src = files.get(key)
        if src is None:
            unknown_file.append((i, key, num, line.strip()[:110]))
            continue
        if num < 1 or num > len(src):
            out_of_range.append((i, key, num, line.strip()[:110]))
            continue
        cands = []
        mq = POST.match(line[m.end():])
        if mq:
            cands.append(mq.group(1))
        mp = PRE.search(line[:m.start()])
        if mp:
            cands.append(mp.group(1))
        # 只认「确实是被引文件里的函数」的候选，否则整条跳过（避免抓到中文/常量误判）
        real = [c for c in cands if c in RANGES[key]]
        if not real:
            continue
        ok = False
        for c in real:
            for a, b in RANGES[key][c]:
                if a <= num <= b:
                    ok = True
            if not ok and re.search(r"\b" + re.escape(c) + r"\b", "\n".join(src[max(0, num - 8):num + 7])):
                ok = True
        if not ok:
            suspect.append((i, key, num, "|".join(real), line.strip()[:110]))

print("refs:", total, "| unknown file:", len(unknown_file), "| out of range:", len(out_of_range),
      "| suspect:", len(suspect), "| 残留单字母缩写:", len(letter_left))
for title, arr in (("UNKNOWN FILE", unknown_file), ("OUT OF RANGE", out_of_range), ("残留单字母缩写", letter_left)):
    print(f"=== {title} ===")
    for o in arr:
        print(f"doc:{o[0]}  {o[1]}:{o[2] if len(o) > 2 else ''}   {o[-1]}")
print("=== SUSPECT（函数名与行号对不上） ===")
for s in suspect:
    print(f"doc:{s[0]}  {s[1]}:{s[2]}  want={s[3]}")
    print("     " + s[4])
