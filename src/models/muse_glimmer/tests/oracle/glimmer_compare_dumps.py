#!/usr/bin/env python3
"""Compare Muse Glimmer dumps written by glimmer_llama_dump (reference first).

  glimmer_compare_dumps.py logits REF.bin OURS.bin [BOUNDARY...]
  glimmer_compare_dumps.py tensors REF_TENSORS.bin OURS_TENSORS.bin [BOUNDARY...]

logits: KL(ref || ours) over the reference's top 64 plus one tail bucket,
top-1 agreement and mean |logit difference| at the reference's top 64, for all
positions and per position range. OURS must hold its logits at the reference's
ids (dumped with --ref REF.bin) unless both dumps have the same top-64 ids at
every position, as a dump compared with itself has. The ids are checked, not
only the flag: a dump made with another --ref is refused, and so are dumps of
different lengths. To compare two of our own dumps, make one the --ref of the
other.

tensors: per captured tensor and position range, relative RMS error
||ours - ref|| / ||ref||, maximum absolute difference and minimum cosine
similarity over positions.

Boundaries default to 512 2048 4096, so the ranges cross the 2,048-token
sliding window.
"""
import struct
import sys

import numpy as np


def load_logits(path):
    raw = open(path, "rb").read()
    if raw[:4] != b"GLOR":
        sys.exit(f"{path}: not a GLOR dump")
    version, n, top, flags = struct.unpack_from("<IIII", raw, 4)
    if version != 1:
        sys.exit(f"{path}: unsupported version {version}")
    rec = np.dtype(
        [("lse", "<f4"), ("ids", "<i4", top), ("logits", "<f4", top), ("at_ref", "<f4", top)]
    )
    data = np.frombuffer(raw, dtype=rec, count=n, offset=20)
    return data, bool(flags & 1)


def kl_top(ref, our):
    """Per-position KL over the reference top-k plus the tail bucket."""
    lr = ref["logits"].astype(np.float64) - ref["lse"][:, None]
    lo = our["at_ref"].astype(np.float64) - our["lse"][:, None]
    pr, po = np.exp(lr), np.exp(lo)
    tr = np.maximum(1.0 - pr.sum(axis=1), 1e-12)
    to = np.maximum(1.0 - po.sum(axis=1), 1e-12)
    return (pr * (lr - lo)).sum(axis=1) + tr * (np.log(tr) - np.log(to))


def check_at_ref(ref, our):
    """Why `our["at_ref"]` cannot be our logits at `ref["ids"]`, or None.

    Both dumpers copy at_ref and the dump's own top 64 from the same logits, so
    an id in both lists has bit-identical values, and an id outside our top 64
    cannot exceed our smallest one.
    """
    for pos in range(len(ref)):
        ids, at_ref = ref["ids"][pos], our["at_ref"][pos]
        order = np.argsort(our["ids"][pos])
        own = our["ids"][pos][order]
        slot = np.minimum(np.searchsorted(own, ids), len(own) - 1)
        shared = own[slot] == ids
        if not np.array_equal(at_ref[shared], our["logits"][pos][order][slot[shared]]):
            return f"position {pos} holds other values at the reference's ids"
        if not (at_ref[~shared] <= our["logits"][pos].min()).all():
            return f"position {pos} ranks an id outside its own top {len(own)} above it"
    return None


def ranges(n, bounds):
    edges = [0] + [b for b in bounds if 0 < b < n] + [n]
    return [("all", 0, n)] + [(f"[{a},{b})", a, b) for a, b in zip(edges, edges[1:])]


def compare_logits(ref_path, our_path, bounds):
    ref, _ = load_logits(ref_path)
    our, our_at_ref = load_logits(our_path)
    n = len(ref)
    if len(our) != n or our["ids"].shape != ref["ids"].shape:
        sys.exit(f"{our_path}: {our['ids'].shape} positions x top ids, but {ref_path} has {ref['ids'].shape}")
    if not our_at_ref and not np.array_equal(ref["ids"], our["ids"]):
        sys.exit(f"{our_path}: top-64 ids differ from the reference; dump it with --ref {ref_path}")
    if why := check_at_ref(ref, our):
        sys.exit(f"{our_path}: not dumped with --ref {ref_path}: {why}")
    ks = kl_top(ref, our)
    top1 = ref["ids"][:, 0] == our["ids"][:, 0]
    dlogit = np.abs(ref["logits"].astype(np.float64) - our["at_ref"]).mean(axis=1)
    for name, a, b in ranges(n, bounds):
        k = ks[a:b]
        w = int(np.argmax(k))
        print(
            f"{name:>14}: n={b - a:5d} meanKL={k.mean():.3e} maxKL={k[w]:.3e}@{a + w} "
            f"top1={top1[a:b].mean() * 100:.2f}% mean|dlogit|={dlogit[a:b].mean():.3e}"
        )


def load_tensors(path):
    raw = open(path, "rb").read()
    if raw[:4] != b"GLTN":
        sys.exit(f"{path}: not a GLTN dump")
    (version,) = struct.unpack_from("<I", raw, 4)
    if version != 1:
        sys.exit(f"{path}: unsupported version {version}")
    parts, off = {}, 8
    while off < len(raw):
        (name_len,) = struct.unpack_from("<I", raw, off)
        name = raw[off + 4 : off + 4 + name_len].decode()
        off += 4 + name_len
        pos0, rows, width = struct.unpack_from("<III", raw, off)
        off += 12
        block = np.frombuffer(raw, dtype="<f4", count=rows * width, offset=off)
        off += rows * width * 4
        parts.setdefault(name, []).append((pos0, block.reshape(rows, width)))
    return {name: np.concatenate([b for _, b in sorted(p, key=lambda x: x[0])]) for name, p in parts.items()}


def tensor_order(name):
    base, _, layer = name.rpartition("-")
    if base and layer.isdigit():
        return (1, int(layer), base)
    return (0 if name == "embd_norm" else 2, 0, name)


def compare_tensors(ref_path, our_path, bounds):
    ref, our = load_tensors(ref_path), load_tensors(our_path)
    if not set(ref) & set(our):
        sys.exit(f"{our_path}: no tensor in common with {ref_path}")
    for name in sorted(set(ref) & set(our), key=tensor_order):
        r, o = ref[name].astype(np.float64), our[name].astype(np.float64)
        n = len(r)
        if o.shape != r.shape:
            sys.exit(f"{our_path}: {name} is {o.shape}, but {ref_path} has {r.shape}")
        diff = o - r
        cos = (r * o).sum(axis=1) / np.maximum(np.linalg.norm(r, axis=1) * np.linalg.norm(o, axis=1), 1e-30)
        for rname, a, b in ranges(n, bounds):
            rel = np.linalg.norm(diff[a:b]) / max(np.linalg.norm(r[a:b]), 1e-30)
            print(
                f"{name:>12} {rname:>12}: n={b - a:5d} relRMS={rel:.3e} "
                f"max|d|={np.abs(diff[a:b]).max():.3e} minCos={cos[a:b].min():.6f}"
            )
    for name in sorted(set(ref) ^ set(our)):
        print(f"{name:>12}: only in {'reference' if name in ref else 'ours'}")


def main():
    if len(sys.argv) < 4 or sys.argv[1] not in ("logits", "tensors"):
        sys.exit(__doc__)
    bounds = [int(x) for x in sys.argv[4:]] or [512, 2048, 4096]
    (compare_logits if sys.argv[1] == "logits" else compare_tensors)(sys.argv[2], sys.argv[3], bounds)


if __name__ == "__main__":
    main()
