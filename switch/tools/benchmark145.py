"""Stage 145. Summarize live flights or compare completed input tapes on stock handheld."""
import argparse
from collections import defaultdict
from pathlib import Path
import re

import perf_report as perf
import hoth_compare as hoth


def completed(lines):
    """Only clean replays. The cursor can stop during a menu and resume later."""
    active, good = None, {}
    for line in lines:
        start = re.search(r'armed replay .* samples=(\d+) crc=(\w+) id=(\d+)', line)
        end = re.search(r'replay complete samples=(\d+)', line)
        if start:
            active = int(start[3]), int(start[1]), start[2].lower()
        elif end and active:
            seq, count, crc = active
            if int(end[1]) == count:
                good[seq] = (crc, count)
            active = None
        elif any(s in line for s in ('replay aborted', 'VI rate differs', 'reporter dropped',
                                     'perf: panel open', '[prof] on', 'PERF LOG off')):
            active = None
    return good


def groups(path, replay=None):
    lines = perf.session_lines(path)
    clocks = [l for l in lines if l.startswith('[clock]')]
    if not clocks or any('CPU 1020 MHz' not in l or '460.8 MHz handheld' not in l
                         or 'EMC 1331 MHz' not in l for l in clocks):
        raise ValueError('Stock handheld clock evidence required')
    build, rows, _ = perf.parse(path)
    print(build)
    tapes = completed(lines)
    if replay is None and any('armed replay ' in l for l in lines):
        raise ValueError('Choose a completed replay ID explicitly for a tape session')
    if replay is not None and replay not in tapes:
        raise ValueError('Replay absent, incomplete or interrupted')
    selected = defaultdict(list)
    for row in rows:
        pm, gx = row['pm'], row.get('pm-gx', {})
        if (row.get('profiled') or not row.get('mission_craft') or
                row.get('pm-phase', {}).get('phase') != 'action' or pm.get('mode') != 'hh'
                or not pm.get('frames') or not pm.get('duration') or gx.get('au_draws', 0) < 1000
                or row.get('config136') == 'changing'):
            continue
        stamp = row.get('pm-145', {})
        seq = int(stamp.get('tape', 0))
        if replay is not None:
            if seq != replay or not 0 < stamp['first'] <= stamp['last'] < tapes[seq][1]:
                continue
        elif seq:
            continue
        # The runtime level can lag across transitions. Match the actual craft marker.
        key = (*row['mission_craft'], row.get('config136'))
        selected[key].append(row)
    if not selected:
        raise ValueError('No eligible unprofiled action windows')
    return selected, tapes.get(replay)


def describe(rows):
    seconds, frames, _ = perf.elapsed_totals(rows)
    print(f'  {frames:.0f} frames in {seconds:.2f}s, {frames/seconds:.2f} FPS, '
          f'{hoth.cost(rows):.2f} ms, {sum(r["pm"]["fps"] < 50 for r in rows)} windows below 50')
    for name in ('game', 'fifo', 'render'):
        if all(name in r.get('pm-thr', {}) for r in rows):
            print(f'  {name} CPU {hoth.cpu_ms(rows,name):.2f} ms/frame')
    if all('pm-pace' in r for r in rows):
        print('  long frames', *(f'{k}={sum(r["pm-pace"][k] for r in rows):.0f}'
                                  for k in ('over33', 'over50')))
    def total(section, field):
        return sum(r.get(section, {}).get(field, 0) for r in rows)
    packets = total('pm-geo', 'packets')
    if packets:
        print(f'  KiB/packet ({packets:.0f} packets)', *(f'{k}={total("pm-geo",k)/packets/1024:.1f}'
              for k in ('verts','indices','storage','ubo','sent','reused','candidate','grid_v','grid_i')))
    for count, fields in [('draws', ('arrays','pipeline','textures','uniform','command')),
                          ('chains', ('chain_ticks',)), ('grids', ('grid_ticks',))]:
        n = total('pm-145', count)
        if n:
            # Switch system counter runs at 19.2 MHz. Do not extrapolate to total CPU.
            print(f'  sampled {count} n={n:.0f}, us/sample',
                  *(f'{k}={total("pm-145",k)/19.2/n:.3f}' for k in fields))
            if count == 'draws':
                # Large preemption outliers can make one second dominate a profile.
                # Rank only populated windows. Keep the raw means above for comparison.
                from statistics import median
                timed = [r['pm-145'] for r in rows if r.get('pm-145', {}).get('draws',0) >= 10]
                if len(timed) >= 3:
                    costs = {k:median(w[k]/19.2/w['draws'] for w in timed) for k in fields}
                    print(f'  median us/draw over {len(timed)} windows',
                          *(f'{k}={v:.3f}' for k,v in sorted(costs.items(),key=lambda item:-item[1])))


def compare(path, previous=None, replay=None, previous_replay=None):
    current, tape = groups(path, replay)
    old = {}
    if previous:
        old, earlier = groups(previous, previous_replay)
        if tape != earlier:
            raise ValueError('Replay CRC or length differs, or mixed replay/live comparison')
    if tape:
        print('Replay', tape, 'Check route and events independently. No world snapshot is restored.')
    comparisons = 0
    for key, rows in current.items():
        print('Candidate mission/craft/settings', key)
        describe(rows)
        heavy = [r for r in rows if r['pm-gx']['au_draws'] >= 2600]
        if heavy:
            print('  2600+ Aurora draws')
            describe(heavy)
            for threshold in (3200, 3600):
                peak = [r for r in heavy if r['pm-gx']['au_draws'] >= threshold]
                if peak:
                    s, f, _ = perf.elapsed_totals(peak)
                    print(f'  {threshold}+ Aurora draws, {f:.0f} frames, {f/s:.2f} FPS, {s*1000/f:.2f} ms')
        if key in old:
            a, b = old[key], rows
            if tape:
                lo = max(g[0]['pm-145']['first'] for g in (a,b))
                hi = min(g[-1]['pm-145']['last'] for g in (a,b))
                def crop(group):
                    return [r for r in group if lo <= r['pm-145']['first'] and r['pm-145']['last'] <= hi]
                a, b = crop(a), crop(b)
                if not a or not b:
                    raise ValueError('No common full replay windows')
                print(f'  Shared input range {lo:.0f}..{hi:.0f}')
            hoth.matched(a, b, 'previous')
            comparisons += 1
    if previous and not comparisons:
        raise ValueError('No shared mission, craft and settings')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('--previous', type=Path)
    parser.add_argument('--replay', type=int)
    parser.add_argument('--previous-replay', type=int)
    args = parser.parse_args()
    compare(args.log, args.previous, args.replay, args.previous_replay)
