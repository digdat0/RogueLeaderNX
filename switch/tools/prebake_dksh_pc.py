#!/usr/bin/env python3
"""Offline Parallel PC Shader Pre-Baker for RL-NX (Aurora + Deko3D).

1. Boots RL-NX in Ryujinx with COS_DK_EXPORT_GLSL=1 and bake_pipeline_cache.db so Aurora + Tint
   translate every recorded and predicted PipelineConfig into exact post-pass GLSL + KIND_STAGE
   slot-binding records (in ~10-20s, zero emulated ARM64 uam compilation).
2. Compiles every unique exported GLSL stage in parallel across all Windows CPU cores using the
   repo's native patched uam compiler (build-switch/host-uam/uam.exe).
3. Merges all compiled KIND_SHADER records and KIND_STAGE records with existing console/Ryujinx
   dksh_local.bin caches into:
     - switch/seed/initial_dksh_cache.bin + initial_pipeline_cache.db (packed into NRO RomFS)
     - stage98/cache/deko/dksh_local.bin + stage98/cache/aurora/pipeline_cache.db (standalone SD cache)
"""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import time
import zlib

HEADER = struct.Struct("<4sIQ")
RECORD = struct.Struct("<BII")
KIND_SHADER, KIND_MODULE, KIND_NAMED, KIND_STAGE = 1, 2, 3, 4
STAGES = (0, 4)


def read_swdk_records(path: Path):
    data = path.read_bytes()
    if len(data) < HEADER.size:
        return None, []
    magic, version, compiler = HEADER.unpack_from(data, 0)
    if magic != b"SWDK" or version != 1:
        return None, []
    records, i = [], HEADER.size
    while i + RECORD.size <= len(data):
        kind, size, crc = RECORD.unpack_from(data, i)
        if i + RECORD.size + size > len(data):
            break
        payload = data[i + RECORD.size : i + RECORD.size + size]
        i += RECORD.size + size
        if zlib.crc32(payload, zlib.crc32(bytes([kind]))) != crc:
            continue
        records.append((kind, payload))
    return compiler, records


def record_key(kind: int, p: bytes):
    if kind == KIND_SHADER and len(p) >= 9 and p[0] in STAGES:
        return ("shader", p[0], p[1:9])
    if kind == KIND_MODULE and len(p) == 24:
        return ("module", p[0:8])
    if kind in (KIND_NAMED, KIND_STAGE) and len(p) >= 2 and p[0] in STAGES:
        n = p[1]
        if len(p) < 2 + n + 9:
            return None
        stride = 18 if kind == KIND_STAGE else 4
        if len(p) != 2 + n + 9 + stride * p[2 + n + 8]:
            return None
        return ("named", p[2 : 2 + n])
    return None


def compile_one_glsl(uam_exe: str, env: dict, glsl_path: Path):
    name = glsl_path.stem  # vs_<16hex> or fs_<16hex>
    prefix, hex_hash = name.split("_", 1)
    stage_byte = 0 if prefix == "vs" else 4
    uam_stage = "vert" if prefix == "vs" else "frag"
    glsl_hash = int(hex_hash, 16)
    with tempfile.NamedTemporaryFile(suffix=".dksh", delete=False) as tf:
        out_dksh = Path(tf.name)
    try:
        res = subprocess.run(
            [uam_exe, "-s", uam_stage, "-o", str(out_dksh), str(glsl_path)],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=120,
        )
        if res.returncode != 0 or not out_dksh.exists() or out_dksh.stat().st_size == 0:
            return stage_byte, glsl_hash, b"", res.stderr.decode("utf-8", errors="replace")[:200]
        return stage_byte, glsl_hash, out_dksh.read_bytes(), ""
    finally:
        out_dksh.unlink(missing_ok=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--nro", type=Path, required=True)
    ap.add_argument("--bake-db", type=Path, required=True)
    ap.add_argument("--seed-db", type=Path, required=True)
    ap.add_argument("--uam", type=Path, required=True)
    ap.add_argument("--ryujinx", type=Path, default=Path(r"E:\ryujinx_test"))
    ap.add_argument("--extra-dksh", nargs="*", type=Path, default=[])
    ap.add_argument("--seed-dir", type=Path, required=True)
    ap.add_argument("--cache-out", type=Path, required=True)
    ap.add_argument("--timeout", type=int, default=1200, help="Phase 1 Ryujinx export timeout in seconds") # RL-NX (Stage157)
    ap.add_argument("--require-complete", action="store_true", help="Fail if Phase 1 ends with queued pipelines > 0") # RL-NX (Stage157)
    args = ap.parse_args()

    exe = args.ryujinx / "Ryujinx.exe"
    app = args.ryujinx / "portable/sdcard/switch/RogueLeader-NX"
    cfg_path = app / "config/settings.cfg"
    cache_dir = app / "cache"
    logs_dir = app / "logs"
    export_dir = cache_dir / "deko/glsl_export"

    # Seed Ryujinx's dksh_local.bin with the richest existing cache so already-compiled shaders skip export!
    if export_dir.exists():
        shutil.rmtree(export_dir)
    if (cache_dir / "deko/sessions").exists():
        shutil.rmtree(cache_dir / "deko/sessions")

    (cache_dir / "aurora").mkdir(parents=True, exist_ok=True)
    (cache_dir / "deko").mkdir(parents=True, exist_ok=True)
    shutil.copy2(args.bake_db, cache_dir / "aurora/pipeline_cache.db")
    if args.extra_dksh and args.extra_dksh[0].is_file():
        shutil.copy2(args.extra_dksh[0], cache_dir / "deko/dksh_local.bin")

    target_nro = app / args.nro.name
    shutil.copy2(args.nro, target_nro)

    settings = (
        "R2_PERFLOG=1\n"
        "R2_PROFILER=0\n"
        "R2_GPU_TIMING=0\n"
        "R2_NATIVE_SCENE=0\n"
        "COS_DK_EXPORT_GLSL=1\n"
    )

    proc = None
    try:
        cfg_path.write_text(settings, encoding="utf-8", newline="\n")
        began = time.time()
        print(f"Phase 1: Launching Ryujinx GLSL/Stage export for {args.bake_db}...", flush=True)
        ryu_log = open(args.seed_dir / "prebake-ryujinx.txt", "wb")
        proc = subprocess.Popen(
            [str(exe), str(target_nro)],
            cwd=str(exe.parent),
            stdout=ryu_log,
            stderr=subprocess.STDOUT,
            creationflags=subprocess.CREATE_NO_WINDOW,
        )
        end = time.monotonic() + args.timeout
        settled = 0
        last_report = 0.0
        phase1_complete = False
        last_gx = ""
        while time.monotonic() < end:
            time.sleep(3)
            if proc.poll() is not None:
                print(f"Ryujinx exited with {proc.returncode}", flush=True)
                break
            lf = logs_dir / "log.txt"
            if lf.exists() and lf.stat().st_mtime >= began:
                txt = lf.read_text(errors="replace")
                # Wait until boot preload reaches gameplay ("jumping to 80003100") AND pipelines queued == 0 & shaders_waiting == 0
                # RL-NX (Stage148): judge only the newest [pm-gx] / [pm-dk] lines. A bare "queued=0 " also
                # matches [pm-139], which stopped the 4868 export after 10 s with 4478 pipelines still queued.
                gx = [l for l in txt.splitlines() if l.startswith("[pm-gx]")]
                dk = [l for l in txt.splitlines() if l.startswith("[pm-dk]")]
                if gx:
                    last_gx = gx[-1]
                now_m = time.monotonic()
                if now_m - last_report >= 15.0 and gx:
                    last_report = now_m
                    exp_n = len(list(export_dir.glob("*.glsl"))) if export_dir.exists() else 0
                    m_q = re.search(r"queued=(\d+)\s+created=(\d+)", gx[-1])
                    q_s = f"queued={m_q.group(1)} created={m_q.group(2)}" if m_q else gx[-1][-60:]
                    print(f"  [prebake +{int(time.time() - began)}s] {q_s} exported_glsl={exp_n}", flush=True)
                quiet = bool(gx) and bool(dk) and " queued=0 " in gx[-1] and dk[-1].rstrip().endswith("shaders_waiting=0")
                if "jumping to" in txt and quiet:
                    settled += 1
                    if settled >= 3:  # >6s quiet so save_usage (5s) + flush_writes flush all stage records!
                        print("All pipelines translated and stage records flushed!", flush=True)
                        phase1_complete = True
                        break
                else:
                    settled = 0  # RL-NX (Stage148): three quiet polls in a row, not three in total
        if not phase1_complete:
            print(f"WARNING: Phase 1 did NOT finish draining all pipelines! Last [pm-gx]: {last_gx}", flush=True)
            if args.require_complete:
                raise SystemExit("Phase 1 incomplete (--require-complete)")
    finally:
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        cfg_path.write_bytes(b"")
        target_nro.unlink(missing_ok=True)

    glsl_files = sorted(export_dir.glob("*.glsl")) if export_dir.exists() else []
    print(f"Phase 1 complete: exported {len(glsl_files)} new uncached GLSL stages.", flush=True)

    # Phase 2: Compile all exported GLSL stages in parallel on host PC!
    env = os.environ.copy()
    env["PATH"] = r"C:\msys64\mingw64\bin;" + env.get("PATH", "")
    workers = min(16, max(4, (os.cpu_count() or 8)))
    t0 = time.monotonic()
    compiled_records = []
    failures = 0
    if glsl_files:
        print(f"Phase 2: Compiling {len(glsl_files)} GLSL stages across {workers} native PC uam.exe workers...", flush=True)
        with ThreadPoolExecutor(max_workers=workers) as pool:
            futs = [pool.submit(compile_one_glsl, str(args.uam), env, p) for p in glsl_files]
            done_cnt = 0
            for fut in as_completed(futs):
                st_byte, gh, dksh_bytes, err = fut.result()
                done_cnt += 1
                if dksh_bytes:
                    payload = struct.pack("<BQ", st_byte, gh) + dksh_bytes
                    compiled_records.append((KIND_SHADER, payload))
                else:
                    failures += 1
                    if failures <= 5:
                        print(f"  uam warning ({gh:016x}): {err}")
                if done_cnt % 200 == 0 or done_cnt == len(glsl_files):
                    print(f"  [{done_cnt}/{len(glsl_files)}] compiled in {time.monotonic() - t0:.1f}s", flush=True)

    # Phase 3: Merge all SWDK sources (extra_dksh + Ryujinx dksh_local.bin + session stages.bin + compiled_records)
    swdk_paths = list(args.extra_dksh)
    if (cache_dir / "deko/dksh_local.bin").is_file():
        swdk_paths.append(cache_dir / "deko/dksh_local.bin")
    for sb in sorted((cache_dir / "deko/sessions").glob("*/stages.bin")):
        swdk_paths.append(sb)

    compiler_id = None
    shaders, modules, named = {}, {}, {}

    for p in swdk_paths:
        if not p.is_file():
            continue
        cid, recs = read_swdk_records(p)
        if cid is None:
            continue
        if compiler_id is None:
            compiler_id = cid
        elif cid != compiler_id:
            continue
        for kind, payload in recs:
            key = record_key(kind, payload)
            if key is None:
                continue
            if key[0] == "shader":
                old = shaders.get(key)
                if old is None or (len(old[1]) == 9 and len(payload) > 9):
                    shaders[key] = (kind, payload)
            elif key[0] == "module":
                modules.setdefault(key, (kind, payload))
            else:
                named[key] = (kind, payload)

    for kind, payload in compiled_records:
        key = record_key(kind, payload)
        if key is not None:
            shaders[key] = (kind, payload)

    assert compiler_id is not None, "No valid SWDK compiler_id found!"

    # Filter out any stage record whose glslHash is NOT in compiled shaders (so cache never names a missing shader!)
    valid_shader_hashes = {(k[1], struct.unpack("<Q", k[2])[0]) for k, (_, p) in shaders.items() if len(p) > 9}
    kept_named = {}
    dropped_named = 0
    for k, (kind, payload) in named.items():
        st = payload[0]
        nlen = payload[1]
        gh = struct.unpack_from("<Q", payload, 2 + nlen)[0]
        if (st, gh) in valid_shader_hashes or k[1].startswith(b"dk_"):
            kept_named[k] = (kind, payload)
        else:
            dropped_named += 1

    body = bytearray(HEADER.pack(b"SWDK", 1, compiler_id))
    for kind, payload in list(shaders.values()) + list(modules.values()) + list(kept_named.values()):
        if kind == KIND_SHADER and len(payload) <= 9:
            continue
        body += RECORD.pack(kind, len(payload), zlib.crc32(payload, zlib.crc32(bytes([kind])))) + payload

    args.seed_dir.mkdir(parents=True, exist_ok=True)
    seed_dksh = args.seed_dir / "initial_dksh_cache.bin"
    seed_pipe = args.seed_dir / "initial_pipeline_cache.db"
    seed_dksh.write_bytes(body)
    shutil.copy2(args.seed_db, seed_pipe)

    summary = {
        "compiler_id": f"{compiler_id:016x}",
        "compiled_shaders": len(valid_shader_hashes),
        "stage_records": len(kept_named),
        "dropped_unbacked_stages": dropped_named,
        "newly_compiled_pc": len(compiled_records),
        "uam_failures": failures,
        "dksh_bytes": len(body),
        "dksh_sha256": hashlib.sha256(body).hexdigest(),
        "seed_pipeline_bytes": seed_pipe.stat().st_size,
    }
    (args.seed_dir / "seed.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")

    # Also write ready-to-copy standalone cache/ directory
    (args.cache_out / "deko").mkdir(parents=True, exist_ok=True)
    (args.cache_out / "aurora").mkdir(parents=True, exist_ok=True)
    shutil.copy2(seed_dksh, args.cache_out / "deko/dksh_local.bin")
    shutil.copy2(seed_pipe, args.cache_out / "aurora/pipeline_cache.db")

    print("Phase 3 complete! Pre-baked seed summary:", json.dumps(summary, indent=2), flush=True)


if __name__ == "__main__":
    main()
