#!/usr/bin/env python3
r"""Summarise an RL-NX PERF LOG run (the [pm*] and [hitch] lines in logs/log.txt) - PERF_HANDOFF 10.x.

    py -3 switch/tools/perf_report.py "E:/RL-NXLOGS/LOGS <date>/log.txt" [--level N] [--from S] [--to S]

The log holds the last runs; this reads the newest one (the last "build" line onwards). For each level
seen it prints where a game frame's time went (game thread vs the hand-off to the render worker, and the
game thread's timed spans), the slow-path memory traffic, GX and deko3d figures and per-thread CPU, all
averaged over that level's seconds, then the worst hitches. Times are ms per game frame; counts are per
game frame. "untimed" = game time the timers do not cover: the recompiled code itself, the GX bridge and
everything else the 1 kHz profiler (prof_report.py) has to break down.
"""
import argparse
import re
import sys
from collections import defaultdict

KV = re.compile(r"(\w+)=([-\w.]+)")


def session_lines(path):
    with open(path, encoding="utf-8", errors="replace") as stream:
        lines = stream.read().splitlines()
    start = 0
    for i, l in enumerate(lines):
        if ("RL-NX (Rogue Leader)" in l or l.startswith("RogueLeader-NX v")) and "build" in l:
            start = i
    return lines[start:]


def parse(path):
    lines = session_lines(path)
    build = lines[0] if lines else ""
    secs, hitches = [], []
    cur = None
    switches = {}
    changed = False
    craft = None
    profiling = False
    sampled = False
    for l in lines:
        if '[prof] on' in l:
            profiling = sampled = True
        if '[prof] stopped' in l or '[prof] off' in l:
            profiling = False
        marker = re.search(r'\bcraft\s*\] mission (\d+): craft ([0-9a-fA-F]+)', l)
        if marker:
            craft = (int(marker[1]), marker[2].lower())
        # Menu and PERF LOG use different time origins. Use log order and
        # exclude the window straddling a live change from steady tests.
        toggle = re.search(r'\s(136|menu)\s*\]\s+R2_(?:13[67]_)?(SPLIT|QUEUE|DETAIL|FAST|WAKE|CORE2|PACK|STAGE138)=([01])\b', l)
        if toggle:
            source, key, value = toggle.groups()
            switches[key] = int(value)
            changed |= source == 'menu'

        m = re.search(r"\[(pm|pm-mem|pm-gx|pm-dk|pm-thr|pm-wk|pm-uniform|pm-index|pm-terrain|pm-terrain-native|pm-copy|pm-state|pm-pack|pm-138|pm-139|pm-140|pm-141|pm-142|pm-145|pm-geo|pm-pace|pm-136|pm-phase|pm-core|pm-ubo|pm-split|pm-queue|pm-lock|pm-wake|pm-drain|hitch)\] (.*)", l)
        if not m:
            continue
        kind, rest = m.groups()
        kv = {}
        for k, v in KV.findall(rest):
            try:
                kv[k] = float(v)
            except ValueError:
                kv[k] = v
        if kind == "hitch":
            hitches.append(kv)
        elif kind == "pm":
            if "t" not in kv:
                continue  # the on/off and legend lines
            cur = {"pm": kv}
            if sampled or profiling:
                cur['profiled'] = True
            sampled = profiling
            if craft is not None:
                cur['mission_craft'] = craft
            if switches.keys() - {'DETAIL'}:
                cur['config136'] = 'changing' if changed else '+'.join(
                    k.lower() for k in ('FAST','WAKE','CORE2','SPLIT','PACK','QUEUE','DETAIL','STAGE138') if switches.get(k)) or 'off'
            changed = False
            secs.append(cur)
        elif cur is not None and kv.get("t") == cur["pm"].get("t"):
            if kind == 'pm-core' and 'role' in kv:
                cur.setdefault(kind, {})[kv['role']] = kv
            elif kind == 'pm-terrain':  # RL-NX: retain all three rows in each window.
                cur.setdefault('terrain', {})[kv['root']] = kv
            else:
                cur[kind] = kv
    return build, secs, hitches


def mean(rows, key, sub="pm"):
    vals = [r[sub][key] for r in rows if sub in r and isinstance(r[sub].get(key), float)]
    return sum(vals) / len(vals) if vals else 0.0


def frame_weighted(rows, key, sub):
    # per-frame values weighted by each second's frame count
    tot = n = 0.0
    for r in rows:
        if sub in r and isinstance(r[sub].get(key), float):
            f = r["pm"].get("frames", 0.0)
            tot += r[sub][key] * f
            n += f
    return tot / n if n else 0.0


# RL-NX: Older logs provide rounded fps; never substitute one second per row.
def elapsed_totals(rows):
    seconds = frames = 0.0
    excluded = 0
    for row in rows:
        pm = row['pm']
        count, duration = pm.get('frames', 0), pm.get('duration', 0)
        if duration <= 0 and pm.get('fps', 0) > 0 and count > 0:
            duration = count / pm['fps']
        if duration > 0 and count >= 0:
            seconds += duration
            frames += count
        else:
            excluded += 1  # Missing/zero-rate legacy windows have unknowable duration.
    return seconds, frames, excluded



# RL-NX Stage136. Per-frame traces and sampled GPU summaries have distinct
# clocks. Only group a GPU sample by its own draw count.
GPU = re.compile(r'gpu time #\d+ frame \d+: ([\d.]+) ms from first pass to present; '
                 r'\d+ passes ([\d.]+) ms \((\d+) draws\), between passes ([\d.]+) ms(.*)')
BANDS = ('0-999', '1000-1799', '1800-2599', '2600+', 'unknown')
CORE = ('c0', 'c1', 'c2', 'unassigned')


def band(n):
    return BANDS[-1] if n is None else BANDS[sum(n >= i for i in (1000, 1800, 2600))]


def gpu_groups(lines):
    groups = defaultdict(list)
    for line in lines:
        m = GPU.search(line)
        if m:
            span, passes, draws, gap, flags = m.groups()
            groups[band(int(draws)), 'draw probe' in flags].append(tuple(map(float, (span, passes, gap))))
    return groups


def cpu_ms(rows):
    """Use identical windows for all four buckets. Preserve zero-frame elapsed time."""
    work = [0.] * 4
    frames = 0
    for r in rows:
        v = r.get('pm-thr', {})
        sec, count, _ = elapsed_totals([r])
        if sec and all(isinstance(v.get(k), (float, int)) for k in CORE):
            for i, key in enumerate(CORE):
                work[i] += 10 * v[key] * sec
            frames += count
    return [x / frames for x in work] if frames else []


def tails(values):
    if not values:
        return 'no samples'
    values = sorted(values)
    return 'n=%d p50/p95/p99/max ms ' % len(values) + '/'.join(
        '%.3f' % values[(p * len(values) - 1) // 100] for p in (50, 95, 99, 100))


def split_phase(value):
    try:
        name, start, stop = value.split(':')
        if name in ('menu', 'load', 'action') and 0 <= float(start) < float(stop):
            return name, float(start), float(stop)
    except ValueError:
        pass
    raise argparse.ArgumentTypeError('expected menu:START:END, load:START:END or action:START:END (seconds)')


def phase_at(phases, t, duration=0):
    for name, start, stop in phases:
        if start <= t-duration and t <= stop:
            return name
    return 'unmarked'


def summary(rows, phases):
    buckets = defaultdict(list)
    for row in rows:
        pm = row['pm']
        phase = phase_at(phases, pm['t'], elapsed_totals([row])[0])
        if phase == 'unmarked':
            phase = row.get('pm-phase', {}).get('phase', phase)
            if phase == 'transition' and pm.get('disc_kib', 0) >= 256:
                phase = 'load_candidate'
        config = row.get('config136')
        if config:
            phase += ' 136=' + config
        buckets[phase, int(pm.get('lvl', -1)), band(row.get('pm-gx', {}).get('au_draws'))].append(row)
    print('\n== Window groups by phase, level and Aurora draws (CPU ms/frame)')
    for (phase, lvl, load), group in sorted(buckets.items()):
        s, n, _ = elapsed_totals(group)
        c = cpu_ms(group)
        print('%s level=%d draws=%s windows=%d frames=%d fps=%s %s' % (
            phase, lvl, load, len(group), n, ('%.2f' % (n/s)) if s else '?',
            ('c0=%.2f c1=%.2f c2=%.2f unassigned=%.2f total=%.2f' % (*c, sum(c))) if c else 'CPU unavailable'))
        for tag in ('pm-copy', 'pm-state', 'pm-pack', 'pm-ubo', 'pm-split', 'pm-136', 'pm-drain'):
            keys = sorted({k for r in group for k in r.get(tag, {})} - {'t', 'panel'})
            if keys:
                print('  '+tag+' per frame '+' '.join('%s=%.3f' % (k, frame_weighted(group, k, tag)) for k in keys))
        # These are cumulative counts within each reporting window, not per-frame means.
        for event in ('pm-138', 'pm-139', 'pm-140', 'pm-141', 'pm-142'):
            observed = [r for r in group if event in r]
            measured = sum(r['pm'].get('frames', 0) for r in observed)
            if measured:
                fields = sorted({k for r in observed for k in r[event]} - {'t', 'enabled'})
                print(f'  {event} per frame ' + ' '.join('%s=%.2f' % (
                    k, sum(r[event].get(k, 0) for r in observed) / measured) for k in fields))
        pace = [r['pm-pace'] for r in group if 'pm-pace' in r]
        if pace:
            print('  pm-pace ' + ' '.join('%s=%d' % (k, sum(p.get(k,0) for p in pace))
                for k in ('n','over16','over20','over25','over33','over50')) +
                ' worst_window_p99=%.3f max=%.3f streak=%d' % tuple(
                    max(p.get(k,0) for p in pace) for k in ('p99','max','streak')))
        queue = [r for r in group if 'pm-queue' in r]
        if queue:
            keys = sorted({k for r in queue for k in r['pm-queue']} - {'t','depth_sum'})
            def avg(k):
                return frame_weighted(queue,k,'pm-queue')
            def value(k):
                if k.startswith('max_'):
                    return max(r['pm-queue'].get(k,0) for r in queue)
                return avg(k)
            depth = avg('depth_sum') / avg('push') if avg('push') else 0
            print('  pm-queue windows=%d mean_depth=%.2f ' % (len(queue), depth) +
                  ' '.join('%s=%.5f' % (k, value(k)) for k in keys))
        # 136D2 counters are rates per game frame except for window maxima.
        # Keep optional lines separate so lost lines never dilute denominators.
        for tag in ('pm-lock','pm-wake'):
            valid = [r for r in group if tag in r]
            if not valid:
                continue
            keys = sorted({k for r in valid for k in r[tag]} - {'t'})
            vals = {k: max(r[tag].get(k,0) for r in valid) if k.startswith('max_')
                    else frame_weighted(valid,k,tag) for k in keys}
            if tag == 'pm-wake' and vals.get('samples',0):
                vals['mean_lag_us'] = 1000*vals['lag_ms']/vals['samples']
            if tag == 'pm-lock' and vals.get('contended',0):
                vals['mean_contended_us'] = 1000*vals['contended_ms']/vals['contended']
            print('  %s windows=%d ' % (tag,len(valid)) +
                  ' '.join('%s=%.5f' % (k,v) for k,v in vals.items()))
        for role in ('game', 'fifo', 'bridge', 'render'):
            samples = [r['pm-core'][role] for r in group if role in r.get('pm-core', {})]
            if samples:
                print('  %s core observations 0/1/2/3: ' % role +
                      '/'.join(str(int(sum(v.get('c%d' % i, 0) for v in samples))) for i in range(4)))


def trace_report(lines, args):
    frames, paths = [], {}
    for line in lines:
        if '[pm-frame]' in line or '[pm-path]' in line:
            v = dict(KV.findall(line))
            try:
                if '[pm-path]' in line:
                    paths[v['id']] = {k:int(v[k]) for k in ('open','handoff','bridge_last','fifo_end','render_begin','submit','done')}
                elif args.t0 <= float(v['t']) <= args.t1 and (args.level is None or int(v['lvl']) == args.level):
                    phase = phase_at(args.phase, float(v['t']))
                    if phase == 'unmarked':
                        phase = v.get('phase','unmarked')
                    frames.append((phase, int(v['lvl']), v['id'], int(v['total_us'])/1000))
            except (KeyError, ValueError):
                continue  # partial final log record
    grouped = defaultdict(list)
    for phase, lvl, fid, ms in frames:
        grouped[phase, lvl].append((fid, ms))
    for (phase, lvl), group in sorted(grouped.items()):
        print('\n== Observed game intervals %s level=%d %s' % (phase, lvl, tails([v for _, v in group])))
        for a, b in [('handoff','fifo_end'), ('fifo_end','submit'), ('submit','done'), ('open','done')]:
            spans = [(paths[i][b]-paths[i][a])/1000 for i,_ in group
                     if i in paths and 0 < paths[i][a] <= paths[i][b]]
            print('   %s to %s (overlap possible) %s' % (a, b, tails(spans)))
        for fid, ms in sorted(group, key=lambda x:-x[1])[:3]:
            p = paths.get(fid)
            if p and p['open']:
                offsets = ' '.join('%s=%.3f' % (k,(v-p['open'])/1000) for k,v in p.items() if v)
                print('   slow id=%s %.3f ms, offsets from recording open (ms) %s' % (fid, ms, offsets))
    gpu = gpu_groups(lines)
    if gpu:
        print('\n== GPU whole session (independent of level/time filters), means in ms')
        for load in BANDS:
            for probe in (False, True):
                data = gpu.get((load, probe))
                if data:
                    print('   %s %s n=%d span=%.2f passes=%.2f gaps=%.2f max_span=%.2f' %
                          (load, 'probe' if probe else 'ordinary', len(data),
                           *(sum(col)/len(data) for col in zip(*data)), max(a for a,_,_ in data)))


def report(rows, title):
    if not rows:
        return
    fr = sum(r["pm"].get("frames", 0) for r in rows)
    secs, timed_frames, excluded = elapsed_totals(rows)  # RL-NX: actual elapsed windows.
    w = lambda k, s="pm": frame_weighted(rows, k, s)
    game, present = w("game"), w("present")
    timed = {k: w(k) for k in ("idle", "dsp", "disc", "audio", "lcdma", "gxsync")}  # RL-NX (9.53): + gxsync
    # RL-NX: Do not include frames whose duration cannot be recovered in throughput.
    rate = '%.1f' % (timed_frames / secs) if secs else 'unknown'
    print("\n== %s: %.3f s, %d game frames, %s fps (game frames/s)" % (title, secs, fr, rate))
    if excluded:
        print("   throughput excludes %d windows with missing/zero legacy rates (%d timed frames)" % (excluded, timed_frames))
    h = [sum(r["pm"].get(k, 0) for r in rows) for k in ("h16", "h33", "h50", "hx")]
    print("   frame times: <=16.7 ms %d, <=33.3 %d, <=50 %d, >50 %d" % tuple(h))
    print("   per game frame (ms):  game %.2f + present %.2f = %.2f" % (game, present, game + present))
    untimed = game - sum(timed.values())
    for k, v in sorted(timed.items(), key=lambda x: -x[1]):
        print("     %-8s %7.2f" % (k, v))
    print("     %-8s %7.2f   (recompiled code, GX bridge, rest: see prof_report.py)" % ("untimed", untimed))
    print("   reporter cost %.1f us/frame" % w("pm_us"))
    mem = [(k, w(k, "pm-mem")) for k in ("pipe_wr", "cp_wr", "pe_wr", "vi_wr", "pi_wr", "mi_wr", "dsp_wr", "dsp_rd",
                                         "exi_rw", "cp_rd", "pe_rd", "pi_rd", "vi_rd", "efb_rd", "efb_wr", "io_other",
                                         "vm_rd", "vm_wr", "lc_rd", "lc_wr", "other_rd", "other_wr", "psq_ld_q",
                                         "psq_st_q")]
    print("   slow-path accesses per frame: " + ", ".join("%s %.0f" % kv for kv in sorted(mem, key=lambda x: -x[1]) if kv[1] >= 1))
    gx = [(k, w(k, "pm-gx")) for k in ("draws", "au_draws", "au_merged", "tex_new", "tex_up_kib", "arrays_kib",
                                       "copy_tex", "copy_tex_kpx", "copy_xfb", "copy_xfb_kpx")]
    print("   gx per frame: " + ", ".join("%s %.1f" % kv for kv in gx))
    sk = sum(r.get("pm-gx", {}).get("skipped", 0) for r in rows)
    ub = sum(r.get("pm-gx", {}).get("uber", 0) for r in rows)
    print("   pipelines: %d draws skipped, %d drawn with the ubershader (pipelines still building)" % (sk, ub))
    dk = [(k, mean(rows, k, "pm-dk")) for k in ("presents", "fence", "acquire", "record", "submit", "submits")]
    print("   deko3d per present (ms): " + ", ".join("%s %.2f" % kv for kv in dk))
    sh = sum(r.get("pm-dk", {}).get("shaders", 0) for r in rows)
    shm = sum(r.get("pm-dk", {}).get("shader_ms", 0) for r in rows)
    bw = sum(r.get("pm-dk", {}).get("burst_waits", 0) for r in rows)
    print("   shaders compiled on the console: %d (%.0f ms of uam); GPU burst waits %d" % (sh, shm, bw))
    thr = defaultdict(list)
    core_keys = ('c0', 'c1', 'c2', 'unassigned')  # RL-NX: aggregate CPU time of registered threads.
    for r in rows:
        for k, v in r.get("pm-thr", {}).items():
            if k != "t" and k not in core_keys and isinstance(v, float):  # RL-NX:
                thr[k].append(v)
    print("   thread CPU %: " + ", ".join("%s %.0f" % (k, sum(v) / len(v)) for k, v in thr.items()))
    core = cpu_ms(rows)
    if core:
        print("   registered CPU ms/game frame: c0 %.2f c1 %.2f c2 %.2f unassigned %.2f total %.2f" % (*core, sum(core)))
    # RL-NX: The FIFO reports per-window totals of eliminated staging copies.
    uniform_rows = [row for row in rows if 'pm-uniform' in row]
    if uniform_rows:
        uniform_frames = sum(row['pm'].get('frames', 0) for row in uniform_rows)
        if uniform_frames:
            counts = {key: sum(row['pm-uniform'].get(key, 0) for row in uniform_rows)
                      for key in ('direct', 'avoided_kib', 'fallbacks')}
            print("   direct uniforms/frame: %.1f, staging copy KiB avoided/frame: %.1f, fallbacks/frame: %.3f" %
                  tuple(counts[key] / uniform_frames for key in ('direct', 'avoided_kib', 'fallbacks')))
    # RL-NX: Counts are window totals; elapsed terrain spans are already per game frame.
    index_rows = [row for row in rows if 'pm-index' in row]
    index_frames = sum(row['pm'].get('frames', 0) for row in index_rows)
    if index_frames:
        print("   index patterns/frame: " + ", ".join("%s %.3f" %
              (key, sum(row['pm-index'].get(key, 0) for row in index_rows) / index_frames)
              for key in ('patterns', 'kib', 'rebased', 'fallbacks')))
    # RL-NX: Native successes and retained original fallbacks are window counts.
    native_rows = [row for row in rows if 'pm-terrain-native' in row]
    native_frames = sum(row['pm'].get('frames', 0) for row in native_rows)
    if native_frames:
        print("   native terrain/frame: " + ", ".join("%s %.3f" %
              (key, sum(row['pm-terrain-native'].get(key, 0) for row in native_rows) / native_frames)
              for key in ('native', 'fallbacks')))
    for root in ('bad28', 'bc054', 'bb73c'):
        terrain_rows = [row for row in rows if root in row.get('terrain', {})]
        terrain_frames = sum(row['pm'].get('frames', 0) for row in terrain_rows)
        if terrain_frames:
            spans = {key: sum(row['terrain'][root].get(key, 0) * row['pm'].get('frames', 0)
                     for row in terrain_rows) / terrain_frames for key in ('inclusive', 'exclusive')}
            counts = {key: sum(row['terrain'][root].get(key, 0) for row in terrain_rows)
                      for key in ('started', 'calls')}
            print("   terrain %s: inclusive %.3f, exclusive %.3f active-fiber elapsed ms/frame; started %d, completed %d" %
                  (root, spans['inclusive'], spans['exclusive'], counts['started'], counts['calls']))
    if any('terrain' in row for row in rows):
        print("   terrain inclusive spans overlap; exclusive spans exclude nested measured terrain. Completed calls only; not CPU time.")
    if any("pm-wk" in row for row in rows):  # RL-NX: bridge timing is opt-in.
        keys = ("parse", "dl", "tex", "vtx")
        print("   bridge spans, elapsed ms/game frame: " + ", ".join(
            "%s %.3f" % (key, w("bridge_" + key, "pm-wk")) for key in keys))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--level", type=int)
    ap.add_argument("--from", dest="t0", type=float, default=0)
    ap.add_argument("--to", dest="t1", type=float, default=1e12)
    ap.add_argument("--hitches", type=int, default=15)
    ap.add_argument("--phase", action="append", type=split_phase, default=[], help="repeat for phase intervals e.g. action:15:115")
    a = ap.parse_args()
    a.phase.sort(key=lambda item:item[1])
    if any(left[2] > right[1] for left,right in zip(a.phase,a.phase[1:])):
        ap.error("phase intervals overlap")
    build, secs, hitches = parse(a.log)
    print(build)
    trace_report(session_lines(a.log), a)
    if not secs:
        sys.exit("no [pm] lines: this run had PERF LOG off, or the build predates it")
    secs = [r for r in secs if a.t0 <= r["pm"]["t"] <= a.t1]
    if a.level is not None:
        secs = [r for r in secs if r["pm"].get("lvl") == a.level]
    summary(secs, a.phase)
    by = defaultdict(list)
    for r in secs:
        by[int(r["pm"].get("lvl", -1))].append(r)
    if a.level is None: report(secs, "selected windows")
    for lvl in sorted(by):
        if a.level is None or lvl == a.level:
            report(by[lvl], "level %d" % lvl)
    if hitches and a.level is None and a.t0 == 0 and a.t1 == 1e12:
        print("\n== worst hitches (ms; game = game thread, present = hand-off)")
        for hch in sorted(hitches, key=lambda x: -x.get("ms", 0))[: a.hitches]:
            print("   " + " ".join("%s=%s" % (k, ("%g" % v) if isinstance(v, float) else v) for k, v in hch.items()))


if __name__ == "__main__":
    main()
