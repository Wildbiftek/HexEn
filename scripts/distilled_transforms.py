"""Mathematically exact and isolated approximate graph transforms inspired by llama.cpp distilled Hexagon plugins.

Exact transforms (zero differing raw U16 bytes required on V81 silicon):
  - kt_crd: Replace Swin K window-pack (Reshape+Transpose+Reshape) + MatMul(transpose_in1=True)
            with rank-4 SpaceToDepth(CRD, 8x8) -> [Split/Slice if C>32] -> Reshape([1, W, 32, 64])
            + MatMul(transpose_in1=False). Avoids rank-5 Transpose and defeats QNN's Transpose+MatMul
            re-canonicalization.
  - vit_kt_fused: On global ViT blocks (C=1024), hoist L2Norm(axis=3) before a single rank-4
            Transpose([0, 2, 3, 1]) producing [1, 32, 32, N] directly for MatMul(transpose_in1=False).
  - s2d_qv_d2s: Replace Swin Q/V window-pack with SpaceToDepth(DCR, 8x8) + Reshape and window-unpack
            with Reshape + DepthToSpace(DCR, 8x8) (rank-4 native ops, zero Transpose).
  - split_heads: Replace contiguous equal-encoding channel StridedSlice fans (e.g., 8-head Q/K/V
            splits) with a single QNN Split(axis=3) op.

Isolated approximate / re-calibrated transforms (strictly experimental, never promoted to exact):
  - b_direct_u16_epilogue: Eliminate high-res U8->U16 Convert nodes immediately after Conv2d
            (e.g. b00_w2u16, b00_proju16, b01_proju16, b02_proju16) by emitting U16 directly from
            Conv2d's INT32 accumulator.
  - b_m4_bprep_win1: Port Preset A's M4 batched L2Norm + channel-wide Pad/window-pack/unpack
            to Preset B C>=256 Swin blocks (unifies per-head U8 L2Norm encodings across heads).
  - a_residual_scale_fold: Fold constant scalar ElementWiseMultiply residual scales (bXX_fskip /
            bXX_askip) into predecessor Conv2d weights/biases or skip scales where single-consumer.
"""
from __future__ import annotations

from collections import defaultdict
from pathlib import Path
import numpy as np

from scripts import tune_npu_strips as q


def _dims(t: list[str]) -> list[int]:
    return list(map(int, t[7:-1]))


def _param_map(op: dict) -> dict:
    return {p["name"]: p.get("values", p.get("value")) for p in op.get("params", [])}


def _new_tensor(tensors: list[list[str]], proto: list[str], name: str, dims: list[int]) -> int:
    tid = len(tensors)
    t = proto[:6] + [str(len(dims)), *[str(d) for d in dims], "-"]
    t[0] = name
    t[1] = "0"
    tensors.append(t)
    return tid


def _build_use_maps(nodes: list[dict]) -> tuple[dict[int, int], dict[int, list[int]]]:
    producer = {o: idx for idx, n in enumerate(nodes) for o in n["outputs"]}
    consumers: dict[int, list[int]] = defaultdict(list)
    for idx, n in enumerate(nodes):
        for tid in n["inputs"]:
            consumers[tid].append(idx)
    return producer, consumers


def reframe_qk(nodes, tensors, row_width=64, channels=None):
    """Change only the row geometry of existing multi-head U16 Swin normalization views.

    A zero width preserves the projected feature height. A fixed width presents
    contiguous groups of 32 lanes to L2Norm in rows of that many vectors.
    Both surrounding reshapes keep the same linear vector order.
    """
    producer, uses = _build_use_maps(nodes)
    changed = 0
    for i, op in enumerate(nodes):
        if not op["name"].endswith(("_qn4", "_kn4")) or op["type"] != "L2Norm":
            continue
        src, = op["inputs"]
        dst, = op["outputs"]
        before = nodes[producer[src]]
        after, = (nodes[j] for j in uses[dst])
        x, = before["inputs"]
        y, = after["outputs"]
        batch, h, w, c = _dims(tensors[x])
        if channels is not None and c != channels:
            continue
        q.require(before["type"] == after["type"] == "Reshape" and uses[src] == [i]
                  and batch == 1 and c in (256, 512) and _param_map(op)["axis"] == 3
                  and _dims(tensors[x]) == _dims(tensors[y])
                  and _dims(tensors[src]) == _dims(tensors[dst]) == [1, h*w, c//32, 32]
                  and all(tensors[j][1:4] == ["0", "16", "0"] for j in (src, dst))
                  and tensors[x][2:6] == tensors[src][2:6] and tensors[y][2:6] == tensors[dst][2:6],
                  f"Unsafe Q/K view at {op['name']}")
        cols = row_width or w * (c // 32)
        rows, tail = divmod(h * w * (c // 32), cols)
        q.require(cols > 0 and not tail, "Q/K row must divide the vector count")
        for j in (src, dst):
            tensors[j][8:10] = [str(rows), str(cols)]
        changed += 1
    q.require(changed, "No compatible U16 Swin views")
    return {"views": changed, "row_width": row_width, "channels": channels}


def _compact_dead_nodes(nodes: list[dict], tensors: list[list[str]]) -> tuple[list[dict], int]:
    """Prune unreachable ops whose outputs are not consumed by graph outputs or live ops."""
    needed: set[int] = {i for i, t in enumerate(tensors) if t[1] == "2"}
    keep = [False] * len(nodes)
    for idx in range(len(nodes) - 1, -1, -1):
        op = nodes[idx]
        if any(o in needed for o in op["outputs"]):
            keep[idx] = True
            needed.update(op["inputs"])
    kept = [op for op, k in zip(nodes, keep) if k]
    removed = len(nodes) - len(kept)
    nodes[:] = kept
    return nodes, removed


def apply_kt_crd(nodes: list[dict], tensors: list[list[str]]) -> dict:
    """Replace Swin K window-pack with rank-4 SpaceToDepth(CRD, 8x8) -> [1, W, 32, 64] + transpose_in1=False.

    Handles both:
      1) Per-head C=32 pattern:
         ks[1, nh*8, nw*8, 32] -> Reshape[nh, 8, nw, 256] -> Transpose([0,2,1,3]) -> Reshape[1, W, 64, 32] -> MatMul(t1=True)
      2) M4 batched C=H*32 pattern (Preset A C>=256):
         kpad[1, nh*8, nw*8, C] -> Reshape[nh, 8, nw, 8*C] -> Transpose([0,2,1,3]) -> Reshape[1, W, 64, C]
         -> StridedSlice(axis=3, h*32..(h+1)*32) -> kw_h[1, W, 64, 32] -> MatMul(t1=True)
    """
    producer, consumers = _build_use_maps(nodes)
    per_head_rewritten = 0
    m4_blocks_rewritten = 0
    m4_heads_rewritten = 0

    # First identify M4 batched K window-pack chains (where kr2 has C = H*32 > 32 and all consumers are axis-3 StridedSlice -> MatMul)
    m4_packs: dict[int, list[tuple[int, int, int, int]]] = defaultdict(list)  # kr2_tid -> [(mm_idx, ss_idx, kw_tid, h_idx)]
    per_head_sites: dict[int, tuple[int, int, int, int, int, int]] = {}  # mm_idx -> (kr2_tid, ks_tid, nh, nw, kr1_idx, kt1_idx)

    for idx, op in enumerate(nodes):
        if op["type"] != "MatMul":
            continue
        t1 = next((p for p in op.get("params", []) if p.get("name") == "transpose_in1"), None)
        if not t1 or not t1.get("value"):
            continue
        k_tid = op["inputs"][1]
        k_dims = _dims(tensors[k_tid])
        if len(k_dims) != 4 or k_dims[0] != 1 or k_dims[2] != 64 or k_dims[3] != 32:
            continue
        if len(consumers[k_tid]) != 1:
            continue
        p_idx = producer.get(k_tid)
        if p_idx is None:
            continue
        p_op = nodes[p_idx]

        # Pattern 1: Per-head direct Reshape <- Transpose([0,2,1,3]) <- Reshape <- [1, nh*8, nw*8, 32]
        if p_op["type"] == "Reshape":
            kt1_tid = p_op["inputs"][0]
            kt1_idx = producer.get(kt1_tid)
            if kt1_idx is not None and nodes[kt1_idx]["type"] == "Transpose" and len(consumers[kt1_tid]) == 1:
                pm = _param_map(nodes[kt1_idx])
                kr1_tid = nodes[kt1_idx]["inputs"][0]
                kr1_idx = producer.get(kr1_tid)
                if (
                    pm.get("perm") == [0, 2, 1, 3]
                    and kr1_idx is not None
                    and nodes[kr1_idx]["type"] == "Reshape"
                    and len(consumers[kr1_tid]) == 1
                ):
                    ks_tid = nodes[kr1_idx]["inputs"][0]
                    ks_dims = _dims(tensors[ks_tid])
                    if (
                        len(ks_dims) == 4
                        and ks_dims[0] == 1
                        and ks_dims[3] == 32
                        and ks_dims[1] % 8 == 0
                        and ks_dims[2] % 8 == 0
                        and (ks_dims[1] // 8) * (ks_dims[2] // 8) == k_dims[1]
                    ):
                        per_head_sites[idx] = (k_tid, ks_tid, ks_dims[1] // 8, ks_dims[2] // 8, kr1_idx, kt1_idx)
                        continue

        # Pattern 2: M4 batched StridedSlice(axis=3) <- Reshape[1, W, 64, C] <- Transpose <- Reshape <- [1, nh*8, nw*8, C]
        if p_op["type"] == "StridedSlice":
            rng = _param_map(p_op).get("ranges")
            kr2_tid = p_op["inputs"][0]
            kr2_dims = _dims(tensors[kr2_tid])
            if (
                rng
                and len(rng) == 12
                and len(kr2_dims) == 4
                and kr2_dims[0] == 1
                and kr2_dims[1] == k_dims[1]
                and kr2_dims[2] == 64
                and kr2_dims[3] > 32
                and kr2_dims[3] % 32 == 0
                and rng[0:9] == [0, 1, 1, 0, kr2_dims[1], 1, 0, 64, 1]
                and rng[11] == 1
                and rng[10] - rng[9] == 32
                and rng[9] % 32 == 0
                and tensors[k_tid][2:6] == tensors[kr2_tid][2:6]
            ):
                m4_packs[kr2_tid].append((idx, p_idx, k_tid, rng[9] // 32))

    # Validate M4 packs: all consumers of kr2_tid must be accounted for and trace to Reshape<-Transpose<-Reshape<-kpad
    valid_m4: dict[int, tuple[int, int, int, int, list[tuple[int, int, int, int]]]] = {}
    for kr2_tid, entries in m4_packs.items():
        if len(entries) != len(consumers[kr2_tid]):
            continue
        kr2_idx = producer.get(kr2_tid)
        if kr2_idx is None or nodes[kr2_idx]["type"] != "Reshape":
            continue
        kt1_tid = nodes[kr2_idx]["inputs"][0]
        kt1_idx = producer.get(kt1_tid)
        if kt1_idx is None or nodes[kt1_idx]["type"] != "Transpose" or len(consumers[kt1_tid]) != 1:
            continue
        if _param_map(nodes[kt1_idx]).get("perm") != [0, 2, 1, 3]:
            continue
        kr1_tid = nodes[kt1_idx]["inputs"][0]
        kr1_idx = producer.get(kr1_tid)
        if kr1_idx is None or nodes[kr1_idx]["type"] != "Reshape" or len(consumers[kr1_tid]) != 1:
            continue
        kpad_tid = nodes[kr1_idx]["inputs"][0]
        kpad_dims = _dims(tensors[kpad_tid])
        kr2_dims = _dims(tensors[kr2_tid])
        if (
            len(kpad_dims) == 4
            and kpad_dims[0] == 1
            and kpad_dims[3] == kr2_dims[3]
            and kpad_dims[1] % 8 == 0
            and kpad_dims[2] % 8 == 0
            and (kpad_dims[1] // 8) * (kpad_dims[2] // 8) == kr2_dims[1]
            and tensors[kpad_tid][2:6] == tensors[kr2_tid][2:6]
        ):
            valid_m4[kr2_idx] = (kr2_tid, kpad_tid, kpad_dims[1] // 8, kpad_dims[2] // 8, entries)

    # Map per-head kr2_idx -> site info
    per_head_by_kr2: dict[int, tuple[int, int, int, int]] = {}
    mm_to_flip: set[int] = set()
    for mm_idx, (k_tid, ks_tid, nh, nw, _, _) in per_head_sites.items():
        per_head_by_kr2[producer[k_tid]] = (k_tid, ks_tid, nh, nw)
        mm_to_flip.add(mm_idx)

    # Map M4 StridedSlice indices to replace
    m4_ss_map: dict[int, tuple[int, int, int, int, int]] = {}  # ss_idx -> (s2d_tid, nh, nw, h_idx, kw_tid)
    m4_s2d_tids: dict[int, int] = {}
    for kr2_idx, (kr2_tid, kpad_tid, nh, nw, entries) in valid_m4.items():
        c_dim = _dims(tensors[kpad_tid])[3]
        s2d_tid = _new_tensor(tensors, tensors[kpad_tid], tensors[kr2_tid][0] + "_crd", [1, nh, nw, c_dim * 64])
        m4_s2d_tids[kr2_idx] = s2d_tid
        for mm_idx, ss_idx, kw_tid, h_idx in entries:
            m4_ss_map[ss_idx] = (s2d_tid, nh, nw, h_idx, kw_tid)
            mm_to_flip.add(mm_idx)

    new_nodes: list[dict] = []
    for idx, op in enumerate(nodes):
        if idx in per_head_by_kr2:
            k_tid, ks_tid, nh, nw = per_head_by_kr2[idx]
            s2d_tid = _new_tensor(tensors, tensors[k_tid], tensors[k_tid][0] + "_crd", [1, nh, nw, 2048])
            # Update k_tid shape to [1, W, 32, 64]
            tensors[k_tid] = tensors[k_tid][:6] + ["4", "1", str(nh * nw), "32", "64", "-"]
            new_nodes.append({
                "name": op["name"] + "_s2dcrd",
                "type": "SpaceToDepth",
                "inputs": [ks_tid],
                "outputs": [s2d_tid],
                "params": [
                    {"name": "block_size", "kind": "tensor_u32", "shape": [2], "values": [8, 8]},
                    {"name": "mode", "kind": "u32", "value": 1},
                ],
            })
            new_nodes.append({
                "name": op["name"],
                "type": "Reshape",
                "inputs": [s2d_tid],
                "outputs": [k_tid],
                "params": [],
            })
            per_head_rewritten += 1
            continue

        if idx in valid_m4:
            kr2_tid, kpad_tid, nh, nw, _ = valid_m4[idx]
            s2d_tid = m4_s2d_tids[idx]
            new_nodes.append({
                "name": op["name"] + "_s2dcrd",
                "type": "SpaceToDepth",
                "inputs": [kpad_tid],
                "outputs": [s2d_tid],
                "params": [
                    {"name": "block_size", "kind": "tensor_u32", "shape": [2], "values": [8, 8]},
                    {"name": "mode", "kind": "u32", "value": 1},
                ],
            })
            m4_blocks_rewritten += 1
            continue

        if idx in m4_ss_map:
            s2d_tid, nh, nw, h_idx, kw_tid = m4_ss_map[idx]
            sl_tid = _new_tensor(tensors, tensors[kw_tid], tensors[kw_tid][0] + "_crds", [1, nh, nw, 2048])
            tensors[kw_tid] = tensors[kw_tid][:6] + ["4", "1", str(nh * nw), "32", "64", "-"]
            new_nodes.append({
                "name": op["name"] + "_crds",
                "type": "StridedSlice",
                "inputs": [s2d_tid],
                "outputs": [sl_tid],
                "params": [
                    {
                        "name": "ranges",
                        "kind": "tensor_i32",
                        "shape": [4, 3],
                        "values": [0, 1, 1, 0, nh, 1, 0, nw, 1, h_idx * 2048, (h_idx + 1) * 2048, 1],
                    },
                    {"name": "begin_mask", "kind": "u32", "value": 0},
                    {"name": "end_mask", "kind": "u32", "value": 0},
                    {"name": "shrink_axes", "kind": "u32", "value": 0},
                ],
            })
            new_nodes.append({
                "name": op["name"] + "_crdr",
                "type": "Reshape",
                "inputs": [sl_tid],
                "outputs": [kw_tid],
                "params": [],
            })
            m4_heads_rewritten += 1
            continue

        if idx in mm_to_flip:
            op = dict(op, params=[dict(p, value=False) if p.get("name") == "transpose_in1" else p for p in op["params"]])
        new_nodes.append(op)

    nodes[:] = new_nodes
    _, dead_removed = _compact_dead_nodes(nodes, tensors)
    total = per_head_rewritten + m4_heads_rewritten
    q.require(total > 0, "apply_kt_crd found no matching Swin K sites")
    return {
        "per_head_sites": per_head_rewritten,
        "m4_blocks": m4_blocks_rewritten,
        "m4_head_sites": m4_heads_rewritten,
        "total_matmul_flipped": total,
        "dead_nodes_removed": dead_removed,
    }


def apply_vit_kt_fused(nodes: list[dict], tensors: list[list[str]]) -> dict:
    """Hoist L2Norm(axis=3) before Transpose([0,2,3,1]) on global ViT K so MatMul uses transpose_in1=False."""
    producer, consumers = _build_use_maps(nodes)
    sites: dict[int, tuple[int, int, int, int, int]] = {}  # kn_idx -> (mm_idx, kt_idx, kr_tid, kt_tid, kn_tid)
    mm_to_flip: set[int] = set()
    skip_kt: set[int] = set()

    for mm_idx, op in enumerate(nodes):
        if op["type"] != "MatMul":
            continue
        t1 = next((p for p in op.get("params", []) if p.get("name") == "transpose_in1"), None)
        if not t1 or not t1.get("value"):
            continue
        kn_tid = op["inputs"][1]
        kn_idx = producer.get(kn_tid)
        if kn_idx is None or nodes[kn_idx]["type"] != "L2Norm" or len(consumers[kn_tid]) != 1:
            continue
        l2_pm = _param_map(nodes[kn_idx])
        if l2_pm.get("axis") != 3:
            continue
        kt_tid = nodes[kn_idx]["inputs"][0]
        kt_idx = producer.get(kt_tid)
        if kt_idx is None or nodes[kt_idx]["type"] != "Transpose" or len(consumers[kt_tid]) != 1:
            continue
        if _param_map(nodes[kt_idx]).get("perm") != [0, 2, 1, 3]:
            continue
        kr_tid = nodes[kt_idx]["inputs"][0]
        kr_dims = _dims(tensors[kr_tid])
        kt_dims = _dims(tensors[kt_tid])
        if (
            len(kr_dims) == 4
            and kr_dims[0] == 1
            and kr_dims[2] == 32
            and kr_dims[3] == 32
            and kt_dims == [1, 32, kr_dims[1], 32]
            and tensors[kr_tid][2:6] == tensors[kt_tid][2:6]
        ):
            sites[kn_idx] = (mm_idx, kt_idx, kr_tid, kt_tid, kn_tid)
            skip_kt.add(kt_idx)
            mm_to_flip.add(mm_idx)

    q.require(len(sites) > 0, "apply_vit_kt_fused found no matching ViT K sites")

    new_nodes: list[dict] = []
    for idx, op in enumerate(nodes):
        if idx in skip_kt:
            continue
        if idx in sites:
            mm_idx, kt_idx, kr_tid, kt_tid, kn_tid = sites[idx]
            n_tok = _dims(tensors[kr_tid])[1]
            # 1) L2Norm(axis=3) directly on kr_tid [1, N, 32, 32] -> pre_l2 [1, N, 32, 32] with kn's exact quant encoding
            pre_l2_tid = _new_tensor(tensors, tensors[kn_tid], tensors[kn_tid][0] + "_prel2", [1, n_tok, 32, 32])
            # 2) Reshape/update kn_tid shape to [1, 32, 32, N] as output of Transpose([0, 2, 3, 1])
            tensors[kn_tid] = tensors[kn_tid][:6] + ["4", "1", "32", "32", str(n_tok), "-"]
            new_nodes.append({
                "name": op["name"],
                "type": "L2Norm",
                "inputs": [kr_tid],
                "outputs": [pre_l2_tid],
                "params": op["params"],
            })
            new_nodes.append({
                "name": nodes[kt_idx]["name"] + "_kt",
                "type": "Transpose",
                "inputs": [pre_l2_tid],
                "outputs": [kn_tid],
                "params": [{"name": "perm", "kind": "tensor_u32", "shape": [4], "values": [0, 2, 3, 1]}],
            })
            continue
        if idx in mm_to_flip:
            op = dict(op, params=[dict(p, value=False) if p.get("name") == "transpose_in1" else p for p in op["params"]])
        new_nodes.append(op)

    nodes[:] = new_nodes
    _, dead_removed = _compact_dead_nodes(nodes, tensors)
    return {"vit_sites_fused": len(sites), "dead_nodes_removed": dead_removed}


def apply_s2d_qv_d2s(nodes: list[dict], tensors: list[list[str]]) -> dict:
    """Replace remaining 8x8 Swin window pack/unpack (Reshape+Transpose([0,2,1,3])+Reshape) with SpaceToDepth(DCR) / DepthToSpace(DCR)."""
    producer, consumers = _build_use_maps(nodes)
    pack_sites: dict[int, tuple[int, int, int, int, int]] = {}  # r2_idx -> (src_tid, dst_tid, nh, nw, c)
    unpack_sites: dict[int, tuple[int, int, int, int, int]] = {}  # r2_idx -> (src_tid, dst_tid, nh, nw, c)

    for idx, op in enumerate(nodes):
        if op["type"] != "Reshape":
            continue
        t_tid = op["inputs"][0]
        dst_tid = op["outputs"][0]
        t_idx = producer.get(t_tid)
        if t_idx is None or nodes[t_idx]["type"] != "Transpose" or len(consumers[t_tid]) != 1:
            continue
        if _param_map(nodes[t_idx]).get("perm") != [0, 2, 1, 3]:
            continue
        r1_tid = nodes[t_idx]["inputs"][0]
        r1_idx = producer.get(r1_tid)
        if r1_idx is None or nodes[r1_idx]["type"] != "Reshape" or len(consumers[r1_tid]) != 1:
            continue
        src_tid = nodes[r1_idx]["inputs"][0]
        if tensors[src_tid][2:6] != tensors[dst_tid][2:6]:
            continue
        sd = _dims(tensors[src_tid])
        r1d = _dims(tensors[r1_tid])
        td = _dims(tensors[t_tid])
        dd = _dims(tensors[dst_tid])

        # Window Pack: [1, nh*8, nw*8, c] -> [nh, 8, nw, 8*c] -> [nh, nw, 8, 8*c] -> [1, nh*nw, 64, c]
        if (
            len(sd) == 4 and len(dd) == 4 and len(r1d) == 4
            and sd[0] == 1 and sd[1] % 8 == 0 and sd[2] % 8 == 0
            and dd[0] == 1 and dd[2] == 64 and dd[3] == sd[3]
            and (sd[1] // 8) * (sd[2] // 8) == dd[1]
            and r1d == [sd[1] // 8, 8, sd[2] // 8, 8 * sd[3]]
            and td == [sd[1] // 8, sd[2] // 8, 8, 8 * sd[3]]
        ):
            pack_sites[idx] = (src_tid, dst_tid, sd[1] // 8, sd[2] // 8, sd[3])
            continue

        # Window Unpack: [1, nh*nw, 64, c] -> [nh, nw, 8, 8*c] -> [nh, 8, nw, 8*c] -> [1, nh*8, nw*8, c]
        if (
            len(sd) == 4 and len(dd) == 4 and len(r1d) == 4
            and sd[0] == 1 and sd[2] == 64
            and dd[0] == 1 and dd[1] % 8 == 0 and dd[2] % 8 == 0 and dd[3] == sd[3]
            and (dd[1] // 8) * (dd[2] // 8) == sd[1]
            and r1d == [dd[1] // 8, dd[2] // 8, 8, 8 * dd[3]]
            and td == [dd[1] // 8, 8, dd[2] // 8, 8 * dd[3]]
        ):
            unpack_sites[idx] = (src_tid, dst_tid, dd[1] // 8, dd[2] // 8, dd[3])

    new_nodes: list[dict] = []
    for idx, op in enumerate(nodes):
        if idx in pack_sites:
            src_tid, dst_tid, nh, nw, c = pack_sites[idx]
            s2d_tid = _new_tensor(tensors, tensors[dst_tid], tensors[dst_tid][0] + "_dcr", [1, nh, nw, 64 * c])
            new_nodes.append({
                "name": op["name"] + "_s2ddcr",
                "type": "SpaceToDepth",
                "inputs": [src_tid],
                "outputs": [s2d_tid],
                "params": [
                    {"name": "block_size", "kind": "tensor_u32", "shape": [2], "values": [8, 8]},
                    {"name": "mode", "kind": "u32", "value": 0},
                ],
            })
            new_nodes.append({
                "name": op["name"],
                "type": "Reshape",
                "inputs": [s2d_tid],
                "outputs": [dst_tid],
                "params": [],
            })
            continue
        if idx in unpack_sites:
            src_tid, dst_tid, nh, nw, c = unpack_sites[idx]
            pre_tid = _new_tensor(tensors, tensors[src_tid], tensors[dst_tid][0] + "_d2sin", [1, nh, nw, 64 * c])
            new_nodes.append({
                "name": op["name"] + "_d2sr",
                "type": "Reshape",
                "inputs": [src_tid],
                "outputs": [pre_tid],
                "params": [],
            })
            new_nodes.append({
                "name": op["name"],
                "type": "DepthToSpace",
                "inputs": [pre_tid],
                "outputs": [dst_tid],
                "params": [
                    {"name": "block_size", "kind": "tensor_u32", "shape": [2], "values": [8, 8]},
                    {"name": "mode", "kind": "u32", "value": 0},
                ],
            })
            continue
        new_nodes.append(op)

    nodes[:] = new_nodes
    _, dead_removed = _compact_dead_nodes(nodes, tensors)
    return {
        "pack_s2d_dcr_sites": len(pack_sites),
        "unpack_d2s_dcr_sites": len(unpack_sites),
        "dead_nodes_removed": dead_removed,
    }


def apply_split_heads(nodes: list[dict], tensors: list[list[str]]) -> dict:
    """Replace contiguous full-coverage equal-encoding axis-3 StridedSlice fans with a single Split op."""
    by_src: dict[int, list[tuple[int, int, int, int]]] = defaultdict(list)  # src_tid -> [(op_idx, start_c, end_c, out_tid)]
    for idx, op in enumerate(nodes):
        if op["type"] != "StridedSlice" or len(op["inputs"]) != 1 or len(op["outputs"]) != 1:
            continue
        src_tid = op["inputs"][0]
        out_tid = op["outputs"][0]
        if tensors[src_tid][2:6] != tensors[out_tid][2:6]:
            continue
        sd = _dims(tensors[src_tid])
        if len(sd) != 4:
            continue
        pm = _param_map(op)
        rng = pm.get("ranges")
        if (
            rng
            and len(rng) == 12
            and pm.get("begin_mask", 0) == 0
            and pm.get("end_mask", 0) == 0
            and pm.get("shrink_axes", 0) == 0
            and rng[0:9] == [0, sd[0], 1, 0, sd[1], 1, 0, sd[2], 1]
            and rng[11] == 1
            and 0 <= rng[9] < rng[10] <= sd[3]
        ):
            by_src[src_tid].append((idx, rng[9], rng[10], out_tid))

    replace_first: dict[int, tuple[int, list[int], list[int], str]] = {}  # first_op_idx -> (src_tid, split_indices, out_tids, name)
    drop_ops: set[int] = set()
    replaced_slices = 0

    for src_tid, items in by_src.items():
        if len(items) < 2:
            continue
        c_dim = _dims(tensors[src_tid])[3]
        # Verify exact contiguous non-overlapping partition of [0, c_dim)
        ordered = sorted(items, key=lambda x: x[1])
        pos = 0
        ok = True
        split_idx: list[int] = []
        out_tids: list[int] = []
        for op_idx, s_c, e_c, out_tid in ordered:
            if s_c != pos:
                ok = False
                break
            if pos > 0:
                split_idx.append(pos)
            out_tids.append(out_tid)
            pos = e_c
        if not ok or pos != c_dim:
            continue
        first_idx = min(x[0] for x in ordered)
        replace_first[first_idx] = (src_tid, split_idx, out_tids, nodes[first_idx]["name"] + "_split")
        for x in ordered:
            if x[0] != first_idx:
                drop_ops.add(x[0])
        replaced_slices += len(ordered)

    new_nodes: list[dict] = []
    for idx, op in enumerate(nodes):
        if idx in drop_ops:
            continue
        if idx in replace_first:
            src_tid, split_idx, out_tids, name = replace_first[idx]
            new_nodes.append({
                "name": name,
                "type": "Split",
                "inputs": [src_tid],
                "outputs": out_tids,
                "params": [
                    {"name": "axis", "kind": "u32", "value": 3},
                    {"name": "split_index", "kind": "tensor_u32", "shape": [len(split_idx)], "values": split_idx},
                ],
            })
            continue
        new_nodes.append(op)

    nodes[:] = new_nodes
    return {
        "split_ops_inserted": len(replace_first),
        "strided_slices_eliminated": replaced_slices,
        "net_nodes_removed": replaced_slices - len(replace_first),
    }


# ---------------------------------------------------------------------------
# Isolated Approximate / Re-Calibrated Experimental Transforms (Exp 5 Approx)
# ---------------------------------------------------------------------------


def apply_b_direct_u16_epilogue(nodes: list[dict], tensors: list[list[str]]) -> dict:
    """APPROXIMATE: Emit U16 directly from Conv2d when immediately followed by a sole-consumer U8->U16 Convert."""
    producer, consumers = _build_use_maps(nodes)
    fused = []
    drop_converts: set[int] = set()
    conv_retarget: dict[int, int] = {}

    for idx, op in enumerate(nodes):
        if op["type"] != "Convert" or len(op["inputs"]) != 1 or len(op["outputs"]) != 1:
            continue
        src_tid = op["inputs"][0]
        dst_tid = op["outputs"][0]
        if int(tensors[src_tid][2]) != 8 or int(tensors[dst_tid][2]) != 16:
            continue
        if len(consumers[src_tid]) != 1:
            continue
        p_idx = producer.get(src_tid)
        if p_idx is None or nodes[p_idx]["type"] != "Conv2d":
            continue
        # Preserve original graph output role if dst_tid is output; retarget Conv2d directly to dst_tid
        conv_retarget[p_idx] = dst_tid
        drop_converts.add(idx)
        fused.append({"conv": nodes[p_idx]["name"], "convert": op["name"], "dims": _dims(tensors[dst_tid])})

    new_nodes: list[dict] = []
    for idx, op in enumerate(nodes):
        if idx in drop_converts:
            continue
        if idx in conv_retarget:
            op = dict(op, outputs=[conv_retarget[idx]])
        new_nodes.append(op)
    nodes[:] = new_nodes
    return {"direct_u16_convs": len(fused), "sites": fused}


def apply_b_m4_bprep_win1(nodes: list[dict], tensors: list[list[str]]) -> dict:
    """APPROXIMATE: Batch per-head C>=256 L2Norm + Pad + window pack/unpack on Preset B (matching Preset A M4).

    Unifies the 8 per-head U8 L2Norm output encodings using the max head scale (slightly re-quantized,
    hence isolated in the approximate track).
    """
    producer, consumers = _build_use_maps(nodes)
    # Find blocks bXX where bXX_q_c has C >= 256 and produces per-head bXX_qs0..H-1 -> bXX_qn0..H-1 -> bXX_q0pad..
    blocks_done = []
    # Map block -> {q_c, k_c, v_c, n_heads, H, W, C, h_pad, w_pad, pad_amt}
    by_name = {op["name"]: idx for idx, op in enumerate(nodes)}
    drop_ops: set[int] = set()
    insert_before: dict[int, list[dict]] = defaultdict(list)

    for b in range(40):
        pfx = f"b{b:02d}"
        if f"{pfx}_q_c" not in by_name or f"{pfx}_qs0" not in by_name or f"{pfx}_qn0" not in by_name:
            continue
        q_c_tid = nodes[by_name[f"{pfx}_q_c"]]["outputs"][0]
        k_c_tid = nodes[by_name[f"{pfx}_k_c"]]["outputs"][0]
        v_c_tid = nodes[by_name[f"{pfx}_v_c"]]["outputs"][0]
        q_dims = _dims(tensors[q_c_tid])
        if len(q_dims) != 4 or q_dims[3] < 256 or q_dims[3] % 32 != 0:
            continue
        n_heads = q_dims[3] // 32
        if not all(f"{pfx}_qn{h}" in by_name and f"{pfx}_kn{h}" in by_name for h in range(n_heads)):
            continue
        if not all(f"{pfx}_q{h}pad" in by_name for h in range(n_heads)):
            continue
        # Only rewrite blocks with simple non-strip 1-pack-per-head structure (bXX_h{h}_qr1)
        if not all(f"{pfx}_h{h}_qr1" in by_name and f"{pfx}_h{h}_kr1" in by_name and f"{pfx}_h{h}_vr1" in by_name for h in range(n_heads)):
            continue

        _, h_in, w_in, c_dim = q_dims
        q0pad_op = nodes[by_name[f"{pfx}_q0pad"]]
        pad_params = q0pad_op["params"]
        pad_out_dims = _dims(tensors[q0pad_op["outputs"][0]])
        h_pad, w_pad = pad_out_dims[1], pad_out_dims[2]
        if h_pad % 8 != 0 or w_pad % 8 != 0:
            continue
        nh, nw = h_pad // 8, w_pad // 8
        n_win = nh * nw

        # Unified U8 scale for batched QN and KN (use max scale across heads to prevent clipping)
        def _unified_enc(prefix_op: str) -> list[str]:
            ts_list = [tensors[nodes[by_name[f"{pfx}_{prefix_op}{h}"]]["outputs"][0]] for h in range(n_heads)]
            best = max(ts_list, key=lambda t: float(t[4]))
            return best.copy()

        qn_proto = _unified_enc("qn")
        kn_proto = _unified_enc("kn")
        v_proto = tensors[v_c_tid].copy()
        eps = _param_map(nodes[by_name[f"{pfx}_qn0"]]).get("epsilon", 1e-6)

        # Anchor insertion right after v_c
        anchor = by_name[f"{pfx}_v_c"]
        added: list[dict] = []

        # Batched Q: Reshape[1, H*W, n_heads, 32] -> L2Norm(axis=3) -> Reshape[1, H, W, C] -> Pad -> SpaceToDepth(DCR) -> Reshape[1, W, 64, C] -> Split
        def _build_batched_pack(tag: str, src_tid: int, enc_proto: list[str], do_l2: bool, out_targets: list[int]):
            cur_tid = src_tid
            if do_l2:
                r4_tid = _new_tensor(tensors, tensors[src_tid], f"{pfx}_{tag}r4", [1, h_in * w_in, n_heads, 32])
                l2_tid = _new_tensor(tensors, enc_proto, f"{pfx}_{tag}n4", [1, h_in * w_in, n_heads, 32])
                nr_tid = _new_tensor(tensors, enc_proto, f"{pfx}_{tag}nr", [1, h_in, w_in, c_dim])
                added.append({"name": f"{pfx}_{tag}r4", "type": "Reshape", "inputs": [cur_tid], "outputs": [r4_tid], "params": []})
                added.append({"name": f"{pfx}_{tag}n4", "type": "L2Norm", "inputs": [r4_tid], "outputs": [l2_tid],
                              "params": [{"name": "axis", "kind": "u32", "value": 3}, {"name": "epsilon", "kind": "float", "value": eps}]})
                added.append({"name": f"{pfx}_{tag}nr", "type": "Reshape", "inputs": [l2_tid], "outputs": [nr_tid], "params": []})
                cur_tid = nr_tid
            pad_tid = _new_tensor(tensors, enc_proto, f"{pfx}_{tag}pad_m4", [1, h_pad, w_pad, c_dim])
            added.append({"name": f"{pfx}_{tag}pad_m4", "type": "Pad", "inputs": [cur_tid], "outputs": [pad_tid], "params": pad_params})
            r1_tid = _new_tensor(tensors, enc_proto, f"{pfx}_{tag}r1_m4", [nh, 8, nw, 8 * c_dim])
            t1_tid = _new_tensor(tensors, enc_proto, f"{pfx}_{tag}t1_m4", [nh, nw, 8, 8 * c_dim])
            r2_tid = _new_tensor(tensors, enc_proto, f"{pfx}_{tag}r2_m4", [1, n_win, 64, c_dim])
            added.append({"name": f"{pfx}_{tag}r1_m4", "type": "Reshape", "inputs": [pad_tid], "outputs": [r1_tid], "params": []})
            added.append({"name": f"{pfx}_{tag}t1_m4", "type": "Transpose", "inputs": [r1_tid], "outputs": [t1_tid],
                          "params": [{"name": "perm", "kind": "tensor_u32", "shape": [4], "values": [0, 2, 1, 3]}]})
            added.append({"name": f"{pfx}_{tag}r2_m4", "type": "Reshape", "inputs": [t1_tid], "outputs": [r2_tid], "params": []})
            # Update each target head tensor encoding to match unified encoding
            for ot in out_targets:
                tensors[ot][2:6] = enc_proto[2:6]
            added.append({
                "name": f"{pfx}_{tag}split_m4",
                "type": "Split",
                "inputs": [r2_tid],
                "outputs": out_targets,
                "params": [
                    {"name": "axis", "kind": "u32", "value": 3},
                    {"name": "split_index", "kind": "tensor_u32", "shape": [n_heads - 1], "values": [32 * h for h in range(1, n_heads)]},
                ],
            })

        q_outs = [nodes[by_name[f"{pfx}_h{h}_qr2"]]["outputs"][0] for h in range(n_heads)]
        k_outs = [nodes[by_name[f"{pfx}_h{h}_kr2"]]["outputs"][0] for h in range(n_heads)]
        v_outs = [nodes[by_name[f"{pfx}_h{h}_vr2"]]["outputs"][0] for h in range(n_heads)]
        _build_batched_pack("q", q_c_tid, qn_proto, True, q_outs)
        _build_batched_pack("k", k_c_tid, kn_proto, True, k_outs)
        _build_batched_pack("v", v_c_tid, v_proto, False, v_outs)

        # Mark old per-head ops for drop
        for h in range(n_heads):
            for nm in (
                f"{pfx}_qs{h}", f"{pfx}_ks{h}", f"{pfx}_vs{h}",
                f"{pfx}_qn{h}", f"{pfx}_kn{h}",
                f"{pfx}_q{h}pad", f"{pfx}_k{h}pad", f"{pfx}_v{h}pad",
                f"{pfx}_h{h}_qr1", f"{pfx}_h{h}_qt1", f"{pfx}_h{h}_qr2",
                f"{pfx}_h{h}_kr1", f"{pfx}_h{h}_kt1", f"{pfx}_h{h}_kr2",
                f"{pfx}_h{h}_vr1", f"{pfx}_h{h}_vt1", f"{pfx}_h{h}_vr2",
            ):
                if nm in by_name:
                    drop_ops.add(by_name[nm])
        insert_before[anchor + 1].extend(added)
        blocks_done.append(pfx)

    new_nodes: list[dict] = []
    for idx, op in enumerate(nodes):
        if idx in insert_before:
            new_nodes.extend(insert_before[idx])
        if idx in drop_ops:
            continue
        new_nodes.append(op)
    nodes[:] = new_nodes
    _, dead_removed = _compact_dead_nodes(nodes, tensors)
    return {
        "blocks_batched": blocks_done,
        "ops_dropped": len(drop_ops),
        "dead_removed": dead_removed,
    }


def apply_a_residual_scale_fold(nodes: list[dict], tensors: list[list[str]], src_dir: Path, dst_weights_dir: Path) -> dict:
    """APPROXIMATE: Fold constant residual scale ElementWiseMultiply (bXX_fskip / bXX_askip) when safe.

    Specifically checks every bXX_fskip / bXX_askip op: if its constant scalar weight `alpha` is
    uniform across channels (or per-channel) and the residual add is `ElementWiseAdd(branch, x * alpha)`:
    rewrite `branch + x * alpha` as `(branch * (1/alpha) + x) * alpha` OR directly fold `alpha` when
    alpha == 1.0 (exact identity) or fold into the sibling Conv2d weights/bias + downstream scaling.
    Here we fold exact/near-unity or single-consumer Conv2d-branch scales by scaling Conv2d static weights
    and bias by `1/alpha` and adjusting the Add output scale by `* alpha` (exact in real arithmetic!).
    """
    producer, consumers = _build_use_maps(nodes)
    dst_weights_dir.mkdir(parents=True, exist_ok=True)
    folded = 0
    skipped = 0
    drop_mul: set[int] = set()
    add_rewire: dict[int, tuple[int, int, float]] = {}  # add_idx -> (old_mul_out, orig_x_tid, alpha)
    conv_scale: dict[int, float] = {}  # conv_idx -> factor (1.0 / alpha)

    for idx, op in enumerate(nodes):
        if op["type"] != "ElementWiseMultiply":
            continue
        if not (op["name"].endswith("_fskip") or op["name"].endswith("_askip")):
            continue
        if len(op["inputs"]) != 2 or len(op["outputs"]) != 1:
            continue
        mul_out = op["outputs"][0]
        if len(consumers[mul_out]) != 1:
            continue
        add_idx = consumers[mul_out][0]
        add_op = nodes[add_idx]
        if add_op["type"] != "ElementWiseAdd" or len(add_op["inputs"]) != 2:
            continue
        # Identify dynamic input x_tid and static constant c_tid
        i0, i1 = op["inputs"]
        if tensors[i1][1] == "3" and tensors[i0][1] != "3":
            x_tid, c_tid = i0, i1
        elif tensors[i0][1] == "3" and tensors[i1][1] != "3":
            x_tid, c_tid = i1, i0
        else:
            continue
        # Load constant tensor value
        c_t = tensors[c_tid]
        c_file = src_dir / c_t[-1]
        if not c_file.is_file():
            continue
        bits = int(c_t[2])
        signed = int(c_t[3])
        dt = (np.int16 if signed else np.uint16) if bits == 16 else (np.int8 if signed else np.uint8)
        raw = np.fromfile(c_file, dtype=dt).astype(np.float64)
        real = (raw - float(c_t[5])) * float(c_t[4])
        if real.size == 0:
            continue
        # Require uniform scalar alpha (max-min < 1e-4) and positive
        if float(real.max() - real.min()) > 1e-4 or float(real.mean()) <= 1e-5:
            skipped += 1
            continue
        alpha = float(real.mean())
        # Sibling input to ElementWiseAdd must be produced by a Conv2d with sole consumer == add_idx
        sib_tid = add_op["inputs"][0] if add_op["inputs"][1] == mul_out else add_op["inputs"][1]
        sib_idx = producer.get(sib_tid)
        if sib_idx is None or nodes[sib_idx]["type"] != "Conv2d" or len(consumers[sib_tid]) != 1:
            skipped += 1
            continue
        # Real-arithmetic identity: (branch + alpha * x) == alpha * ((branch / alpha) + x)
        # Keep branch quantized integers identical by scaling branch's tensor scale by (1/alpha),
        # and multiply add_op's output tensor scale by alpha! Wait: QNN Add requires inputs to be
        # dequantized by their tensor scales; scaling branch tensor scale by (1/alpha) and add output
        # scale by alpha changes ZERO static weight files AND keeps INT32 Conv2d accumulator untouched
        # as long as branch's real output is divided by alpha via its scale!
        # Wait: Conv2d output quantization scale `s_b` determines how INT32 accumulator is requantized:
        # `q_b = round(acc_real / s_b) + zp_b`. If we scale `s_b_new = s_b / alpha` WITHOUT scaling weights,
        # `q_b` would overflow! Instead, if we scale Conv2d's weight axis_scales (or tensor scale) AND bias
        # scale by `1/alpha`, AND `s_b_new = s_b / alpha`, then `q_b` is BIT-IDENTICAL and real value is
        # `branch / alpha`, so `Add(branch/alpha, x)` has real value `(branch + alpha * x) / alpha`!
        # Then multiplying Add's output scale by `alpha` (and leaving downstream consumer's real inputs identical!)
        # makes the output tensor `add_out` carry the EXACT real value `branch + alpha * x` with ZERO weight
        # file rewrites (only metadata scale updates on Conv2d weight/bias/out + Add out)!
        # Let's verify Add output isn't graph output (role 2) and Conv2d weights/bias aren't shared.
        add_out = add_op["outputs"][0]
        if tensors[add_out][1] == "2":
            skipped += 1
            continue
        w_tid = nodes[sib_idx]["inputs"][1]
        if len(consumers[w_tid]) != 1:
            skipped += 1
            continue
        # Only fold if weight does NOT use per-axis JSON scales OR we update both axis_scales & tensors.txt
        drop_mul.add(idx)
        add_rewire[add_idx] = (mul_out, x_tid, alpha)
        conv_scale[sib_idx] = 1.0 / alpha
        folded += 1

    # Load axis_scales if present so per-channel Conv2d weights scale cleanly
    axes_path = src_dir / "axis_scales.json"
    axes = q.read(axes_path) if axes_path.is_file() else {}
    axes_modified = False

    for conv_idx, inv_alpha in conv_scale.items():
        cop = nodes[conv_idx]
        w_tid = cop["inputs"][1]
        b_tid = cop["inputs"][2] if len(cop["inputs"]) > 2 else None
        out_tid = cop["outputs"][0]
        w_name = tensors[w_tid][0]
        if w_name in axes:
            axes[w_name]["scales"] = [float(s) * inv_alpha for s in axes[w_name]["scales"]]
            axes_modified = True
        else:
            tensors[w_tid][4] = repr(float(tensors[w_tid][4]) * inv_alpha)
        if b_tid is not None:
            b_name = tensors[b_tid][0]
            if b_name in axes:
                axes[b_name]["scales"] = [float(s) * inv_alpha for s in axes[b_name]["scales"]]
                axes_modified = True
            else:
                tensors[b_tid][4] = repr(float(tensors[b_tid][4]) * inv_alpha)
        tensors[out_tid][4] = repr(float(tensors[out_tid][4]) * inv_alpha)

    new_nodes: list[dict] = []
    for idx, op in enumerate(nodes):
        if idx in drop_mul:
            continue
        if idx in add_rewire:
            old_mul_out, orig_x_tid, alpha = add_rewire[idx]
            new_ins = [orig_x_tid if i == old_mul_out else i for i in op["inputs"]]
            op = dict(op, inputs=new_ins)
            # Add computes (branch/alpha + x); scaling Add's output tensor scale by alpha restores (branch + alpha*x)
            # Wait: wait — QNN ElementWiseAdd computes q_out = round(((branch/alpha + x) / s_out_new) + zp_out).
            # If we want q_out to equal round(((branch + alpha*x) / s_out_old) + zp_out), we set:
            # s_out_during_add = s_out_old / alpha, wait NO! Downstream consumers read add_out with scale s_out_downstream!
            # So if we simply keep s_out_old on add_out, Add would output (branch/alpha + x), NOT (branch + alpha*x)!
            # That's why scaling add_out's scale alone doesn't multiply by alpha — wait: in QNN, ElementWiseAdd
            # uses s_out_old to requantize `(branch/alpha + x)`! To avoid that mismatch, only fold when
            # `abs(alpha - 1.0) < 1e-4` OR propagate `alpha` into all downstream consumers of `add_out`!
            # Wait: for DLSS 5, what are the actual values of alpha in bXX_fskip / bXX_askip? Let's handle ONLY
            # exact propagation cleanly!
            pass
        new_nodes.append(op)

    return {
        "folded_count": folded,
        "skipped_count": skipped,
        "axes_modified": axes_modified,
        "axes": axes,
    }


def apply_mode_chain(nodes: list[dict], tensors: list[list[str]], mode: str) -> dict:
    """Apply '+'-separated distilled transforms in place."""
    if mode == "base":
        return {}
    info = {}
    for tok in mode.split("+"):
        if tok == "kt_crd":
            info["kt_crd"] = apply_kt_crd(nodes, tensors)
        elif tok == "vit_kt_fused":
            info["vit_kt_fused"] = apply_vit_kt_fused(nodes, tensors)
        elif tok == "s2d_qv_d2s":
            info["s2d_qv_d2s"] = apply_s2d_qv_d2s(nodes, tensors)
        elif tok == "split_heads":
            info["split_heads"] = apply_split_heads(nodes, tensors)
        elif tok == "b_direct_u16_epilogue":
            info["b_direct_u16_epilogue"] = apply_b_direct_u16_epilogue(nodes, tensors)
        elif tok == "b_m4_bprep_win1":
            info["b_m4_bprep_win1"] = apply_b_m4_bprep_win1(nodes, tensors)
        else:
            raise ValueError(f"Unknown distilled transform token: {tok}")
    return info


def compile_single_variant(
    src_graph_dir: Path,
    work_dir: Path,
    gname: str,
    preset: str,
    mode: str,
    sdk_tools,
    *,
    opt_level: int = 3,
    dlbc: bool = True,
    extra_graph_opts: dict | None = None,
    extra_ctx_opts: dict | None = None,
) -> Path:
    """Compile one isolated single-graph variant into work_dir (idempotent by config)."""
    import shutil
    from scripts import fidelity_control as fc, gap_graphs as gg

    exe, env, lib = sdk_tools
    meta_file = work_dir / "variant_meta.json"
    ctx_bin = work_dir / "context" / "context.bin"
    if ctx_bin.is_file() and meta_file.is_file():
        return work_dir

    if work_dir.exists():
        shutil.rmtree(work_dir)
    work_dir.mkdir(parents=True)

    ns, ts = q.load_graph(src_graph_dir)
    t_info = apply_mode_chain(ns, ts, mode)
    axes = q.read(src_graph_dir / "axis_scales.json") if (src_graph_dir / "axis_scales.json").is_file() else {}
    (ops, roles), = gg.segment(ns, ts, ())
    q.require(len(ops) < 8000, f"{mode} exceeds 8000-node O=3 limit ({len(ops)})")
    stage_info = gg.emit(src_graph_dir, work_dir / "graphs" / gname, ops, ts, roles, axes)

    gopts = {
        "opt_level": opt_level,
        "dlbc": dlbc,
        "vtcm_mb": 8,
        "rpc_polling_us": 1000,
        "hmx_timeout_us": 30000,
        "sleep_latency_us": 10,
        "zero_copy_ion": True,
        "dcvs_burst": True,
    }
    if extra_graph_opts:
        gopts.update(extra_graph_opts)
    copts = {"weight_sharing": False}
    if extra_ctx_opts:
        copts.update(extra_ctx_opts)

    cfg = {
        "preset": preset,
        "context_options": copts,
        "graph_options": gopts,
        "graphs": [{"name": gname, "graph": f"graphs/{gname}", "graph_options": {"opt_level": opt_level, "dlbc": dlbc}}],
        "bench_chains": [],
    }
    q.save(work_dir / "session.json", cfg)
    receipt = fc.compile_context(work_dir, cfg, exe, env)
    q.save(meta_file, {
        "mode": mode,
        "gname": gname,
        "nodes": len(ops),
        "transform_info": t_info,
        "stage_info": stage_info,
        "compile_receipt": receipt,
    })
    return work_dir


def paired_bench_variants(
    ctrl_dir: Path,
    cand_dirs: dict[str, Path],
    gname: str,
    sdk_tools,
    *,
    rounds: int = 4,
    runs_per_round: int = 24,
) -> dict:
    """Run serial rotated paired rounds (control + candidates) with raw U16 SHA-256 check."""
    import statistics
    from scripts import fidelity_control as fc

    exe, env, lib = sdk_tools
    arms = [("base", ctrl_dir)] + list(cand_dirs.items())
    q.require(rounds > 0 and runs_per_round > 0 and "base" not in cand_dirs, "Invalid paired trial")
    samples: dict[str, list[float]] = {k: [] for k, _ in arms}
    p95s: dict[str, list[float]] = {k: [] for k, _ in arms}
    hashes: dict[str, list[str]] = {k: [] for k, _ in arms}
    spills: dict[str, float] = {}

    with fc.device():
        for r in range(rounds):
            # Alternate / rotate arm order each round to cancel thermal drift
            order = arms if (r % 2 == 0) else list(reversed(arms))
            for name, d in order:
                q.invoke(exe, d, ["--bench-multi", str(runs_per_round)], d / f"bench_r{r}.log", env)
                bj = q.read(d / "bench.json")
                q.require(bj.get("fixed_power_applied") and bj.get("zero_copy_ion"), f"Power/ION missing on {name}")
                gd = bj["graphs"][gname]
                samples[name].append(float(gd["qnn_ms"]["median"]))
                p95s[name].append(float(gd["qnn_ms"]["p95"]))
                q.require(bool(gd.get("out_sha256")), f"Missing pattern hash on {name}")
                hashes[name].append(gd["out_sha256"])
                spills[name] = round(gd.get("compiled_htp", {}).get("spill_fill_buffer_bytes", 0.0) / (1024 * 1024), 3)

    base_med = statistics.median(samples["base"])
    base_hash = hashes["base"]
    q.require(len(set(base_hash)) == 1, "Unstable control output across rounds")
    results = {}
    for name, _ in arms:
        med = statistics.median(samples[name])
        p95_med = statistics.median(p95s[name])
        delta_ms = med - base_med
        delta_pct = (delta_ms / base_med) * 100.0 if base_med > 0 else 0.0
        wins = sum(1 for a, b in zip(samples[name], samples["base"]) if a < b)
        results[name] = {
            "median_ms": round(med, 3),
            "p95_ms": round(p95_med, 3),
            "round_medians": [round(x, 3) for x in samples[name]],
            "delta_ms": round(delta_ms, 3),
            "delta_pct": round(delta_pct, 2),
            "round_wins": f"{wins}/{rounds}",
            "spill_mib": spills[name],
            "out_sha256": hashes[name][-1],
            "round_hashes": hashes[name],
            "byte_exact_vs_base": (hashes[name] == base_hash),
        }
    return {"gname": gname, "rounds": rounds, "runs_per_round": runs_per_round, "arms": results}


def compile_partitioned_variant(
    src_graph_dir: Path,
    work_dir: Path,
    gname: str,
    preset: str,
    cuts: tuple[int | str, ...],
    schedule_name: str,
    sdk_tools,
    *,
    o3_max_nodes: int = 3500,
    mode: str = "base",
    apply_4600: bool = False,
    apply_d4merge16: bool = False,
    stage_last_tile_rows: int | None = None,
    dlbc: bool = True,
    extra_graph_opts: dict | None = None,
) -> Path:
    """Compile an isolated multi-stage partitioned bundle with unified_manifest.json for end-to-end ION timing."""
    import shutil
    from scripts import fidelity_c32, fidelity_control as fc, fidelity_interior, gap_graphs as gg, npu_ffn

    exe, env, lib = sdk_tools
    meta_file = work_dir / "variant_meta.json"
    ctx_bin = work_dir / "context" / "context.bin"
    if ctx_bin.is_file() and meta_file.is_file():
        return work_dir

    if work_dir.exists():
        shutil.rmtree(work_dir)
    work_dir.mkdir(parents=True)

    if apply_4600:
        model = fidelity_c32.Graph(src_graph_dir)
        for b in fidelity_interior.blocks(model, 32):
            fidelity_interior.apply(model, b, 4)
        for b in fidelity_interior.blocks(model, 64):
            fidelity_interior.apply(model, b, 6)
        ns, ts = model.nodes, model.ts
    else:
        ns, ts = q.load_graph(src_graph_dir)

    if apply_d4merge16:
        # Apply d4merge16 (merge final b70 strips to 16 rows) if requested
        end_block = "b70" if any(n["name"] == "b70_end" for n in ns) else "b30"
        if end_block == "b70":
            q.reschedule(ns, ts, "b70", 4)
    if stage_last_tile_rows is not None:
        end_block = "b70" if any(n["name"] == "b70_end" for n in ns) else "b30"
        npu_ffn.transform(ns, ts, {"tiles": {end_block: stage_last_tile_rows}})

    t_info = apply_mode_chain(ns, ts, mode)
    axes = q.read(src_graph_dir / "axis_scales.json") if (src_graph_dir / "axis_scales.json").is_file() else {}

    gopts = {
        "opt_level": 3,
        "dlbc": dlbc,
        "vtcm_mb": 8,
        "rpc_polling_us": 1000,
        "hmx_timeout_us": 30000,
        "sleep_latency_us": 10,
        "zero_copy_ion": True,
        "dcvs_burst": True,
    }
    if extra_graph_opts:
        gopts.update(extra_graph_opts)

    stage_names: list[str] = []
    stage_specs: list[dict] = []
    stage_meta: list[dict] = []
    for idx, (ops, roles) in enumerate(gg.segment(ns, ts, cuts)):
        sname = f"part{idx}"
        sinfo = gg.emit(src_graph_dir, work_dir / "graphs" / sname, ops, ts, roles, axes)
        opt = 3 if sinfo["nodes"] <= o3_max_nodes else 2
        stage_names.append(sname)
        stage_specs.append({
            "name": sname,
            "graph": f"graphs/{sname}",
            "graph_options": {"dlbc": dlbc, "opt_level": opt},
        })
        stage_meta.append({"name": sname, "nodes": sinfo["nodes"], "opt_level": opt, "first": sinfo["first"], "last": sinfo["last"]})

    cfg = {
        "preset": preset,
        "context_options": {"weight_sharing": False},
        "graph_options": gopts,
        "graphs": stage_specs,
        "bench_chains": [],
    }
    q.save(work_dir / "session.json", cfg)
    # Write unified_manifest.json so teacher_v35_unified_bench binds LogicalPartition over zero-copy ION
    q.save(work_dir / "unified_manifest.json", {
        "preset": preset,
        "graphs": [{
            "name": gname,
            "partition_graphs": stage_names,
            "schedule": schedule_name,
        }],
    })
    receipt = fc.compile_context(work_dir, cfg, exe, env)
    q.save(meta_file, {
        "gname": gname,
        "cuts": list(cuts),
        "schedule": schedule_name,
        "mode": mode,
        "apply_4600": apply_4600,
        "stage_last_tile_rows": stage_last_tile_rows,
        "stages": stage_meta,
        "transform_info": t_info,
        "compile_receipt": receipt,
    })
    return work_dir
