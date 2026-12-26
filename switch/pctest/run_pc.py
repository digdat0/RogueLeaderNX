# RL-NX (Stage173): runs the PC test program for a while and stops only it. Output: build-switch/pc/runs/<name>/
#   py -3 -I run_pc.py <name> <seconds> [KEY=VALUE...]
import os, subprocess, sys, time
from pathlib import Path
root = Path(__file__).resolve().parents[2]; pc = root / 'build-switch/pc'
# RL-NX (Stage173): the game quietly falls back to 960x720 for a size it does not know ("2" did that to every PC run before 2026-12-23 09:40).
import re
KEYS = re.findall(r'^    \{"([^"]+)"', (root / 'src/runtime/gfx/resolution.h').read_text(encoding='utf-8'), re.M); assert '1280x720' in KEYS
for a in sys.argv[3:]:
    if a.startswith('R2_RESOLUTION=') and a[14:] not in KEYS: sys.exit(f'{a}: not a size the game knows, use one of {KEYS}')
name, secs = sys.argv[1], float(sys.argv[2])
exe = next((a[4:] for a in sys.argv[3:] if a.startswith('EXE=')), 'rlnx_pc.exe')
# RL-NX (Stage186): WANT=<free bytes the mission reports>: a lost menu press leads to another mission; stop at once then, exit 3
want = next((a[5:] for a in sys.argv[3:] if a.startswith('WANT=')), None)
MISSIONS = '10572736 11966176 8693056 15411712 5409920 7460832 8228544 12020416 9786016 14306656 7865664 13972480 10207040 7965792 6037120 8766784'.split()
opts = [a for a in sys.argv[3:] if not a.startswith(('EXE=', 'WANT=', 'ISO='))]
out = pc / 'runs' / name; out.mkdir(parents=True, exist_ok=True)
for f in out.glob('*.ppm'): f.unlink()
iso = next((a[4:] for a in sys.argv[3:] if a.startswith('ISO=')), 'E:/ryujinx_test/portable/sdcard/switch/RogueLeader-NX/game.iso')  # RL-NX (Stage186): ISO=<image>
with open(out / 'log.txt', 'wb') as log:
    p = subprocess.Popen([str(pc / exe), iso, str(pc / 'base.cfg'), f'R2_SHOT_DIR={out.as_posix()}', *opts],
                         cwd=pc, stdout=log, stderr=subprocess.STDOUT, creationflags=0x08000000,
                         env=dict(os.environ, **dict(a.split('=', 1) for a in opts)))  # RL-NX (Stage186): switches read before main() never saw the arguments (R2_STATE_VERIFY checked nothing in Stage 175)
    t = time.time()
    wrong = None
    while p.poll() is None and time.time() - t < secs and not wrong:
        time.sleep(.25 if not want else 1)
        if want:
            seen = [m for m in re.findall(r'shared data loaded (\d+)', (out / 'log.txt').read_text(errors='replace')) if m in MISSIONS]
            if seen and seen[0] != want: wrong = seen[0]
            elif seen: want = None
    code = p.poll()
    if code is None: p.kill(); p.wait()
if wrong: print(f'WRONG MISSION {wrong}'); sys.exit(3)
print('stopped after the time limit' if code is None else f'ended by itself, exit code {code & 0xffffffff:#x}', f'{time.time() - t:.0f} s')
# RL-NX (Stage175): four flights with dropped draws were taken for clean ones because nothing looked for this line
text = (out / 'log.txt').read_text(errors='replace'); full = text.count('frame buffers full'); wrong = text.count('R2_STATE_VERIFY:')
mib = [int(x) for x in re.findall(r'arrays sent: \d+ \((\d+) MiB\)', text)]
print(f'CHECK dropped-draw frames {full}, verify errors {wrong}, arrays MiB per 120 frames: mean {sum(mib) / max(1, len(mib)):.0f}, highest {max(mib, default=0)}', '<<< BAD' if full or wrong else 'ok')
shots = sorted(out.glob('*.ppm'))
if shots:
    from PIL import Image, ImageDraw
    pick = shots if len(shots) <= 30 else [shots[i * len(shots) // 30] for i in range(30)]
    w, h = 320, 180; cols = 5
    sheet = Image.new('RGB', (w * cols, (h + 12) * ((len(pick) + cols - 1) // cols)))
    d = ImageDraw.Draw(sheet)
    for i, f in enumerate(pick):
        x, y = i % cols * w, i // cols * (h + 12)
        try: sheet.paste(Image.open(f).resize((w, h)), (x, y + 12))
        except Exception: pass
        d.text((x + 2, y), f.stem, fill='white')
    sheet.save(out / 'sheet.png'); print(len(shots), 'pictures, sheet.png')
