"""Regression checks for Stage 136. Run with python -m unittest discover -s switch/tools."""
import contextlib
import io
from pathlib import Path
from types import SimpleNamespace
import tempfile
import unittest

import perf_report as report


class PerformanceReport(unittest.TestCase):
    def test_stage134_bins(self):
        self.assertEqual([report.band(n) for n in (999, 1000, 1799, 1800, 2599, 2600)],
                         ['0-999','1000-1799','1000-1799','1800-2599','1800-2599','2600+'])
        template = '[dk] gpu time #{} frame 53333: {} ms from first pass to present; 34 passes 7.40 ms (2600 draws), between passes 1.72 ms{}'
        groups = report.gpu_groups([template.format(1, 9.12, ''), template.format(2, 57, ' (draw probe)'),
                                    '[dk] gpu time #1 4.85 ms pass 65'])
        self.assertEqual(groups['2600+', False], [(9.12, 7.4, 1.72)])
        self.assertEqual(groups['2600+', True], [(57., 7.4, 1.72)])

    def test_elapsed(self):
        def row(n, duration, fps, percent):
            return {'pm':dict(frames=n, duration=duration, fps=fps),
                    'pm-thr':dict.fromkeys(report.CORE, percent)}
        rows = [row(50, 1.25, 40, 80), row(30, 0, 60, 40), row(0, .25, 0, 20), row(3, 0, 0, 99)]
        self.assertEqual(report.elapsed_totals(rows), (2., 80., 1))
        self.assertEqual(report.cpu_ms(rows), [15.625]*4)

    def test_newest_session_and_trace(self):
        text = """RogueLeader-NX v0.2.2 4831, build Dec 14
[pm] t=1.0 lvl=1 frames=1
RogueLeader-NX v0.2.3 4839, build Dec 18
[pm-frame] t=1.2 id=7 lvl=22 total_us=16700 phase=action
[pm-path] id=7 open=1000 handoff=3000 bridge_last=2000 fifo_end=3200 render_begin=1200 submit=3300 done=3400
[pm] t=2.0 lvl=22 frames=60 duration=1
[pm-phase] t=2.0 phase=action
[pm-core] t=2.0 role=fifo c0=42
[pm-core] t=2.0 role=game c1=51
[pm-state] t=2.0 tex_hits=1.2
[pm-frame] t=2.0
"""
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'log.txt'
            path.write_text(text)
            _, rows, _ = report.parse(path)
            self.assertEqual(len(rows), 1)
            self.assertEqual(rows[0]['pm-core']['game']['c1'], 51)
            self.assertEqual(rows[0]['pm-state']['tex_hits'], 1.2)
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                report.trace_report(report.session_lines(path), SimpleNamespace(t0=0,t1=3,level=22,phase=[]))
            self.assertIn('action level=22 n=1', out.getvalue())
            self.assertIn('0.200/0.200', out.getvalue())

    def test_split_and_queue(self):
        data = """[    0.003 136   ] R2_136_SPLIT=0
[    0.004 136   ] R2_136_QUEUE=1
[pm] t=1.0 lvl=22 frames=40 duration=1
[pm-queue] t=1.0 push=2 depth_sum=8 max_depth=9 push_ms=0.1
[pm] t=2.0 lvl=22 frames=20 duration=1
[pm-queue] t=2.0 push=2 depth_sum=2 max_depth=4 push_ms=0.4
[   11.100 menu  ] R2_136_SPLIT=1
[pm] t=3.0 lvl=22 frames=40 duration=1
[pm] t=4.0 lvl=22 frames=40 duration=1
[pm-split] t=4.0 calls=44 checked=44 mismatches=0
"""
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'log.txt'
            path.write_text(data)
            _, rows, _ = report.parse(path)
            self.assertEqual([r['config136'] for r in rows], ['queue','queue','changing','split+queue'])
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                report.summary(rows, [])
            for marker in ('mean_depth=3.00', 'max_depth=9.', 'push_ms=0.20000',
                           '136=split+queue', 'checked=44.000'):
                self.assertIn(marker, out.getvalue())

    def test_136d2_live_modes(self):
        data = """[    0.003 136   ] R2_136_FAST=1
[    0.004 136   ] R2_136_QUEUE=1
[pm] t=1.0 lvl=22 frames=40 duration=1
[pm-lock] t=1.0 fast=7 contended=2 contended_ms=0.1
[pm-wake] t=1.0 samples=1 lag_ms=0.050 max_lag_us=220
[pm] t=2.0 lvl=22 frames=20 duration=1
[pm-wake] t=2.0 samples=2 lag_ms=0.020 max_lag_us=100
[   12.002 menu  ] R2_136_WAKE=1
[   12.005 menu  ] R2_136_CORE2=1
[   12.006 menu  ] R2_136_QUEUE=0
[pm] t=3.0 lvl=22 frames=40 duration=1
[pm] t=4.0 lvl=22 frames=40 duration=1
"""
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'log.txt'
            path.write_text(data)
            _, rows, _ = report.parse(path)
            self.assertEqual([r['config136'] for r in rows],
                             ['fast+queue','fast+queue','changing','fast+wake+core2'])
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                report.summary(rows, [])
            for marker in ('max_lag_us=220.', 'mean_lag_us=30.00000', 'mean_contended_us=50.00000'):
                self.assertIn(marker, out.getvalue())

    def test_stage138(self):
        data = """[  0.01 136   ] R2_STAGE138=1
[pm] t=1.0 lvl=22 frames=50 duration=1
[pm-138] t=1.0 enabled=1 grid=500
[pm-139] t=1.0 runs=90 queued=320 bulk=300 replay=20
[pm-140] t=1.0 draw=90 grid=180 mesh=45
[pm-142] t=1.0 strip_x=90 strip_z=45 blended=45 shadow_fast=450 shadow_scalar=90
[pm-141] t=1.0 chain=450 small_draw=90 small_grid=180 blocks=45
[pm-pace] t=1.0 n=50 p99=28 max=31 over20=5
[pm] t=2.0 lvl=22 frames=40 duration=1
[pm-138] t=2.0 enabled=1 grid=40
[pm-139] t=2.0 runs=90 queued=220 bulk=150 replay=70
[pm-140] t=2.0 draw=90 grid=90 mesh=45
[pm-142] t=2.0 strip_x=90 strip_z=45 blended=45 shadow_fast=450 shadow_scalar=90
[pm-141] t=2.0 chain=450 small_draw=90 small_grid=90 blocks=45
[pm-pace] t=2.0 n=40 p99=30 max=37 over20=20
[  3.01 menu  ] R2_STAGE138=0
[pm] t=3.0 lvl=22 frames=50 duration=1
"""
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'log.txt'
            path.write_text(data)
            _, rows, _ = report.parse(path)
            self.assertEqual([r['config136'] for r in rows], ['stage138','stage138','changing'])
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                report.summary(rows, [])
            for marker in ('shadow_fast=10.00','blended=1.00','chain=10.00','small_grid=3.00','grid=6.00','draw=2.00','grid=3.00','mesh=1.00','runs=2.00','queued=6.00','bulk=5.00','replay=1.00','over20=25','worst_window_p99=30.000','max=37.000'):
                self.assertIn(marker, out.getvalue())

    def test_4846_baseline_and_pack_toggle(self):
        # Use the active settings after migration, then exclude the transition window.
        data = """[    0.000 opts  ] R2_136_SPLIT=0
[    0.004 136   ] R2_136_SPLIT=1
[    0.004 136   ] R2_136_FAST=1
[    0.004 136   ] R2_136_WAKE=1
[    0.004 136   ] R2_136_CORE2=1
[    0.004 136   ] R2_137_PACK=1
[pm] t=1.0 lvl=22 frames=50 duration=1
[   10.000 menu  ] R2_137_PACK=0
[pm] t=2.0 lvl=22 frames=45 duration=1
[pm] t=3.0 lvl=22 frames=40 duration=1
"""
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'log.txt'
            path.write_text(data)
            _, rows, _ = report.parse(path)
            self.assertEqual([r['config136'] for r in rows],
                             ['fast+wake+core2+split+pack', 'changing', 'fast+wake+core2+split'])

    def test_phase_and_percentiles(self):
        self.assertEqual(report.phase_at([report.split_phase('action:5:25')], 5.5, 1), 'unmarked')
        self.assertIn('50.000/95.000/99.000/100.000', report.tails(range(1,101)))


if __name__ == '__main__':
    unittest.main()
