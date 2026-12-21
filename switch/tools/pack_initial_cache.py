#!/usr/bin/env python3
"""Pack (or check) RL-NX's single-file shader cache bundle, initial_cache.bin.

RL-NX (Stage148): written to match extractInitialCacheBundle() in switch/src/main_switch.cpp.
Layout: a 64-byte RlCacheBundleHeader ("RLCACHE1", version 1, flags 1, packId, then size, zstd size
and CRC-32 of initial_dksh_cache.bin and of initial_pipeline_cache.db), followed by the two zstd
frames in that order. The console re-extracts whenever packId differs from cache/.seed_id.

  pack:   py -3 -I switch/tools/pack_initial_cache.py pack <seed-dir>   (writes <seed-dir>/initial_cache.bin)
  check:  py -3 -I switch/tools/pack_initial_cache.py check <bundle> [<seed-dir>]

pack always round-trips the result (decompress, compare every byte and both CRCs) before it reports.
packId is the first 8 bytes of SHA-256 over both uncompressed payloads, so a new seed means a new id.
Uses the zstd command-line tool (C:/msys64/mingw64/bin/zstd.exe, or --zstd <path> as the last two arguments).
"""
import hashlib
import json
import struct
import subprocess
import sys
import zlib
from pathlib import Path

ZSTD = "C:/msys64/mingw64/bin/zstd.exe"
if len(sys.argv) > 2 and sys.argv[-2] == "--zstd":
    ZSTD = sys.argv[-1]
    del sys.argv[-2:]


def zstd(args, data: bytes) -> bytes:
    return subprocess.run([ZSTD, *args, "-c"], input=data, stdout=subprocess.PIPE, check=True).stdout

HEADER = struct.Struct("<8sIIQQQIQQI")
assert HEADER.size == 64
DKSH, PIPE = "initial_dksh_cache.bin", "initial_pipeline_cache.db"


def unpack(blob: bytes):
    magic, version, flags, pack_id, du, dc, dcrc, pu, pc, pcrc = HEADER.unpack_from(blob, 0)
    if magic != b"RLCACHE1" or version != 1 or flags != 1:
        raise SystemExit("bad header")
    if HEADER.size + dc + pc != len(blob):
        raise SystemExit(f"size mismatch: header says {HEADER.size + dc + pc}, file is {len(blob)}")
    dksh = zstd(["-d", "-q"], blob[HEADER.size:HEADER.size + dc])
    pipe = zstd(["-d", "-q"], blob[HEADER.size + dc:])
    if len(dksh) != du or zlib.crc32(dksh) != dcrc:
        raise SystemExit("dksh payload fails size/CRC")
    if len(pipe) != pu or zlib.crc32(pipe) != pcrc:
        raise SystemExit("pipeline payload fails size/CRC")
    return pack_id, dksh, pipe, dc, pc


def main():
    if len(sys.argv) < 3 or sys.argv[1] not in ("pack", "check"):
        raise SystemExit(__doc__)
    if sys.argv[1] == "check":
        blob = Path(sys.argv[2]).read_bytes()
        pack_id, dksh, pipe, dc, pc = unpack(blob)
        print(f"ok pack_id={pack_id:016x} dksh={len(dksh)}/{dc} pipe={len(pipe)}/{pc}")
        if len(sys.argv) > 3:
            seed = Path(sys.argv[3])
            assert dksh == (seed / DKSH).read_bytes(), "dksh differs from seed dir"
            assert pipe == (seed / PIPE).read_bytes(), "pipeline db differs from seed dir"
            print("both payloads equal the seed dir byte for byte")
        return
    seed = Path(sys.argv[2])
    dksh = (seed / DKSH).read_bytes()
    pipe = (seed / PIPE).read_bytes()
    pack_id = int.from_bytes(hashlib.sha256(dksh + pipe).digest()[:8], "little")
    dz, pz = zstd(["-19", "-q"], dksh), zstd(["-19", "-q"], pipe)
    head = HEADER.pack(b"RLCACHE1", 1, 1, pack_id, len(dksh), len(dz), zlib.crc32(dksh),
                       len(pipe), len(pz), zlib.crc32(pipe))
    blob = head + dz + pz
    got = unpack(blob)
    assert got[1] == dksh and got[2] == pipe and got[0] == pack_id
    out = seed / "initial_cache.bin"
    out.write_bytes(blob)
    assert out.read_bytes() == blob
    info = {"bytes": len(blob), "pack_id": f"{pack_id:016x}", "dksh_uncomp": len(dksh), "dksh_comp": len(dz),
            "pipe_uncomp": len(pipe), "pipe_comp": len(pz), "sha256": hashlib.sha256(blob).hexdigest()}
    print(json.dumps(info, indent=2))


if __name__ == "__main__":
    main()
