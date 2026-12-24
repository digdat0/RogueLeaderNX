#!/usr/bin/env python3
"""RL-NX (Stage173): adds the terrain-tile version of every recorded pipeline that reads the tile vertex layout to a pipeline
seed database, so no level has to compile them while it runs.
usage: py -3 seed_tile_pipelines.py <seed.db> <database with played tile pipelines (PC test program)>"""
import sqlite3, struct, sys
import xxhash
from pool_pipelines import pools
TILES = 0x20; OFF = 10; LAYOUT = slice(12, 12 + 26 * 8)  # PipelineConfig: version, msaaSamples, ShaderConfig {fogType, vtxStride, flags, pad2, attrs[26]}
SQL = 'select type,hash,config_version,config_size,config,first_frame_used from pipeline_cache where type=1'
def h64(b, seed): return struct.unpack('<q', struct.pack('<Q', xxhash.xxh3_64_intdigest(b, seed=seed)))[0]
def key(b): return b[9:10] + b[LAYOUT]
seed = sqlite3.connect(sys.argv[1]); played = sqlite3.connect(f'file:{sys.argv[2]}?mode=ro', uri=True)
S = seed.execute(SQL).fetchall(); P = played.execute(SQL).fetchall()
assert all(h64(r[4], r[0]) == r[1] for r in P[::17]), 'the hash of a played pipeline does not match: layout or hash changed'
T = [r for r in P if r[4][OFF] & TILES]; layouts = {key(r[4]) for r in T}; assert T
versions = {(r[2], r[3]) for r in T}; assert versions == {(r[2], r[3]) for r in S}, 'config version differs'
have = {r[4] for r in S}; new = {r[4]: r for r in T}
for r in S:
    if key(r[4]) in layouts and not r[4][OFF] & 0x3F:
        b = bytearray(r[4]); b[OFF] |= TILES; b = bytes(b); new.setdefault(b, (r[0], h64(b, r[0]), r[2], r[3], b, r[5]))
new = [r for b, r in new.items() if b not in have]
# A terrain tile shader exists only with the matrix pool (the game never asks for another); one without it stops the game at start.
ok = pools([r[4] for r in new]); print(ok.count(False), 'tile versions left out: no matrix pool'); new = [r for r, k in zip(new, ok) if k]
assert all(pools([r[4] for r in T])), 'a played tile pipeline has no matrix pool'
# Keys written by older config versions are stale (the game recomputes them when it loads a row), which kept the same pipeline
# several times: one row per pipeline, under its real key.
one = {}
for r in S + new:
    k = h64(r[4], r[0]); f = min(r[5], one[k][5]) if k in one else r[5]; one[k] = (r[0], k, r[2], r[3], r[4], f)
seed.execute('delete from pipeline_cache where type=1')
seed.executemany('insert into pipeline_cache(type,hash,config_version,config_size,config,first_frame_used) values(?,?,?,?,?,?)', one.values())
seed.commit(); seed.execute('vacuum')
print(len(S), 'rows,', len({r[4] for r in S}), 'different pipelines,', len(new), 'tile versions added (', len(T), 'played on the PC ), now', len(one))
