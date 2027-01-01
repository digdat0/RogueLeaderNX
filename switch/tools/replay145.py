"""RL-NX Stage 145. Start at the matching paused checkpoint with minus closed.
Explicit --run sends MINUS, RIGHT, UP, A on Stage 146+, verifies the armed tape, then closes minus.
No saves, reboots, settings edits, automatic launch or repeated attempts at input.
"""
import argparse
from datetime import datetime
from pathlib import Path
import re
import time

import benchmark145 as bench
import input_tape
import switch_remote as remote


def get(args, what):
    with remote.ftp_session(args) as ftp:
        return remote.retrieve(ftp, 'logs/' + what)


def latest(args):
    with remote.ftp_session(args) as ftp:
        files = remote.file_names(remote.listing(ftp, 'logs'))
        return max((n for n in files if re.fullmatch(r'input-\d{6}\.r2i', n)), default=None)


def preflight(lines, build, mission):
    if not lines or f' {build},' not in lines[0] or not lines[0].startswith('RogueLeader-NX v'):
        raise ValueError('Unexpected game/build')
    menu, prof, craft = False, False, None
    for line in lines:
        if 'perf: panel ' in line:
            menu = 'panel open' in line
        if '[prof] on' in line:
            prof = True
        if '[prof] stopped' in line or '[prof] off' in line:
            prof = False
        m = re.search(r'craft\s*\] mission (\d+): craft (\w+)', line)
        if m:
            craft = int(m[1]), m[2]
    if menu or prof or mission != craft or not any('[pm-145]' in l for l in lines[-250:]):
        raise ValueError('Check mission/craft, minus closed, PERF LOG on and profiler off')
    if any('armed replay ' in l or 'armed recording' in l for l in lines):
        raise ValueError('Use a fresh boot so there is no active or previous tape')


def replay_selected(before, current):
    # RL-NX: a missed tab press would place the cursor on UPDATE.
    if not current.startswith(before):
        return False
    events = re.findall(rb'perf: panel (?:open|closed)|navigation tab=\d+ replay=\d+', current[len(before):])
    return events == [b'perf: panel open', b'navigation tab=1 replay=1']


def run(args):
    folder = remote.unique_dir(args.output, datetime.now().strftime('bench-%Y%m%d-%H%M%S'))
    print('Evidence', folder, flush=True)
    tape = args.run
    info = input_tape.inspect(tape)
    if latest(args) != tape.name or get(args, tape.name) != tape.read_bytes():
        raise ValueError('Latest console tape must match the local recording byte for byte')
    remote.save_new(folder / tape.name, tape.read_bytes())
    initial = folder / 'before.txt'
    remote.save_new(initial, get(args, 'log.txt'))
    preflight(bench.perf.session_lines(initial), args.build, (args.mission, args.craft))
    with remote.Bot(args.host, args.bot_port) as bot:
        def check():
            if bot.ask('getTitleID').upper() != args.title.upper():
                raise RuntimeError('Unexpected running title')
        check()
        bot.shot(folder / 'before.jpg')
        debug = args.build >= 4865
        for button in (('MINUS','L' if args.build >= 5009 else 'DLEFT','DUP','A') if debug else ('MINUS','DUP','A')):
            if debug and button == 'A' and not replay_selected(initial.read_bytes(), get(args, 'log.txt')):
                raise RuntimeError('Debug INPUT REPLAY selection unconfirmed. Check R2_DEBUG_MENU and console.')
            check()
            bot.hold([button], 150)
            time.sleep(.45)
        # Fail closed. Do not send any more inputs unless the runtime itself
        # confirmed the expected count/CRC and the replay is still armed.
        for _ in range(4):
            time.sleep(2)
            text = get(args, 'log.txt').decode('utf8','replace')
            match = re.search(r'armed replay .* samples=(\d+) crc=(\w+) id=(\d+)', text)
            if match:
                break
        if (not match or int(match[1]) != info['samples'] or match[2].lower() != info['crc32']
                or 'perf: panel closed' in text[match.end():] or 'replay aborted' in text[match.end():]):
            raise RuntimeError('Cannot verify arm. Check console before continuing')
        seq = int(match[3])
        check()
        bot.hold(['MINUS'], 150)
    # Keep FTP and screenshots out of the expected timed interval.
    time.sleep(info['nominal_vi_seconds'] + 4)
    for attempt in range(10):
        data = get(args, 'log.txt')
        lines = data.decode('utf8','replace').splitlines()
        if seq in bench.completed(lines):
            break
        if any('replay aborted' in l or 'VI rate differs' in l for l in lines):
            break
        time.sleep(6)
    path = folder / 'log.txt'
    remote.save_new(path, data)
    if seq not in bench.completed(lines):
        raise RuntimeError('Interrupted or incomplete tape, see saved log')
    with remote.Bot(args.host, args.bot_port) as bot:
        if bot.ask('getTitleID').upper() == args.title.upper():
            bot.shot(folder / 'after.jpg')
    bench.compare(path, args.previous, seq, args.previous_replay)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--run', type=Path, required=True, help='local copy of last saved tape')
    p.add_argument('--title', required=True, help='expected running takeover title ID')
    p.add_argument('--build', type=int, required=True)
    p.add_argument('--mission', type=int, required=True)
    p.add_argument('--craft', required=True)
    p.add_argument('--previous', type=Path)
    p.add_argument('--previous-replay', type=int)
    p.add_argument('--output', type=Path, default=Path('build-switch/tmp'))
    p.add_argument('--host', default='192.168.4.24')
    p.add_argument('--bot-port', type=int, default=6000)
    p.add_argument('--ftp-port', type=int, default=5000)
    p.add_argument('--ftp-user')
    args = p.parse_args()
    if bool(args.previous) != bool(args.previous_replay):
        p.error('Specify both reference log and reference replay ID')
    run(args)
