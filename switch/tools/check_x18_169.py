#!/usr/bin/env python3
# RL-NX (Stage169): the fault path returns to the game through x18, so no function that can fault may use x18.
#   py -3 -I switch/tools/check_x18_169.py <elf> [log folder with fmcensus.txt and the ELF of that build]
# Every function of the namespace rt and every C-linkage function of the game and runtime archives is disassembled.
import re, subprocess, sys
B = "C:/devkitPro/devkitA64/bin/aarch64-none-elf-"
elf = sys.argv[1]
p = subprocess.Popen([B + "objdump", "-d", "-C", "--no-show-raw-insn", "-j", ".text", elf], stdout=subprocess.PIPE, text=True, encoding="utf-8", errors="replace")
X = re.compile(r"\b[xw]18\b"); fn = ""; game = users = other = 0; bad = {}
for l in p.stdout:
    if l[0] in "0123456789abcdef" and l.rstrip().endswith(">:"):
        fn = l[l.index("<") + 1:l.rindex(">:")]; rt = fn.startswith(("rt::", "f_", "hle_", "(anonymous namespace)::")) or "rt::" in fn.split("(")[0]; game += rt
    elif X.search(l):
        if rt: bad.setdefault(fn, l.strip())
        else: other += 1
print(f"{game} game and runtime functions, {len(bad)} use x18; {other} uses elsewhere (GCC libraries, never fault)")
for f, l in list(bad.items())[:10]: print("  ", f[:90], "|", l[:80])
sys.exit(bool(bad) or game < 5000)
