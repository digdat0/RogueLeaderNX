#!/usr/bin/env python3
"""RL-NX (Stage173): turns exact execution counts recorded by the PC test program (switch/pctest, built with
-fprofile-instr-generate) into the profile of the console build. Same sources, so the counts fit; only names that spell 64-bit
types differ ('y'/'x' in Windows names, 'm'/'l' on the console).
usage: py -3 pc_profile.py <out.profdata> [--check <RL-NX.elf>] <weight>,<file.profraw> ..."""
import re, subprocess, sys
from pathlib import Path
LP = 'C:/Program Files/LLVM/bin/llvm-profdata.exe'

def console_name(n):
    head, sep, sym = n.rpartition(';') if ';' in n else ('', '', n)
    if not sep and '.cpp:' in n: head, sep, sym = n.partition(':')
    if not sym.startswith('_Z'): return n
    out, i = ['_Z'], 2
    while i < len(sym):
        ch = sym[i]
        if ch.isdigit():                                    # <length><identifier>
            m = re.match(r'\d+', sym[i:]); k = int(m[0]); j = i + len(m[0])
            if j + k <= len(sym) and (sym[j].isalpha() or sym[j] == '_'): out.append(sym[i:j + k]); i = j + k; continue
            out.append(m[0]); i = j; continue
        if ch == 'L' and i + 1 < len(sym) and sym[i + 1] in 'yxjimlbhstac':  # literal: type, digits, E
            m = re.match(r'L([a-z])(n?\d*)E', sym[i:])
            if m: out.append('L' + {'y': 'm', 'x': 'l'}.get(m[1], m[1]) + m[2] + 'E'); i += len(m[0]); continue
        if sym.startswith('ix', i) and (i == 2 or sym[i - 1] in 'E_' or sym[i - 1].isalnum() and out and out[-1][:1].isdigit()):
            out.append('ix'); i += 2; continue              # operator[]
        out.append({'y': 'm', 'x': 'l'}.get(ch, ch)); i += 1
    return head + sep + ''.join(out)

if __name__ == '__main__':
    args = sys.argv[1:]; elf = None
    if '--check' in args: k = args.index('--check'); elf = args[k + 1]; del args[k:k + 2]
    out = Path(args[0]); text = out.with_suffix('.txt')
    # -sparse: a function the flights never entered gets no profile at all, instead of being treated as cold (another mission may need it)
    subprocess.run([LP, 'merge', '-sparse', '-text', *['-weighted-input=' + a for a in args[1:]], '-o', str(text)], check=True)
    blocks = re.split(r'\n\n', text.read_text(encoding='utf8')); done, names, renamed = [], set(), 0
    for b in blocks:
        lines = b.split('\n'); k = 0
        while k < len(lines) and (lines[k].startswith(('#', ':')) or not lines[k].strip()): k += 1
        if k >= len(lines): done.append(b); continue
        new = console_name(lines[k]); renamed += new != lines[k]; lines[k] = new
        # targets of indirect calls: "<function>:<count>"
        for q in range(k + 1, len(lines)):
            m = re.match(r'(.*_Z.*):(\d+)$', lines[q])
            if m: lines[q] = f'{console_name(m[1])}:{m[2]}'
        names.add(new); done.append('\n'.join(lines))
    text.write_text('\n\n'.join(done), encoding='utf8', newline='\n')
    subprocess.run([LP, 'merge', str(text), '-o', str(out)], check=True)
    print(f'{len(names)} functions, {renamed} renamed, {out.stat().st_size} bytes')
    if elf:
        nm = subprocess.run(['C:/devkitPro/devkitA64/bin/aarch64-none-elf-nm.exe', elf], capture_output=True, text=True).stdout
        have = {l.split()[-1].split('.')[0] for l in nm.splitlines() if l.split()[1:2] and l.split()[-2] in 'tTwW'}
        plain = [n.split(';')[-1] if ';' in n else n.split('.cpp:')[-1] for n in names]
        strict = [n for n in plain if n.startswith('_ZN2rt')]
        print(f'console symbols: {sum(n in have for n in plain)} of all; rt:: {sum(n in have for n in strict)} of {len(strict)} (the rest are inlined there)')
        lost = [n for n in strict if n not in have]; print('\n'.join(lost[::max(1, len(lost) // 12)]))
