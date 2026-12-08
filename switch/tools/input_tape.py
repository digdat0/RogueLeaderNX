#!/usr/bin/env python3
# RL-NX: Inspect exact controller captures without launching the game; standard library only.
"""RL-NX input tape validation. Usage: py -3 -I switch/tools/input_tape.py capture.r2i [--json report.json]"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import zlib


def inspect(path):
    # RL-NX: Bound allocation and validate the same portable format as the runtime.
    path = Path(path)
    if not 136 <= path.stat().st_size <= 96 + 36000 * 40:
        raise ValueError('Invalid tape length')
    data = path.read_bytes()
    if data[:8] != b'RLNXINP\x01':
        raise ValueError('Unknown tape version')
    width, count, checksum, disc = struct.unpack_from('<4I', data, 8)
    if width != 40 or not 0 < count <= 36000 or len(data) != 96 + count * width or disc != 0x47535745:
        raise ValueError('Invalid tape header/length/disc')
    if zlib.crc32(data[96:]) != checksum:
        raise ValueError('Payload CRC mismatch')
    polls_seconds = 0.0
    changes = 0
    previous = None
    ports = [dict(connected_polls=0, button_polls=0, trigger_polls=0, stick_polls=0) for _ in range(4)]
    rates = set()
    for offset in range(96, len(data), 40):
        sample = data[offset:offset + 40]
        hz = struct.unpack_from('<I', sample, 36)[0]
        if not 1000 <= hz <= 240000:
            raise ValueError('Invalid VI rate')
        rates.add(hz / 1000)
        polls_seconds += 1000 / hz
        if sample != previous:
            changes += 1
        previous = sample
        for port, stats in enumerate(ports):
            pad = sample[port * 9:port * 9 + 9]
            if pad[0] not in (0, 1):
                raise ValueError('Invalid connection flag')
            stats['connected_polls'] += pad[0]
            stats['button_polls'] += bool(int.from_bytes(pad[1:3], 'little') & ~0x80)
            stats['trigger_polls'] += bool(pad[7] or pad[8])
            stats['stick_polls'] += pad[3:7] != bytes([128] * 4)
    return dict(file=str(path.resolve()), sha256=hashlib.sha256(data).hexdigest(),
                source=data[24:88].split(b'\0')[0].decode('ascii', errors='replace'),
                samples=count, crc32=f'{checksum:08x}', nominal_vi_seconds=polls_seconds,
                vi_rates_hz=sorted(rates), changed_samples=changes, ports=ports,
                timing='One sample per runtime input poll; VI duration is not wall time or game frames.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path)
    parser.add_argument('--json', type=Path)
    args = parser.parse_args()
    report = inspect(args.capture)
    text = json.dumps(report, indent=2)
    if args.json:
        # RL-NX: Preserve all earlier per-case reports.
        with args.json.open('x', encoding='utf-8') as output:
            output.write(text + '\n')
    print(text)


if __name__ == '__main__':
    main()
