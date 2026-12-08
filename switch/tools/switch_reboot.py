#!/usr/bin/env python3
"""RL-NX: Capability-gated reboot15 diagnostics and reboot client (stdlib only).

py -3 -I switch/tools/switch_reboot.py caps
py -3 -I switch/tools/switch_reboot.py diag
py -3 -I switch/tools/switch_reboot.py plan --entry N --list 0 --kipmatch EXISTING_KIP
py -3 -I switch/tools/switch_reboot.py reboot --entry N --list 0 --kipmatch EXISTING_KIP

Use the console's verified existing stock-clock boot entry. A real reboot always
performs a dry run first. Default nounlock avoids the module's JPEG-size unlock
heuristic; --auto-unlock opts into it. No payload override, hardware override,
general file or clock controls are exposed. Close the game and retrieve its log
before rebooting. See switch_remote.md for installation and testing procedure.
"""
import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import re
import socket
import time

PROJECT = Path(__file__).resolve().parents[2]


def receive(sock, seconds, stop):
    # RL-NX: Replies can span several lines/packets; bound the total response size.
    deadline = time.monotonic() + seconds
    pending = b''
    lines = []
    total = 0
    while time.monotonic() < deadline:
        sock.settimeout(min(.5, max(.01, deadline - time.monotonic())))
        try:
            data = sock.recv(4096)
        except socket.timeout:
            continue
        if not data:
            return lines, True
        total += len(data)
        if total > 65536:
            raise RuntimeError('Oversized command response')
        pending += data
        while b'\n' in pending:
            line, pending = pending.split(b'\n', 1)
            line = line.decode('ascii', errors='replace').strip()
            if line:
                lines.append(line)
                if stop(line):
                    return lines, False
    return lines, False


def send(sock, command):
    if any(c in command for c in ('\r', '\n', '\x00')):
        raise ValueError('Command must be one line')
    # RL-NX: Supplied reboot15 client uses an empty line to flush stdout replies.
    sock.sendall((command + '\r\n\r\n').encode('ascii'))


def query(host, port, command, stop, seconds=5):
    with socket.create_connection((host, port), timeout=5) as sock:
        send(sock, command)
        return receive(sock, seconds, stop)[0]


def caps(host, port):
    lines = query(host, port, 'rebootCaps', lambda line: line.startswith('rebootTo 1 '))
    for line in lines:
        match = re.match(r'^rebootTo 1 .*\buptime=(\d+)\b', line)
        if match:
            return {'uptime': int(match[1]), 'reply': line}
    raise RuntimeError('No reboot15 capability/uptime reply; getVersion=2.5 alone is insufficient')


def refused(lines):
    return any(('GUARD:' in line and 'GUARD ok' not in line) or
               any(word in line.lower() for word in ('aborting', 'failed rc=', 'unreadable', 'usage:', 'no reboot (guard)'))
               for line in lines)


def command(args, dry=False):
    # RL-NX: Never enable an OC kip to satisfy this third-party guard.
    if not 1 <= args.entry <= 15 or args.list not in (0, 1):
        raise ValueError('Use a verified existing entry 1..15 and list 0/1')
    text = f'rebootTo {args.entry} {args.list}'
    if dry:
        text += ' dry'
    if not args.auto_unlock:
        text += ' nounlock'
    if args.kipmatch:
        if not re.fullmatch(r'[A-Za-z0-9_./*+-]+', args.kipmatch):
            raise ValueError('kipmatch must be a nonempty filename pattern without spaces/control characters')
        text += ' kipmatch=' + args.kipmatch
    return text


def reset_verified(before, after, elapsed):
    # RL-NX: Prove a new boot epoch, not just a dropped socket/sysmodule restart.
    return (before >= 10 and elapsed >= 0 and 0 <= after <= elapsed + 5 and
            after + 2 < before + elapsed)


def run(args):
    if args.action == 'diag':
        lines = query(args.host, args.port, 'pixelDiag', lambda line: line.startswith('pixelDiag '))
        if not any(line.startswith('pixelDiag ') for line in lines):
            raise RuntimeError('No pixelDiag reply; unsupported module or unavailable service')
        print('\n'.join(lines))
        return
    before = caps(args.host, args.port)
    print(before['reply'], flush=True)
    if args.action == 'caps':
        return
    dry = query(args.host, args.port, command(args, dry=True),
                lambda line: refused([line]) or '[reboot] dry:' in line, seconds=25)
    print('\n'.join(dry), flush=True)
    if refused(dry) or not any('[reboot] dry:' in line for line in dry):
        raise RuntimeError('Dry run refused or incomplete; no live reboot was sent')
    if args.action == 'plan':
        return
    if before['uptime'] < 10:
        raise RuntimeError('Wait until console uptime is at least 10 seconds for an unambiguous reset check')
    # RL-NX: Real reboot is explicitly requested by this subcommand; no real device was used in local tests.
    audit = {'host': args.host, 'target': command(args), 'dry': dry, 'before': before,
             'requested_utc': datetime.now(timezone.utc).isoformat()}
    root = PROJECT / 'build-switch/tmp/reboot-audit'
    root.mkdir(parents=True, exist_ok=True)
    path = root / (datetime.now().strftime('%Y%m%d-%H%M%S-%f') + '.json')
    with path.open('x', encoding='utf-8') as file:
        json.dump(audit, file, indent=2)
    started = time.monotonic()
    with socket.create_connection((args.host, args.port), timeout=5) as sock:
        send(sock, command(args))
        lines, lost = receive(sock, 25, lambda line: refused([line]) or '[reboot] rebooting' in line or 'still running' in line)
        print('\n'.join(lines), flush=True)
        if refused(lines):
            raise RuntimeError('Live command refused; no confirmed reboot')
        # RL-NX: Probe the original socket; a new connection alone cannot prove a reboot.
        deadline = started + 60
        while not lost and time.monotonic() < deadline:
            try:
                send(sock, 'getVersion')
                _, lost = receive(sock, 3, lambda line: bool(re.fullmatch(r'\d+\.\d+', line)))
            except OSError:
                lost = True
            if not lost:
                time.sleep(1)
    if not lost:
        raise RuntimeError('Original socket did not close; no confirmed reboot')
    print('Original connection closed; waiting for console uptime reset...', flush=True)
    deadline = started + 300
    while time.monotonic() < deadline:
        try:
            after = caps(args.host, args.port)
        except (OSError, RuntimeError):
            time.sleep(2)
            continue
        elapsed = time.monotonic() - started
        if not reset_verified(before['uptime'], after['uptime'], elapsed):
            raise RuntimeError('Console replied without a verified uptime reset; do not count this as a reboot')
        print(f"REBOOT VERIFIED: uptime {before['uptime']} -> {after['uptime']} seconds; elapsed {elapsed:.1f}s", flush=True)
        print('Capture a screenshot and verify/unlock HOME before launching the next pass.')
        return
    raise RuntimeError('Console did not return within 300 seconds; reboot unverified')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--host', default='192.168.4.24')
    parser.add_argument('--port', type=int, default=6000)
    subs = parser.add_subparsers(dest='action', required=True)
    subs.add_parser('caps'); subs.add_parser('diag')
    for action in ('plan', 'reboot'):
        sub = subs.add_parser(action)
        sub.add_argument('--entry', required=True, type=int)
        sub.add_argument('--list', type=int, choices=(0, 1), default=0)
        sub.add_argument('--kipmatch', default='')
        sub.add_argument('--auto-unlock', action='store_true')
    args = parser.parse_args()
    if args.action in ('plan', 'reboot'):
        command(args)  # RL-NX: Reject invalid input before connecting.
    run(args)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, RuntimeError) as error:
        raise SystemExit(str(error))
