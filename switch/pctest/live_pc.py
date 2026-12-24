# RL-NX (Stage173): steers a running PC test program. usage: py -3 live_pc.py start [KEY=VALUE...] | press "<script>" [seconds] | stop
# press writes the script (times count from now, 60 per second), waits, and makes live.png from the last pictures.
import subprocess, sys, time
from pathlib import Path
root = Path(__file__).resolve().parents[2]; pc = root / 'build-switch/pc'; out = pc / 'runs/live'; pad = pc / 'pad.txt'; pidf = out / 'pid'
cmd = sys.argv[1]
if cmd == 'start':
    out.mkdir(parents=True, exist_ok=True)
    for f in out.glob('*.ppm'): f.unlink()
    pad.unlink(missing_ok=True)
    p = subprocess.Popen([str(pc / 'rlnx_pc.exe'), 'E:/ryujinx_test/portable/sdcard/switch/RogueLeader-NX/game.iso', str(pc / 'base.cfg'), f'R2_SHOT_DIR={out.as_posix()}',
                          'R2_SHOT_EVERY=10', f'R2_PAD_FILE={pad.as_posix()}', *sys.argv[2:]], cwd=pc, stdout=open(out / 'log.txt', 'wb'), stderr=subprocess.STDOUT, creationflags=0x08000008)
    pidf.write_text(str(p.pid)); print('started', p.pid)
elif cmd == 'stop':
    subprocess.run(['taskkill', '/F', '/PID', pidf.read_text()], capture_output=True)
else:
    from PIL import Image, ImageDraw
    old = set(out.glob('*.ppm'))
    tmp = pad.with_suffix('.tmp'); tmp.write_text(sys.argv[2]); tmp.replace(pad)
    time.sleep(float(sys.argv[3]) if len(sys.argv) > 3 else 6)
    new = sorted(set(out.glob('*.ppm')) - old)[:-1]
    n = 9; pick = new if len(new) <= n else [new[(i + 1) * len(new) // n - 1] for i in range(n)]
    sheet = Image.new('RGB', (1260, 3 * 252)); d = ImageDraw.Draw(sheet)
    for i, f in enumerate(pick):
        x, y = i % 3 * 420, i // 3 * 252; sheet.paste(Image.open(f).resize((420, 236)), (x, y + 14)); d.text((x + 2, y), f.stem, fill='white')
    sheet.save(pc / 'live.png')
    for f in old: f.unlink(missing_ok=True)
    print(*[l.rstrip()[:160] for l in open(out / 'log.txt', errors='replace') if '[' in l and ('[mode]' in l or 'fatal' in l.lower())][-8:], sep='\n')
