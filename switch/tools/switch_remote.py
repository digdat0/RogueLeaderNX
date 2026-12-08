#!/usr/bin/env python3
"""RL-NX: Remote testing over sys-botbase and sys-ftpd (Python standard library only).

From E:/Red Two/RL-NX in PowerShell:
  py -3 -I switch/tools/switch_remote.py status
  py -3 -I switch/tools/switch_remote.py shot
  py -3 -I switch/tools/switch_remote.py click MINUS
  py -3 -I switch/tools/switch_remote.py hold A 300
  py -3 -I switch/tools/switch_remote.py stick LEFT 0.2 0.0 500
  py -3 -I switch/tools/switch_remote.py logs
  py -3 -I switch/tools/switch_remote.py get config/settings.cfg downloaded.cfg
  py -3 -I switch/tools/switch_remote.py put build-switch/tmp/stage30/v21/RL-NX-stage30.nro RL-NX-4656.nro

Default host: 192.168.4.24; TCP bot 6000, FTP 5000. --host overrides the host.
FTP defaults to anonymous unless --ftp-user / RLNX_FTP_USER is set. Password:
RLNX_FTP_PASSWORD or an interactive hidden prompt. No passwords are saved.
Remote file access is confined to /switch/RogueLeader-NX. No delete, memory-write,
kill, or clock-changing command is exposed. put refuses existing files unless
--replace is supplied; replacements are backed up locally before writing.
Exit the running game before replacing its NRO/settings. Settings take effect on
the next launch; use the minus menu for live A/B changes. Capture/transfer files
between timed hardware passes, not during a performance measurement.

Protocol references (implementation written for RL-NX):
https://github.com/masagrator/sys-botbase/blob/master/commands.md
Community workflow inspected, not executed or incorporated:
https://github.com/ChanseyIsTheBest/renut_nx_ultimate_base/blob/9dde1bdeb2142d924baab4b48b3a344eb9195d3b/tools/switch_remote.py
"""
import argparse
from contextlib import contextmanager
from datetime import datetime
import ftplib
import getpass
import hashlib
import io
import json
import os
from pathlib import Path
import posixpath
import socket
import time

PROJECT = Path(__file__).resolve().parents[2]
SD_ROOT = '/switch/RogueLeader-NX'
BUTTONS = set('A B X Y L R ZL ZR PLUS MINUS HOME CAPTURE DUP DDOWN DLEFT DRIGHT LSTICK RSTICK'.split())


def unique_dir(parent, name):
    parent = Path(parent)
    parent.mkdir(parents=True, exist_ok=True)
    for n in range(1000):
        path = parent / (name if n == 0 else f'{name}-{n:02d}')
        try:
            path.mkdir()
            return path
        except FileExistsError:
            continue
    raise RuntimeError('Too many existing session folders')


def sd_path(path=''):
    # RL-NX: Prevent traversal, FTP command injection and Windows/Git Bash path conversion.
    if any(c in path for c in ('\r', '\n', '\x00', ':')):
        raise ValueError('Use an SD path relative to the RL-NX folder, without control characters')
    result = posixpath.normpath(posixpath.join(SD_ROOT, path.replace('\\', '/')))
    if result != SD_ROOT and not result.startswith(SD_ROOT + '/'):
        raise ValueError('Remote file access must stay inside ' + SD_ROOT)
    return result


def button(value):
    value = value.upper()
    if value not in BUTTONS:
        raise ValueError('Unknown button: ' + value)
    return value


class Bot:
    def __init__(self, host, port=6000):
        self.sock = socket.create_connection((host, port), timeout=10)
        self.sock.settimeout(30)
        self.stream = self.sock.makefile('rb')

    def close(self):
        self.stream.close()
        self.sock.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def send(self, command):
        if '\r' in command or '\n' in command:
            raise ValueError('Command must be one line')
        self.sock.sendall((command + '\r\n').encode('ascii'))

    def ask(self, command):
        self.send(command)
        for _ in range(2):
            line = self.stream.readline(16 * 1024 * 1024)
            if not line.endswith(b'\n'):
                raise RuntimeError('Incomplete or oversized sys-botbase response')
            text = line.decode('ascii').strip()
            if text != command:  # RL-NX: tolerate an enabled command echo without changing server config.
                return text
        raise RuntimeError('No command reply after echo')

    def shot(self, path):
        reply = self.ask('pixelPeek')
        if reply.startswith('ERR '):  # RL-NX: reboot15 returns explicit capture failures.
            raise RuntimeError(reply + '; inspect with switch_reboot.py diag')
        data = bytes.fromhex(reply)
        if not data.startswith(b'\xff\xd8') or not data.endswith(b'\xff\xd9'):
            raise RuntimeError('pixelPeek did not return a complete JPEG')
        path = Path(path)
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open('xb') as f:
            f.write(data)
        return len(data)

    def hold(self, buttons, ms):
        buttons = [button(b) for b in buttons]
        if not 50 <= ms <= 120000:
            raise ValueError('Hold duration must be 50..120000 ms')
        held = []
        try:
            for b in buttons:
                self.send('press ' + b)
                held.append(b)
            time.sleep(ms / 1000)
        finally:
            for b in reversed(held):
                self.send('release ' + b)
            time.sleep(0.15)  # RL-NX: allow the server to process releases before closing its socket.

    def stick(self, which, x, y, ms):
        which = which.upper()
        if which not in ('LEFT', 'RIGHT') or not (-1 <= x <= 1 and -1 <= y <= 1) or not 50 <= ms <= 120000:
            raise ValueError('Stick LEFT/RIGHT, axes -1..1, duration 50..120000 ms')
        axis = lambda n: round(n * (32768 if n < 0 else 32767))
        try:
            self.send(f'setStick {which} {axis(x)} {axis(y)}')
            time.sleep(ms / 1000)
        finally:
            self.send(f'setStick {which} 0 0')
            time.sleep(0.15)


@contextmanager
def ftp_session(args):
    ftp = ftplib.FTP()
    try:
        ftp.connect(args.host, args.ftp_port, timeout=20)
        if args.ftp_user:
            password = os.environ.get('RLNX_FTP_PASSWORD')
            if password is None:
                password = getpass.getpass('Switch FTP password: ')
            ftp.login(args.ftp_user, password)
        else:
            ftp.login()
        ftp.voidcmd('TYPE I')
        yield ftp
    finally:
        try:
            ftp.quit()
        except (OSError, EOFError, ftplib.Error):
            ftp.close()


def retrieve(ftp, remote):
    # RL-NX: sys-ftpd can transiently return 451 between consecutive data transfers.
    for attempt in range(3):
        data = io.BytesIO()
        time.sleep(0.3)
        try:
            ftp.retrbinary('RETR ' + sd_path(remote), data.write, blocksize=65536)
            return data.getvalue()
        except ftplib.error_temp:
            if attempt == 2:
                raise
            time.sleep(0.5 * (attempt + 1))


def save_new(path, data):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open('xb') as f:
        f.write(data)


def listing(ftp, remote):
    # RL-NX: Retry read-only directory transfers without duplicating partial results.
    for attempt in range(3):
        lines = []
        time.sleep(0.3)
        try:
            ftp.retrlines('LIST ' + sd_path(remote), lines.append)
            return lines
        except ftplib.error_temp:
            if attempt == 2:
                raise
            time.sleep(0.5 * (attempt + 1))


def file_names(lines):
    for line in lines:
        fields = line.split(None, 8)
        if len(fields) == 9 and fields[0].startswith('-'):
            name = fields[8]
            if name in ('.', '..') or '/' in name or '\\' in name:
                raise ValueError('Unexpected remote directory entry')
            yield name


def collect_logs(args):
    # RL-NX: Read the current build stamp before interpreting any hardware evidence.
    # RL-NX: This console's sys-ftpd-light stalls on reused data sessions; reconnect per file.
    def snapshot_read(remote, directory=False):
        for attempt in range(2):
            try:
                with ftp_session(args) as ftp:
                    return listing(ftp, remote) if directory else retrieve(ftp, remote)
            except (OSError, EOFError, ftplib.error_temp):
                if attempt == 1:
                    raise
                time.sleep(1)
    data = snapshot_read('logs/log.txt')
    stamp = data.decode('utf-8', errors='replace').splitlines()[0]
    print(stamp, flush=True)
    if not stamp.startswith('RogueLeader-NX v'):
        raise RuntimeError('Unexpected console log; not importing as RL-NX hardware evidence')
    names = list(file_names(snapshot_read('logs', directory=True)))
    if args.output:
        folder = Path(args.output)
        folder.mkdir(parents=True, exist_ok=False)
    else:
        folder = unique_dir(Path('E:/ROGUELEADER-NXLOGS'), datetime.now().strftime('LOGS %m%d%Y-%H%M'))
    save_new(folder / 'log.txt', data)
    failures = []  # RL-NX: A failed archive must not hide successful evidence or be called complete.
    for name in sorted(names) + ['../config/settings.cfg']:
        if name == 'log.txt':
            continue
        remote = 'config/settings.cfg' if name.startswith('../') else 'logs/' + name
        local = 'settings.cfg' if name.startswith('../') else name
        try:
            save_new(folder / local, snapshot_read(remote))
            print('Downloaded', local, flush=True)
        except (OSError, EOFError, ftplib.Error) as error:
            failures.append({'file': remote, 'error': str(error)})
            print('FAILED', remote, str(error), flush=True)
    save_new(folder / 'remote-snapshot.json', json.dumps({
        'host': args.host, 'build': stamp, 'captured_local': datetime.now().isoformat(),
        'source': SD_ROOT + '/logs', 'log_files': sorted(names), 'failures': failures,
        'note': 'Live FTP snapshot; transfer only between timed runs.'
    }, indent=2).encode())
    print('Saved console logs:', folder)
    if failures:
        raise RuntimeError('INCOMPLETE snapshot; see remote-snapshot.json for failed files')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--host', default=os.environ.get('SWITCH_HOST', '192.168.4.24'))
    parser.add_argument('--bot-port', type=int, default=6000)
    parser.add_argument('--ftp-port', type=int, default=5000)
    parser.add_argument('--ftp-user', default=os.environ.get('RLNX_FTP_USER'))
    commands = parser.add_subparsers(dest='command', required=True)
    commands.add_parser('status')
    commands.add_parser('neutral')  # RL-NX: emergency release of virtual inputs after an interrupted connection.
    p = commands.add_parser('shot'); p.add_argument('output', nargs='?')
    p = commands.add_parser('click'); p.add_argument('buttons', nargs='+')
    p = commands.add_parser('hold'); p.add_argument('button'); p.add_argument('ms', type=int, nargs='?', default=250)
    p = commands.add_parser('chord'); p.add_argument('buttons', nargs='+'); p.add_argument('--ms', type=int, default=250)
    p = commands.add_parser('stick'); p.add_argument('which'); p.add_argument('x', type=float); p.add_argument('y', type=float); p.add_argument('ms', type=int, nargs='?', default=300)
    p = commands.add_parser('ls'); p.add_argument('remote', nargs='?', default='')
    p = commands.add_parser('get'); p.add_argument('remote'); p.add_argument('local')
    p = commands.add_parser('put'); p.add_argument('local'); p.add_argument('remote'); p.add_argument('--replace', action='store_true')
    p = commands.add_parser('logs'); p.add_argument('--output')
    args = parser.parse_args()
    if args.command == 'status':
        with Bot(args.host, args.bot_port) as bot:
            print('sys-botbase:', bot.ask('getVersion'))
            print('Running title:', bot.ask('getTitleID') or '(none reported)')
        with ftp_session(args) as ftp:
            print('FTP: login and RL-NX folder listing OK;', len(listing(ftp, '')), 'entries')
    elif args.command in ('shot', 'click', 'hold', 'chord', 'stick', 'neutral'):
        with Bot(args.host, args.bot_port) as bot:
            if args.command == 'neutral':
                bot.send('setStick LEFT 0 0'); bot.send('setStick RIGHT 0 0')
                for b in sorted(BUTTONS):
                    bot.send('release ' + b)
                time.sleep(1.5)
            elif args.command == 'shot':
                path = Path(args.output) if args.output else PROJECT / 'build-switch/tmp' / ('switch-' + datetime.now().strftime('%Y%m%d-%H%M%S-%f') + '.jpg')
                print(path, bot.shot(path), 'bytes')
            elif args.command == 'click':
                for b in args.buttons:
                    bot.hold([b], 200)
            elif args.command == 'hold':
                bot.hold([args.button], args.ms)
            elif args.command == 'chord':
                bot.hold(args.buttons, args.ms)
            else:
                bot.stick(args.which, args.x, args.y, args.ms)
    elif args.command == 'logs':
        collect_logs(args)
    else:
        # RL-NX: Validate the remote path before connecting, including for writes.
        remote = sd_path(args.remote)
        with ftp_session(args) as ftp:
            if args.command == 'ls':
                print('\n'.join(listing(ftp, args.remote)))
            elif args.command == 'get':
                save_new(args.local, retrieve(ftp, args.remote))
                print('Downloaded', args.local)
            else:
                payload = Path(args.local).read_bytes()
                parent, name = posixpath.split(remote)
                exists = name in set(file_names(listing(ftp, parent)))
                if exists:
                    if not args.replace:
                        raise RuntimeError('Remote file exists; --replace requires a backup and an exited game')
                    backup = unique_dir(PROJECT / 'build-switch/tmp/pre-stage31', 'remote-' + datetime.now().strftime('%Y%m%d-%H%M%S'))
                    save_new(backup / remote.removeprefix(SD_ROOT + '/'), retrieve(ftp, remote))
                    print('Preserved old remote file:', backup, flush=True)
                time.sleep(0.3)  # RL-NX: let sys-ftpd retire the previous data connection.
                ftp.storbinary('STOR ' + remote, io.BytesIO(payload), blocksize=65536)
                readback = retrieve(ftp, remote)
                if hashlib.sha256(readback).digest() != hashlib.sha256(payload).digest():
                    raise RuntimeError('Upload verification failed; local backup retained')
                print('Uploaded and SHA256-verified', remote, len(payload), 'bytes')


if __name__ == '__main__':
    try:
        main()
    except (OSError, EOFError, ValueError, RuntimeError, ftplib.Error) as e:
        raise SystemExit(str(e))
