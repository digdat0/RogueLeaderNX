"""Reproduce Stage 143 Sample-PGO and linker inputs using the original 4858 ELF."""
import argparse
import bisect
from collections import Counter, defaultdict
from pathlib import Path
import re
import subprocess

import prof_report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", type=Path)
    parser.add_argument("elf", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--prefix", default="C:/devkitPro/devkitA64/bin/aarch64-none-elf-")
    parser.add_argument("--profdata", default="C:/Program Files/LLVM/bin/llvm-profdata.exe")
    args = parser.parse_args()
    parts = (5, 6, 7, 11, *range(18, 25), 31, 32)
    head, rows = prof_report.merge([args.logs / f"profile-{i:03}.txt" for i in parts])
    build_id = "8434ce46483bc742d47d736188f0c6f644afef4c"
    notes = subprocess.check_output([args.prefix+"readelf", "-n", args.elf], text=True)
    if build_id not in notes or head["build"] != "Dec 19 2026 07:59:47":
        parser.error("Expected original build 4858 reports and matching console ELF")
    nm = subprocess.check_output([args.prefix+"nm", "-n", args.elf], text=True, errors="replace")
    symbols = {int(a, 16): name for a, name in re.findall(r"^([0-9a-f]+) [TtWw] (\S+)", nm, re.M)}
    bias = int(head["anchor"], 16) - next(a for a,n in symbols.items() if n=="rl_nx_prof_anchor")
    starts = sorted(symbols)
    counts, pcs = Counter(), Counter()
    for role, count, pc, _ in rows:
        addr = pc - bias
        if role != 0 or not starts[0] <= addr < starts[-1]:
            continue
        entry = starts[bisect.bisect_right(starts, addr)-1]
        name = symbols[entry]
        counts[name] += count
        if name.startswith("_ZN2rt") and "f_" in name:
            pcs[entry, addr] += count

    addresses = sorted({x for pair in pcs for x in pair})
    lines = subprocess.run([args.prefix+"addr2line", "-e", args.elf], check=True,
                           input="".join(f"{x:x}\n" for x in addresses), text=True,
                           capture_output=True).stdout.splitlines()
    loc = dict(zip(addresses, lines, strict=True))
    out = defaultdict(Counter)
    for (entry, addr), value in pcs.items():
        a,b = [loc[i].split(" (")[0].rsplit(":", 1) for i in (entry, addr)]
        if a[0]==b[0] and "code_" in a[0] and a[1].isdigit() and b[1].isdigit():
            delta = int(b[1])-int(a[1])
            if 0 <= delta < 65535:
                out[symbols[entry]][delta] += value
    if len(out)!=1475 or sum(sum(c.values()) for c in out.values())!=51738:
        parser.error("Unexpected line counts, check the selected reports and toolchain")
    args.out.mkdir(exist_ok=True, parents=True)
    profile = args.out/"gameplay.txt"
    with profile.open("w") as stream:
        for name, c in out.items():
            print(f"{name}:{sum(c.values())}:0", file=stream)
            for k, v in sorted(c.items()):
                print(f" {k}: {v}", file=stream)
    old = Path(__file__).resolve().parents[1]/"profiles"/"4846"
    subprocess.run([args.profdata, "merge", "--sample", old/"combined.prof", profile,
                    "-o", args.out/"combined.prof"], check=True)
    names = [n for n,v in counts.most_common() if re.fullmatch(r"[_A-Za-z0-9.]+", n)
             and not n.startswith(("OUTLINED", "_start")) and v>=10][:350]
    names += re.findall(r"\*\(\.text\.hot\.([^*]+)\*\)", (old/"order.txt").read_text())
    entries = "".join(f"  *(.text.hot.{n}*)\n  *(.text.{n}*)\n" for n in dict.fromkeys(names))
    (args.out/"order.txt").write_text(".text : {\n  *(.crt0)\n"+entries+"}\n")


if __name__ == "__main__":
    main()
