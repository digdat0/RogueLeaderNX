#!/usr/bin/env python3
"""GameCube Flipper GX Shader Variant Predictor for RL-NX (Aurora + Deko3D).

Adapted conceptually from renut_nx_ultimate_base's deko3d_variant_predict.py for GameCube GX
fixed-function PipelineConfig (2,772 bytes, GXPipelineConfigVersion = 15):

  0..4      version (u32 = 15)
  4..8      msaaSamples (u32 = 1; 0x52424555 = UBER marker, excluded)
  8..12     fogType (u8 @ 8), vtxStride (u8 @ 9), flags (u8 @ 10: lineMode:0..1, fogRange:2, zFreeze:3, scene:4), pad2 (u8 @ 11)
  12..220   attrs (26 x 8B AttrConfig)
  220..284  tevSwapTable (4 x 16B TevSwap)
  284..2396 tevStages (16 x 132B TevStage)
  2396..2400 tevStageCount (u32, 1..16)
  2400..2480 colorChannels (4 x 20B ColorChannelConfig)
  2480..2640 tcgs (8 x 20B TcgConfig)
  2640..2660 alphaCompare (20B AlphaCompare)
  2660..2724 indStages (4 x 16B IndStage)
  2724..2728 numIndStages (u32, 0..4)
  2728..2772 Fixed-function state (depthFunc..colorUpdate, 44B; dstAlpha @ 2752..2756)

Prediction axes (scored by empirical support):
  1. Fog-mode twins (fogType in {0, 2, 4}): space vs linear-fog vs exp-fog missions.
  2. Lighting / ColorChannel transfer within each (FS_core, tcgs) material family, gated by
     vertex attribute compatibility (NRM / CLR0 / CLR1 presence).
  3. Vertex-layout (vtx_fmt) transfer from Jaccard-nearest (FS_core, tcgs, colorChannels)
     materials whose active attribute mask is satisfied by the candidate vertex layout.
"""
import argparse
from collections import Counter, defaultdict
import hashlib
import math
from pathlib import Path
import sqlite3
import struct

UBER_MARKER = 0x52424555
GX_CONFIG_VERSION = 15
GX_CONFIG_SIZE = 2772


def det_hash64(type_id: int, blob: bytes) -> int:
    """Deterministic signed 64-bit SQLite primary key hash (Aurora recomputes runtime XXH3 on load)."""
    h = hashlib.blake2b(struct.pack("<I", type_id) + blob, digest_size=8).digest()
    return struct.unpack("<q", h)[0]


def vtx_attr_mask(vtx_bytes: bytes) -> int:
    """Bitmask of active GX vertex attributes (attrType != 0) across 26 slots."""
    # vtx_bytes = stride(1) + flags_vs(1) + attrs(208 = 26 * 8)
    mask = 0
    for i in range(26):
        attr_type = vtx_bytes[2 + i * 8]
        if attr_type != 0:
            mask |= (1 << i)
    return mask


def required_vtx_mask(col_bytes: bytes, tcg_bytes: bytes) -> int:
    """Minimum vertex attribute bitmask required by tcgs (POS + active TEX0..7).
    GXAttr enum in Dolphin/Aurora:
      9 = GX_VA_POS, 10 = GX_VA_NRM, 11 = GX_VA_CLR0, 12 = GX_VA_CLR1,
      13..20 = GX_VA_TEX0..TEX7, 25 = GX_VA_NBT.
    Note (Stage105c): Unused color channels often leave matSrc=GX_SRC_VTX even when
    the vertex layout has no CLR0/CLR1, so we do not reject on colorChannel matSrc.
    """
    req = (1 << 9)  # GX_VA_POS
    # Check TcgConfig (8 texcoords x 20B: type u32, src u32, mtx u32, postMtx u32, normalize u8, embossSrc u8)
    for tc in range(8):
        base = tc * 20
        tg_type, tg_src = struct.unpack_from("<II", tcg_bytes, base)
        if tg_src == 21:  # GX_MAX_TEXGENSRC (unused)
            continue
        if tg_src == 0:   # GX_TG_POS
            req |= (1 << 9)
        elif tg_src == 1: # GX_TG_NRM
            req |= (1 << 10)
        elif 4 <= tg_src <= 11:  # GX_TG_TEX0..TEX7
            req |= (1 << (13 + (tg_src - 4)))
        elif tg_src == 19: # GX_TG_CLR0
            req |= (1 << 11)
        elif tg_src == 20: # GX_TG_CLR1
            req |= (1 << 12)
    return req


def needs_normals(col_bytes: bytes, tcg_bytes: bytes) -> bool:
    for tc in range(8):
        _, tg_src = struct.unpack_from("<II", tcg_bytes, tc * 20)
        if tg_src in (1, 2, 3):  # NRM, BINRM, TANGENT
            return True
    return False


def vtx_compatible(vtx_bytes: bytes, col_bytes: bytes, tcg_bytes: bytes) -> bool:
    mask = vtx_attr_mask(vtx_bytes)
    req = required_vtx_mask(col_bytes, tcg_bytes)
    # Mask out NRM bit (10) if NBT (25) is present
    has_nrm = bool(mask & ((1 << 10) | (1 << 25)))
    req_no_nrm = req & ~(1 << 10)
    if (mask & req_no_nrm) != req_no_nrm:
        return False
    if needs_normals(col_bytes, tcg_bytes) and not has_nrm:
        return False
    return True


def valid_config(cfg: bytes) -> bool:
    if len(cfg) != GX_CONFIG_SIZE:
        return False
    ver, msaa = struct.unpack_from("<II", cfg, 0)
    if ver != GX_CONFIG_VERSION or msaa == UBER_MARKER:
        return False
    tev_cnt = struct.unpack_from("<I", cfg, 2396)[0]
    ind_cnt = struct.unpack_from("<I", cfg, 2724)[0]
    if not (1 <= tev_cnt <= 16) or ind_cnt > 4:
        return False
    return True


def fs_core_key(c: bytes) -> bytes:
    return bytes([c[10] & 0x0C]) + c[220:2400] + c[2640:2728] + c[2752:2756]


def vtx_fmt_key(c: bytes) -> bytes:
    return bytes([c[9], c[10] & 0x0B]) + c[12:220]


def col_key(c: bytes) -> bytes:
    return c[2400:2480]


def tcg_key(c: bytes) -> bytes:
    return c[2480:2640]


def rebuild_config(template: bytes, fog_type: int, vtx_b: bytes, col_b: bytes, tcg_b: bytes) -> bytes:
    b = bytearray(template)
    b[8] = fog_type
    b[9] = vtx_b[0]
    # Preserve fogRange(bit 2) unless fog_type == 0; set lineMode|zFreeze from vtx_b[1]
    fog_range = (b[10] & 0x04) if fog_type != 0 else 0
    b[10] = (vtx_b[1] & 0x0B) | fog_range
    b[12:220] = vtx_b[2:210]
    b[2400:2480] = col_b
    b[2480:2640] = tcg_b
    return bytes(b)


def write_db(path: Path, schema: int, clear_rows: list, gx_rows: list):
    path.unlink(missing_ok=True)
    con = sqlite3.connect(path)
    con.execute("CREATE TABLE aurora_schema (value INTEGER NOT NULL)")
    con.execute(
        "CREATE TABLE pipeline_cache ("
        "type INTEGER NOT NULL, hash INTEGER NOT NULL, config_version INTEGER NOT NULL, "
        "config_size INTEGER NOT NULL, config BLOB NOT NULL, first_frame_used INTEGER NOT NULL, "
        "PRIMARY KEY (type, hash))"
    )
    con.execute("CREATE INDEX pipeline_cache_load_order_idx ON pipeline_cache (first_frame_used, type, hash)")
    con.execute("INSERT INTO aurora_schema VALUES (?)", (schema,))
    used_keys = set()
    rows_to_insert = []
    for typ, ver, sz, cfg, ffu in clear_rows + gx_rows:
        h = det_hash64(typ, cfg)
        while (typ, h) in used_keys:
            h += 1
        used_keys.add((typ, h))
        rows_to_insert.append((typ, h, ver, sz, cfg, ffu))
    con.executemany("INSERT INTO pipeline_cache VALUES (?, ?, ?, ?, ?, ?)", rows_to_insert)
    con.commit()
    con.execute("PRAGMA journal_mode = DELETE")
    con.execute("VACUUM")
    con.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("inputs", nargs="+", type=Path, help="Input pipeline_cache.db files")
    ap.add_argument("--bake-out", type=Path, required=True, help="Output DB with recorded + all predicted variants for PC uam baking")
    ap.add_argument("--seed-out", type=Path, required=True, help="Output DB with recorded + top predicted variants for fast boot preload")
    ap.add_argument("--max-predicted", type=int, default=5500, help="Max predicted configs to add to bake DB")
    ap.add_argument("--seed-predicted", type=int, default=900, help="Max top-scored predicted configs to add to seed DB")
    args = ap.parse_args()

    clear_map = {}
    gx_map = {}  # cfg -> earliest first_frame_used
    schema = 1

    for db_path in args.inputs:
        if not db_path.is_file():
            continue
        con = sqlite3.connect(f"file:{db_path.as_posix()}?mode=ro", uri=True)
        try:
            s_row = con.execute("SELECT value FROM aurora_schema").fetchone()
            if s_row:
                schema = s_row[0]
            for typ, h, ver, sz, cfg, ffu in con.execute(
                "SELECT type, hash, config_version, config_size, config, first_frame_used FROM pipeline_cache"
            ):
                if ffu >= 900000:
                    continue  # skip prior predicted rows; only learn from real gameplay
                if typ == 0:
                    if cfg not in clear_map or ffu < clear_map[cfg][1]:
                        clear_map[cfg] = (ver, ffu)
                elif typ == 1 and ver == GX_CONFIG_VERSION and len(cfg) == GX_CONFIG_SIZE:
                    if struct.unpack_from("<I", cfg, 4)[0] == UBER_MARKER:
                        continue
                    if (cfg[10] >> 4) & 1:  # skip sceneConstants split-layout rows
                        continue
                    if not valid_config(cfg):
                        continue
                    if cfg not in gx_map or ffu < gx_map[cfg]:
                        gx_map[cfg] = ffu
        finally:
            con.close()

    recorded = set(gx_map.keys())
    print(f"Loaded {len(recorded)} clean v15 GX configs and {len(clear_map)} Clear configs from {len(args.inputs)} DBs.")

    # Empirical frequencies for scoring
    vtx_counts = Counter(vtx_fmt_key(c) for c in recorded)
    col_counts = Counter(col_key(c) for c in recorded)
    tcg_counts = Counter(tcg_key(c) for c in recorded)
    fsc_counts = Counter(fs_core_key(c) for c in recorded)

    vt_counts = Counter((vtx_fmt_key(c), tcg_key(c)) for c in recorded)
    vc_counts = Counter((vtx_fmt_key(c), col_key(c)) for c in recorded)
    ct_counts = Counter((col_key(c), tcg_key(c)) for c in recorded)

    vtx_for_tcg = defaultdict(Counter)
    col_for_tcg = defaultdict(Counter)
    col_for_vtx = defaultdict(Counter)
    tcg_for_vtx = defaultdict(Counter)
    fsc_templates = defaultdict(list)
    tcg_templates = defaultdict(list)

    seen_fs_keys = set()
    seen_vs_keys = set()
    for c in recorded:
        v, co, t, fsc = vtx_fmt_key(c), col_key(c), tcg_key(c), fs_core_key(c)
        seen_fs_keys.add((c[8], fsc))
        seen_vs_keys.add((v, co, t))
        vtx_for_tcg[t][v] += 1
        col_for_tcg[t][co] += 1
        col_for_vtx[v][co] += 1
        tcg_for_vtx[v][t] += 1
        fsc_templates[fsc].append(c)
        tcg_templates[t].append(c)

    # ------------------------------------------------------------------
    # RL-NX (Stage157): Axis 1 (FS): Expanded FS predictions
    #   1a. Fog-mode twins (fogType in {0, 2, 4, 5}, including Exp2 fog)
    #   1b. zFreeze twins (flip bit 3 of byte 10) for top 60 fs_cores
    #   1c. alphaCompare twins across all observed alphaCompares for top 60 fs_cores
    # ------------------------------------------------------------------
    fs_predictions = {}  # (fog, fsc) -> (score, cfg)
    fog_weights = {0: 1.0, 2: 0.9, 4: 1.0, 5: 0.7}
    for fsc, cfgs in fsc_templates.items():
        tmpl = max(cfgs, key=lambda c: vtx_counts[vtx_fmt_key(c)])
        vtx_b, col_b, tcg_b = vtx_fmt_key(tmpl), col_key(tmpl), tcg_key(tmpl)
        base_score = 1000.0 + min(200.0, fsc_counts[fsc] * 2.0)
        for ft in (0, 2, 4, 5):
            fk = (ft, fsc)
            if fk in seen_fs_keys:
                continue
            nc = rebuild_config(tmpl, ft, vtx_b, col_b, tcg_b)
            if nc in recorded or not valid_config(nc):
                continue
            sc = base_score * fog_weights[ft]
            if fk not in fs_predictions or sc > fs_predictions[fk][0]:
                fs_predictions[fk] = (sc, nc)

    # 1b: zFreeze twins for top 60 fs_cores
    for fsc, cnt in fsc_counts.most_common(60):
        tmpl = max(fsc_templates[fsc], key=lambda c: vtx_counts[vtx_fmt_key(c)])
        zf_fsc = bytes([fsc[0] ^ 0x08]) + fsc[1:]
        for ft in (0, 2, 4):
            fk = (ft, zf_fsc)
            if fk in seen_fs_keys or fk in fs_predictions:
                continue
            b = bytearray(tmpl)
            b[8] = ft
            fog_range = (b[10] & 0x04) if ft != 0 else 0
            b[10] = ((b[10] ^ 0x08) & 0x0B) | fog_range
            nc = bytes(b)
            if nc in recorded or not valid_config(nc):
                continue
            fs_predictions[fk] = (600.0 + min(150.0, cnt * 1.5), nc)

    # 1c: alphaCompare twins across observed alphaCompare configs for top 60 fs_cores
    ac_counts = Counter(c[2640:2660] for c in recorded)
    for fsc, cnt in fsc_counts.most_common(60):
        tmpl = max(fsc_templates[fsc], key=lambda c: vtx_counts[vtx_fmt_key(c)])
        for ac, ac_cnt in ac_counts.items():
            ac_fsc = fsc[:2181] + ac + fsc[2201:]
            for ft in (0, 2, 4):
                fk = (ft, ac_fsc)
                if fk in seen_fs_keys or fk in fs_predictions:
                    continue
                b = bytearray(tmpl)
                b[8] = ft
                if ft == 0:
                    b[10] &= ~0x04
                b[2640:2660] = ac
                nc = bytes(b)
                if nc in recorded or not valid_config(nc):
                    continue
                fs_predictions[fk] = (400.0 + min(150.0, cnt * 1.0) + min(50.0, math.sqrt(ac_cnt)), nc)

    # ------------------------------------------------------------------
    # RL-NX (Stage157): Axis 2 (VS): Expanded (vtx_fmt, col, tcg) pool + RRF scoring
    #   Includes all observed v sharing an observed vtx_attr_mask for t (91.7% recall ceiling)
    #   and ranks with Reciprocal Rank Fusion of prod_marginal + factored_sum.
    # ------------------------------------------------------------------
    vtx_by_mask = defaultdict(list)
    for v in vtx_counts:
        vtx_by_mask[vtx_attr_mask(v)].append(v)
    masks_for_tcg = defaultdict(set)
    for c in recorded:
        masks_for_tcg[tcg_key(c)].add(vtx_attr_mask(vtx_fmt_key(c)))

    vs_cands = set()
    top_cols = [co for co, _ in col_counts.most_common(32)]
    for (v, t) in vt_counts:
        for co in set(col_for_vtx[v]) | set(col_for_tcg[t]) | set(top_cols):
            if (v, co, t) not in seen_vs_keys and vtx_compatible(v, co, t):
                vs_cands.add((v, co, t))

    top_vtx = [v for v, _ in vtx_counts.most_common(64)]
    for (co, t) in ct_counts:
        mask_vtx = set()
        for m in masks_for_tcg[t]:
            mask_vtx.update(vtx_by_mask[m])
        for v in set(vtx_for_tcg[t]) | mask_vtx | set(top_vtx):
            if (v, co, t) not in seen_vs_keys and vtx_compatible(v, co, t):
                vs_cands.add((v, co, t))

    for (v, co) in vc_counts:
        for t in tcg_for_vtx[v]:
            if (v, co, t) not in seen_vs_keys and vtx_compatible(v, co, t):
                vs_cands.add((v, co, t))

    # Score pool with two complementary models and fuse ranks via RRF (k=200)
    def score_prod_marginal(vk):
        v, co, t = vk
        vt, vc, ct = vt_counts[(v, t)], vc_counts[(v, co)], ct_counts[(co, t)]
        same_m = 1.0 if vtx_attr_mask(v) in masks_for_tcg[t] else 0.15
        return same_m * ((vt + 0.25) * (vc + 0.25) * (ct + 0.25)) ** 0.5 * (
            (vtx_counts[v] * col_counts[co] * tcg_counts[t]) ** 0.2
        )

    def score_factored(vk):
        v, co, t = vk
        vt, vc, ct = vt_counts[(v, t)], vc_counts[(v, co)], ct_counts[(co, t)]
        same_m = 1.0 if vtx_attr_mask(v) in masks_for_tcg[t] else 0.2
        pA = vt * (vc + ct + 0.1 * col_counts[co])
        pB = ct * (vt + vc + 0.25 * vtx_counts[v]) * same_m
        pC = vc * (vt + ct + 0.1 * tcg_counts[t]) * same_m
        return pA + pB + pC

    cand_list = list(vs_cands)
    rank_pm = {vk: i for i, vk in enumerate(sorted(cand_list, key=score_prod_marginal, reverse=True))}
    rank_fs = {vk: i for i, vk in enumerate(sorted(cand_list, key=score_factored, reverse=True))}

    vs_predictions = {}  # (v, co, t) -> (score, cfg)
    for vk in cand_list:
        v, co, t = vk
        rrf = 1.0 / (200.0 + rank_pm[vk]) + 1.0 / (200.0 + rank_fs[vk])
        tmpl = tcg_templates[t][0]
        nc = rebuild_config(tmpl, tmpl[8], v, co, t)
        if nc in recorded or not valid_config(nc):
            continue
        vs_predictions[vk] = (rrf, nc)

    # 2d: Per-channel ColorChannel recombination for unseen 4-channel col configs (tail priority)
    ch_counts = [Counter(co[ch * 20 : (ch + 1) * 20] for co in col_counts) for ch in range(4)]
    recomb_cols = []
    for c0, n0 in ch_counts[0].most_common(6):
        for c1, n1 in ch_counts[1].most_common(3):
            for c2, n2 in ch_counts[2].most_common(6):
                for c3, n3 in ch_counts[3].most_common(2):
                    cb = c0 + c1 + c2 + c3
                    if cb not in col_counts:
                        recomb_cols.append((cb, n0 + n1 + n2 + n3))
    recomb_cols.sort(key=lambda x: x[1], reverse=True)
    top_recomb_cols = [cb for cb, _ in recomb_cols[:24]]
    for (v, t), cnt in vt_counts.most_common(40):
        for co in top_recomb_cols:
            vk = (v, co, t)
            if vk in seen_vs_keys or vk in vs_predictions or not vtx_compatible(v, co, t):
                continue
            tmpl = tcg_templates[t][0]
            nc = rebuild_config(tmpl, tmpl[8], v, co, t)
            if nc in recorded or not valid_config(nc):
                continue
            vs_predictions[vk] = (1e-6 * (0.4 * cnt + 2.0), nc)

    ranked_fs = [cfg for _, (_, cfg) in sorted(fs_predictions.items(), key=lambda kv: kv[1][0], reverse=True)]
    vs_budget = max(0, args.max_predicted - len(ranked_fs))
    ranked_vs = [cfg for _, (_, cfg) in sorted(vs_predictions.items(), key=lambda kv: kv[1][0], reverse=True)]

    bake_preds = ranked_fs + ranked_vs[:vs_budget]
    # Seed DB (boot preload): keep ALL FS fog twins (fast & covers all fogged materials) + top VS up to seed_predicted
    seed_fs_n = min(len(ranked_fs), args.seed_predicted // 2)
    seed_vs_n = max(0, args.seed_predicted - seed_fs_n)
    seed_preds = ranked_fs[:seed_fs_n] + ranked_vs[:seed_vs_n]

    print(
        f"Predicted {len(ranked_fs)} unique FS fog-twin variants + {len(ranked_vs)} unique VS variants; "
        f"keeping {len(bake_preds)} ({len(ranked_fs)} FS + {len(bake_preds) - len(ranked_fs)} VS) for DKSH bake "
        f"and {len(seed_preds)} ({seed_fs_n} FS + {seed_vs_n} VS) for boot pipeline DB."
    )

    clear_rows = [(0, ver, len(cfg), cfg, ffu) for cfg, (ver, ffu) in sorted(clear_map.items(), key=lambda x: x[1][1])]
    rec_rows = [(1, GX_CONFIG_VERSION, GX_CONFIG_SIZE, cfg, ffu) for cfg, ffu in sorted(gx_map.items(), key=lambda x: x[1])]

    bake_gx_rows = rec_rows + [
        (1, GX_CONFIG_VERSION, GX_CONFIG_SIZE, cfg, 900000 + i) for i, cfg in enumerate(bake_preds)
    ]
    seed_gx_rows = rec_rows + [
        (1, GX_CONFIG_VERSION, GX_CONFIG_SIZE, cfg, 900000 + i) for i, cfg in enumerate(seed_preds)
    ]

    args.bake_out.parent.mkdir(parents=True, exist_ok=True)
    args.seed_out.parent.mkdir(parents=True, exist_ok=True)
    write_db(args.bake_out, schema, clear_rows, bake_gx_rows)
    write_db(args.seed_out, schema, clear_rows, seed_gx_rows)
    print(f"Wrote bake DB: {args.bake_out} ({len(clear_rows) + len(bake_gx_rows)} total rows)")
    print(f"Wrote seed DB: {args.seed_out} ({len(clear_rows) + len(seed_gx_rows)} total rows)")


if __name__ == "__main__":
    main()
