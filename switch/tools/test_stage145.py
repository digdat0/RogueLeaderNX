"""Stage 145 host checks. No hardware or network required."""
import contextlib
import io
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch, MagicMock

import benchmark145 as bench
import replay145 as replay

HEADER = """RogueLeader-NX v0.2.4 4864, build test
[clock] GPU 460.8 MHz handheld profile: CPU 1020 MHz, GPU 460 MHz, EMC 1331 MHz
[ 1 craft ] mission 0: craft 0031
"""
ARM = '[ 2 input-tape] armed replay test samples=300 crc=FA012345 id=3 source=x\n'
DONE = '[ 9 input-tape] replay complete samples=300; live input resumes next poll\n'
ROW = """[pm] t=4.1 frames=50 fps=50.0 mode=hh lvl=22 duration=1.0
[pm-phase] t=4.1 phase=action
[pm-gx] t=4.1 draws=9000 au_draws=3000
[pm-145] t=4.1 draws=100 arrays=1920 tape=3 first=100 last=159
[pm-geo] t=4.1 packets=50 sent=51200 candidate=1024
"""


class TestStage145(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name)/'log.txt'
        output = contextlib.redirect_stdout(io.StringIO())
        self.addCleanup(output.__exit__, None, None, None)
        self.output = output.__enter__()

    def test_completed(self):
        self.path.write_text(HEADER+ARM+ROW+DONE)
        bench.compare(self.path, self.path, 3, 3)
        for marker in ('50.00 FPS','arrays=1.000','sent=1.0','1 faster','100..159'):
            self.assertIn(marker,self.output.getvalue())
        with self.assertRaises(ValueError):
            bench.compare(self.path)

    def test_rejected(self):
        for text in ('VI rate differs','replay aborted','reporter dropped','perf: panel open','[prof] on'):
            self.path.write_text(HEADER+ARM+ROW+text+'\n'+DONE)
            with self.assertRaises(ValueError):
                bench.groups(self.path,3)
        for row in (ROW.replace('tape=3','tape=0'), ROW.replace('action','menu'),
                    ROW.replace('last=159','last=300'), ROW.replace('hh','dock')):
            self.path.write_text(HEADER+ARM+row+DONE)
            with self.assertRaises(ValueError):
                bench.groups(self.path,3)
        self.path.write_text(HEADER+ARM+ROW)
        with self.assertRaises(ValueError):
            bench.groups(self.path,3)

    def test_wrong_tape(self):
        old = self.path.with_suffix('.old')
        old.write_text(HEADER+ARM.replace('FA01','ABC0')+ROW+DONE)
        self.path.write_text(HEADER+ARM+ROW+DONE)
        with self.assertRaisesRegex(ValueError,'CRC'):
            bench.compare(self.path,old,3,3)

    def test_profile_and_clock(self):
        live = ROW.replace('tape=3','tape=0')
        for text in (HEADER.replace('1020','1224'),HEADER+'[prof] on\n'):
            self.path.write_text(text+live)
            with self.assertRaises(ValueError):
                bench.compare(self.path)
        replay.preflight((HEADER+live).splitlines(),4864,(0,'0031'))
        for tag in ('perf: panel open','[prof] on','armed replay x'):
            with self.assertRaises(ValueError):
                replay.preflight((HEADER+live+tag).splitlines(),4864,(0,'0031'))

    def test_runner(self):
        self.path = self.path.with_name("input-000001.r2i")
        args = MagicMock(run=self.path, mission=0,craft='0031',build=4864,
                         title='AB',output=self.path.parent,previous=None,previous_replay=None)
        self.path.write_bytes(b'tape')
        before = (HEADER+ROW.replace('tape=3','tape=0')).encode()
        with patch.object(replay.remote,'Bot') as bot, patch.object(replay,'latest',return_value=self.path.name), \
            patch.object(replay,'get',side_effect=[b'tape',before,(HEADER+ARM).encode(),(HEADER+ARM+ROW+DONE).encode()]), \
            patch.object(replay.input_tape,'inspect',return_value=dict(crc32='fa012345',samples=300,nominal_vi_seconds=5)), \
            patch.object(replay.time,'sleep'):
            controller = bot.return_value.__enter__.return_value
            controller.ask.return_value = 'AB'
            replay.run(args)
            self.assertEqual([c.args[0][0] for c in controller.hold.call_args_list],['MINUS','DUP','A','MINUS'])

    def test_debug_runner(self):
        tape = self.path.with_name("input-000001.r2i")
        tape.write_bytes(b'tape')
        args = MagicMock(run=tape, mission=0, craft='0031', build=4865,
                         title='AB', output=tape.parent, previous=None, previous_replay=None)
        header = HEADER.replace('4864','4865')
        before = (header+ROW.replace('tape=3','tape=0')).encode()
        for selected in (False, True):
            nav = before + b'perf: panel open' + (b'navigation tab=1 replay=1' if selected else b'navigation tab=0 replay=0')
            replies = [b'tape', before, nav, (header+ARM).encode(), (header+ARM+ROW+DONE).encode()]
            with (patch.object(replay.remote,'Bot') as bot,
                  patch.object(replay,'latest',return_value=tape.name),
                  patch.object(replay,'get',side_effect=replies),
                  patch.object(replay.input_tape,'inspect',return_value=dict(crc32='fa012345',samples=300,nominal_vi_seconds=5)),
                  patch.object(replay.time,'sleep')):
                controller = bot.return_value.__enter__.return_value
                controller.ask.return_value = 'AB'
                if selected:
                    replay.run(args)
                else:
                    with self.assertRaisesRegex(RuntimeError,'unconfirmed'):
                        replay.run(args)
                self.assertEqual([c.args[0][0] for c in controller.hold.call_args_list],
                                 ['MINUS','DRIGHT','DUP'] + (['A','MINUS'] if selected else []))

    def test_debug_selection(self):
        before = b'old navigation tab=1 replay=1'
        opened = before + b'perf: panel open'
        selected = opened + b'navigation tab=1 replay=1'
        self.assertTrue(replay.replay_selected(before, selected))
        for event in (before, opened, opened+b'navigation tab=0 replay=0',
                      selected+b'perf: panel closed', selected+b'navigation tab=1 replay=0'):
            self.assertFalse(replay.replay_selected(before, event))

    def test_sampler(self):
        source = self.path.with_suffix('.cpp')
        exe = source.with_suffix('.exe')
        source.write_text(r"""
#include "switch/deko/stage145.h"
#include <cassert>
namespace s136 { uint64_t tick(){ static uint64_t n=0; return ++n; } }
int main(){
    using namespace s145;
    for(int i=0;i<2000;++i) assert(start<Tiles>()==0);
    enabled=true;
    for(int i=0;i<128500;++i) finish(start<Tiles>(),Tiles,TileTicks);
    assert(totals[Tiles]>900 && totals[Tiles]<1100 && totals[Tiles]==totals[TileTicks]);
    Traffic t;
    t.miss(1,100,128,1,2,3);
    t.miss(1,200,128,1,2,3);
    t.miss(1,200,128,1,2,3);
    t.miss(2,300,128,1,2,3);
    t.miss(2,400,128,1,2,4);
    t.miss(2,500,16,1,2,3);
    t.miss(2,600,16,1,2,3);
    t.publish(10,11,12,13);
    assert(totals[Sent]==672 && totals[Candidate]==128 && !t.candidate && !t.sent);
    assert(totals[Frames]==1 && totals[Storage]==12 && totals[Ubo]==13);
    enabled=false;
    t.publish(10,11,12,13);
    assert(totals[Frames]==1);
}
""")
        subprocess.run(['g++','-I.','-DRL_NX_TRAFFIC_CANDIDATES','-std=c++20','-O2',source,'-o',exe],check=True)
        subprocess.run([exe],check=True)


if __name__ == '__main__':
    unittest.main()
