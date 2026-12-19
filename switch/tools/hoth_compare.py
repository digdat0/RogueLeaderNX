"""Compare action-only Hoth flights by log order, craft and measured draw load."""
from collections import defaultdict
import argparse
import perf_report as perf

BASE = "fast+wake+core2+split+pack"


def flight(path, reference):
    build, rows, _ = perf.parse(path)
    clocks = [line for line in perf.session_lines(path) if line.startswith("[clock]")]
    print(build)
    for line in clocks or ["Clock evidence unavailable"]:
        print(line)
    if reference and " 4846," not in build:
        raise ValueError("Use the enabled 4846 reference log")
    wanted = BASE if reference else BASE + "+stage138"
    selected = []
    for r in rows:
        pm = r["pm"]
        if r.get("mission_craft") != (0, "0031"):
            continue
        if reference and not 111 <= pm["t"] <= 313:
            continue
        if r.get("pm-phase", {}).get("phase") != "action" or pm.get("mode") != "hh":
            continue
        if r.get("config136") != wanted or not pm.get("frames") or not pm.get("duration"):
            continue
        if not reference and r.get("pm-138", {}).get("enabled") != 1:
            continue
        if r.get("pm-gx", {}).get("au_draws", 0) >= 1000:
            selected.append(r)
    if not selected:
        raise ValueError("No eligible handheld Hoth action windows for " + wanted)
    return selected


def cost(rows):
    seconds, frames, _ = perf.elapsed_totals(rows)
    return 1000 * seconds / frames


def buckets(rows, gx_only):
    groups = defaultdict(list)
    for row in rows:
        gx = row["pm-gx"]
        if gx_only or gx["au_draws"] >= 2600:
            groups[(gx["draws"] // 500, 0 if gx_only else gx["au_draws"] // 200)].append(row)
    return groups


def cpu_ms(group, role):
    return sum(r['pm-thr'][role] * r['pm']['duration'] * 10 for r in group) / sum(
        r['pm']['frames'] for r in group)


def matched(a, b, reference):
    for gx_only in (False, True):
        left, right = buckets(a, gx_only), buckets(b, gx_only)
        common = left.keys() & right.keys()
        label = "GX only, all action" if gx_only else "GX + Aurora, heavy"
        if not common:
            print(label, "no shared groups")
            continue
        def mean(groups, metric):
            return sum(metric(groups[k]) for k in common) / len(common)
        before, after = mean(left, cost), mean(right, cost)
        wins = sum(cost(right[k]) < cost(left[k]) for k in common)
        print(f"{reference} vs candidate  {label}  {wins}/{len(common)} faster  "
              f"{1000/before:.2f} -> {1000/after:.2f} FPS  {after-before:+.2f} ms/frame")
        for role in ("game", "fifo", "gx_bridge", "render"):
            if all(role in r.get('pm-thr', {}) for groups in (left, right)
                   for k in common for r in groups[k]):
                old, new = (mean(g, lambda rows: cpu_ms(rows, role)) for g in (left, right))
                print(f"  {role} CPU ms/frame {old:.2f} -> {new:.2f} ({new-old:+.2f})")


def compare(a, b):
    for name, rows in (("4846", a), ("candidate", b)):
        for threshold in (1000, 2600, 3200, 3600):
            group = [r for r in rows if r["pm-gx"]["au_draws"] >= threshold]
            if not group:
                print(name, threshold, "no coverage")
                continue
            seconds, frames, _ = perf.elapsed_totals(group)
            slow = sum(r["pm"]["h50"] + r["pm"]["hx"] for r in group)
            print(f"{name} {threshold}+  {frames:.0f} frames  {seconds:.2f}s  "
                  f"{frames/seconds:.2f} FPS  {cost(group):.2f} ms  >33.4ms {slow:.0f}")
    matched(a, b, "4846")
    perf.summary(b, [])
    coverage(b)


def coverage(rows):
    """Show whether emitter, raw queue and bulk renderer actually ran."""
    samples = [r['pm-139'] for r in rows if 'pm-139' in r]
    if not samples:
        return
    def total(k):
        return int(sum(s.get(k, 0) for s in samples))
    emitted = sum(n * total(k) for n, k in (
        (1, 'emit4'), (2, 'emit6'), (4, 'emit10'), (8, 'emit18')))
    queued, bulk, replay = (total(k) for k in ('queued', 'bulk', 'replay'))
    print(f"Stage 139 action windows {len(samples)}/{len(rows)}  "
          f"native tiles {total('tile')}  emitted rows {emitted}  "
          f"runs {total('runs')}  queued rows {queued}  bulk {bulk}  scalar {replay}")
    print("Raw strip observations  " + "  ".join(
        f"{k}={total(k)}" for k in ('stride','single','split','state','layout')))
    fused = [r['pm-140'] for r in rows if 'pm-140' in r]
    if fused:
        counts = {k: int(sum(s[k] for s in fused)) for k in ('draw','grid','mesh')}
        print(f"Stage 140 fused jobs {sum(counts.values())}  " +
              "  ".join(f"{k}={n}" for k,n in counts.items()))
    stage = [r['pm-141'] for r in rows if 'pm-141' in r]
    if stage:
        print("Stage 141 totals  " + "  ".join(
            f"{k}={int(sum(s[k] for s in stage))}" for k in ('chain','small_draw','small_grid','blocks')))
    stage = [r['pm-142'] for r in rows if 'pm-142' in r]
    if stage:
        print("Stage 142 totals  " + "  ".join(
            f"{k}={int(sum(s.get(k,0) for s in stage))}" for k in ('strip_x','strip_z','blended','shadow_fast','shadow_scalar','bp_space','halted_bytes','unlinked_bytes')))
    print("Counts lag across windows and raw strips may include other geometry.")
    if emitted and not queued:
        print("No batched rows recorded. Check continuity, state and array layout.")
    elif queued and not bulk:
        print("Bridge batching active. No bulk renderer append recorded.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate")
    parser.add_argument("--baseline", default="E:/ROGUELEADER-NXLOGS/LOGS 12182026-185134/log.txt")
    parser.add_argument("--previous", help="Also compare a prior Stage 138+ capture")
    args = parser.parse_args()
    candidate = flight(args.candidate, False)
    compare(flight(args.baseline, True), candidate)
    if args.previous:
        matched(flight(args.previous, False), candidate, "previous")
