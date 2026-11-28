#!/usr/bin/env python3
"""
Fallback .root -> .itkbin converter for systems without CERN ROOT installed.
Produces a bit-for-bit identical .itkbin v1 file matching engine/itk_root_extractor.cpp.
Usage: python root_to_itkbin.py <input.root> <output.itkbin> [tree_name]
"""

import os
import struct
import sys
from pathlib import Path
from typing import List

import awkward as ak
import numpy as np
import uproot

ITK_BIN_MAGIC = b"ITKBIN01"
ITK_HEADER_STRUCT = struct.Struct("<8sIIIIII")
ITK_DEFAULT_COLS = 400
ITK_DEFAULT_ROWS = 384
ITK_FLAG_PLATEAU_COMPRESSED = 1


def convert_root_to_itkbin(root_path: Path, out_bin_path: Path, tree_name: str = "CalibrationTree") -> None:
    n_cols = ITK_DEFAULT_COLS
    n_rows = ITK_DEFAULT_ROWS
    total_pixels = n_cols * n_rows

    with uproot.open(root_path) as rf:
        if tree_name not in rf:
            raise KeyError(f"TTree '{tree_name}' not found in {root_path}")
        tree = rf[tree_name]
        branch_names = set(tree.keys())
        has_pix_id = "pixID" in branch_names
        read_branches = ["charges", "tots"] + (["pixID"] if has_pix_id else [])
        arr = tree.arrays(read_branches, library="ak")

    ak_charges = arr["charges"]
    ak_tots = arr["tots"]
    n_entries = len(ak_charges)

    pix_ids = ak.to_numpy(arr["pixID"]).astype(np.int64, copy=False) if has_pix_id else np.arange(n_entries, dtype=np.int64)
    counts = ak.to_numpy(ak.num(ak_charges)).astype(np.int64, copy=False)
    flat_c = ak.to_numpy(ak.flatten(ak_charges)).astype(np.float64, copy=False)
    flat_t = ak.to_numpy(ak.flatten(ak_tots)).astype(np.float64, copy=False)

    if flat_c.size == 0:
        raise ValueError(f"No charge entries found in '{tree_name}' of {root_path}")

    min_len = int(counts.min()) if counts.size > 0 else 0
    max_len = int(counts.max()) if counts.size > 0 else 0

    used_fast_uniform = False
    if min_len == max_len and min_len > 0 and flat_c.size == n_entries * min_len:
        L = min_len
        c2d = flat_c.reshape(n_entries, L)
        ref_charges = c2d[0]
        if np.all(np.abs(c2d - ref_charges) <= 1e-3):
            order = np.argsort(ref_charges)
            is_sorted = bool(np.all(order == np.arange(L)))
            unique_charges = np.ascontiguousarray(ref_charges[order] if not is_sorted else ref_charges, dtype="<f8")
            n_charges = L
            flags = 0

            t2d = flat_t.reshape(n_entries, L)
            if not is_sorted:
                t2d = t2d[:, order]

            sequential_pix = (
                n_entries == total_pixels
                and pix_ids.size == total_pixels
                and int(pix_ids[0]) == 0
                and int(pix_ids[-1]) == total_pixels - 1
                and bool(np.array_equal(pix_ids, np.arange(total_pixels, dtype=np.int64)))
            )

            if sequential_pix:
                tot_raw = np.ascontiguousarray(t2d.T, dtype="<f4")
            else:
                tot_raw = np.full((n_charges, total_pixels), np.nan, dtype="<f4")
                valid_p = (pix_ids >= 0) & (pix_ids < total_pixels)
                tot_raw[:, pix_ids[valid_p]] = t2d[valid_p].T.astype("<f4", copy=False)

            pos_mask = tot_raw > 0.0
            has_pos = pos_mask.any(axis=0)
            dead_mask = (~has_pos).astype(np.uint8)
            first_pos_k = pos_mask.argmax(axis=0)
            least_charge = np.where(has_pos, unique_charges[first_pos_k], np.nan).astype("<f4")

            tot_zoh = tot_raw.copy()
            if np.any(dead_mask):
                tot_zoh[:, dead_mask == 1] = 0.0
            if not sequential_pix and np.isnan(tot_zoh).any():
                last_tot = np.zeros(total_pixels, dtype="<f4")
                for k in range(n_charges):
                    rk = tot_raw[k]
                    valid = ~np.isnan(rk)
                    last_tot[valid] = rk[valid]
                    tot_zoh[k] = last_tot
                tot_zoh[:, dead_mask == 1] = 0.0
            used_fast_uniform = True

    if not used_fast_uniform:
        flat_c_q = np.rint(flat_c * 1000.0).astype(np.int64)
        uniq_q, first_idx, inv_idx = np.unique(flat_c_q, return_index=True, return_inverse=True)
        raw_uniq_c = flat_c[first_idx]

        merged_charges: List[float] = []
        remap = np.empty(len(uniq_q), dtype=np.int64)
        for idx_u, qval in enumerate(raw_uniq_c):
            if not merged_charges or abs(float(qval) - merged_charges[-1]) > 1e-3:
                merged_charges.append(float(qval))
            remap[idx_u] = len(merged_charges) - 1

        if len(merged_charges) != len(uniq_q):
            inv_idx = remap[inv_idx]

        unique_charges = np.ascontiguousarray(merged_charges, dtype="<f8")
        n_charges = len(merged_charges)
        flags = ITK_FLAG_PLATEAU_COMPRESSED if (min_len != n_charges or max_len != n_charges) else 0

        pix_for_elem = np.repeat(pix_ids, counts)
        tot_raw = np.full((n_charges, total_pixels), np.nan, dtype="<f4")
        if int(pix_ids.min()) >= 0 and int(pix_ids.max()) < total_pixels:
            tot_raw[inv_idx, pix_for_elem] = flat_t.astype("<f4", copy=False)
        else:
            valid_e = (pix_for_elem >= 0) & (pix_for_elem < total_pixels)
            tot_raw[inv_idx[valid_e], pix_for_elem[valid_e]] = flat_t[valid_e].astype("<f4", copy=False)

        pos_mask = tot_raw > 0.0
        has_pos = pos_mask.any(axis=0)
        dead_mask = (~has_pos).astype(np.uint8)
        first_pos_k = pos_mask.argmax(axis=0)
        least_charge = np.where(has_pos, unique_charges[first_pos_k], np.nan).astype("<f4")

        tot_zoh = np.empty((n_charges, total_pixels), dtype="<f4")
        last_tot = np.zeros(total_pixels, dtype="<f4")
        for k in range(n_charges):
            rk = tot_raw[k]
            valid = ~np.isnan(rk)
            last_tot[valid] = rk[valid]
            tot_zoh[k] = last_tot

        if np.any(dead_mask):
            tot_zoh[:, dead_mask == 1] = 0.0

    total_dead = int(dead_mask.sum())
    out_bin_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_bin_path.with_suffix(out_bin_path.suffix + ".tmp")
    hdr_bytes = ITK_HEADER_STRUCT.pack(ITK_BIN_MAGIC, n_cols, n_rows, n_charges, flags, total_dead, 0)
    try:
        with open(tmp_path, "wb") as f:
            f.write(hdr_bytes)
            unique_charges.tofile(f)
            tot_zoh.tofile(f)
            tot_raw.tofile(f)
            least_charge.tofile(f)
            dead_mask.tofile(f)
        os.replace(tmp_path, out_bin_path)
    except Exception:
        if tmp_path.exists():
            try:
                tmp_path.unlink()
            except OSError:
                pass
        raise


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.stderr.write("Usage: root_to_itkbin.py <input.root> <output.itkbin> [tree_name]\n")
        sys.exit(2)
    tree = sys.argv[3] if len(sys.argv) > 3 else "CalibrationTree"
    convert_root_to_itkbin(Path(sys.argv[1]), Path(sys.argv[2]), tree)
    print("OK")
