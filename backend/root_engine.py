"""
High-performance ATLAS ITkPixV2 (RD53C) ROOT ingestion, .itkbin binary caching,
native C++14 (-O3) analytics dispatch, NumPy fallback, and CERN ROOT macro export.

Domain invariants:
  - Pixel geometry: N_COLS = 400 (0..399), N_ROWS = 384 (0..383), TOTAL_PIXELS = 153,600.
  - Column-first ROOT ordering: col = pixID // 384, row = pixID % 384, pixID = col * 384 + row.
  - Strictly empirical statistics only (zero parametric curve fitting anywhere).
  - Little-endian .itkbin v1 format matching engine/itk_bin_format.h.
"""

from __future__ import annotations

import json
import math
import os
import shutil
import struct
import subprocess
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

import numpy as np

# Binary cache format constants (must match engine/itk_bin_format.h)
ITK_BIN_MAGIC = b"ITKBIN01"
ITK_HEADER_STRUCT = struct.Struct("<8sIIIIII")
ITK_HEADER_SIZE = 32
ITK_DEFAULT_COLS = 400
ITK_DEFAULT_ROWS = 384
ITK_DEFAULT_TOTAL_PIXELS = ITK_DEFAULT_COLS * ITK_DEFAULT_ROWS
ITK_FLAG_PLATEAU_COMPRESSED = 1

HIST_BINS = 160
HIST_MIN = 0.0
HIST_MAX = 16.0
HIST_WIDTH = 0.1
HIST_EDGES_NP = np.linspace(HIST_MIN, HIST_MAX, HIST_BINS + 1, dtype=np.float64)
HIST_EDGES_LIST = [round(i * HIST_WIDTH, 1) for i in range(HIST_BINS + 1)]

APP_ROOT_DIR = Path(__file__).resolve().parent.parent
ENGINE_DIR = APP_ROOT_DIR / "engine"
CACHE_DIR = APP_ROOT_DIR / ".itk_cache"


def _offset_charges() -> int:
    return ITK_HEADER_SIZE


def _offset_tot_zoh(n_charges: int) -> int:
    return ITK_HEADER_SIZE + n_charges * 8


def _cube_bytes(n_cols: int, n_rows: int, n_charges: int) -> int:
    return n_charges * n_cols * n_rows * 4


def _offset_tot_raw(n_cols: int, n_rows: int, n_charges: int) -> int:
    return _offset_tot_zoh(n_charges) + _cube_bytes(n_cols, n_rows, n_charges)


def _offset_least_charge(n_cols: int, n_rows: int, n_charges: int) -> int:
    return _offset_tot_raw(n_cols, n_rows, n_charges) + _cube_bytes(n_cols, n_rows, n_charges)


def _offset_dead_mask(n_cols: int, n_rows: int, n_charges: int) -> int:
    return _offset_least_charge(n_cols, n_rows, n_charges) + n_cols * n_rows * 4


def _total_file_size(n_cols: int, n_rows: int, n_charges: int) -> int:
    return _offset_dead_mask(n_cols, n_rows, n_charges) + n_cols * n_rows


def _find_executable(base_name: str) -> Optional[Path]:
    candidates = [
        ENGINE_DIR / f"{base_name}.exe",
        ENGINE_DIR / base_name,
    ]
    for cand in candidates:
        if cand.is_file():
            return cand
    return None


def _validate_itkbin(bin_path: Path) -> Optional[Tuple[int, int, int, int, int]]:
    """Validate an existing .itkbin file; return (n_cols, n_rows, n_charges, flags, total_dead) or None."""
    if not bin_path.is_file():
        return None
    try:
        actual_size = bin_path.stat().st_size
        if actual_size < ITK_HEADER_SIZE:
            return None
        with open(bin_path, "rb") as f:
            raw_hdr = f.read(ITK_HEADER_SIZE)
        if len(raw_hdr) != ITK_HEADER_SIZE:
            return None
        magic, n_cols, n_rows, n_charges, flags, total_dead, _reserved = ITK_HEADER_STRUCT.unpack(raw_hdr)
        if magic != ITK_BIN_MAGIC:
            return None
        if n_cols == 0 or n_rows == 0 or n_charges == 0:
            return None
        if actual_size != _total_file_size(n_cols, n_rows, n_charges):
            return None
        return (n_cols, n_rows, n_charges, flags, total_dead)
    except OSError:
        return None


def _clean_float(val: Any) -> Optional[float]:
    if val is None:
        return None
    f = float(val)
    return f if math.isfinite(f) else None


def _build_itkbin_cern_root_cpp(extractor_bin: Path, root_path: Path, out_bin_path: Path) -> bool:
    try:
        proc = subprocess.run(
            [str(extractor_bin), str(root_path), str(out_bin_path)],
            capture_output=True,
            text=True,
            check=False,
        )
        return proc.returncode == 0 and _validate_itkbin(out_bin_path) is not None
    except OSError:
        return False


def _build_itkbin_cern_root_macro(root_cli: str, root_path: Path, out_bin_path: Path) -> bool:
    macro_path = ENGINE_DIR / "extract_root_to_cache.C"
    if not macro_path.is_file():
        return False
    rp = str(root_path).replace("\\", "/")
    op = str(out_bin_path).replace("\\", "/")
    mp = str(macro_path).replace("\\", "/")
    expr = f'{mp}("{rp}","{op}")'
    try:
        proc = subprocess.run(
            [root_cli, "-l", "-b", "-q", expr],
            cwd=str(ENGINE_DIR),
            capture_output=True,
            text=True,
            check=False,
        )
        return proc.returncode == 0 and _validate_itkbin(out_bin_path) is not None
    except OSError:
        return False


def _build_itkbin_uproot(root_path: Path, out_bin_path: Path, tree_name: str = "CalibrationTree") -> None:
    """
    Ultra-fast vectorized uproot + NumPy builder producing a bit-for-bit identical
    .itkbin cache file matching the native CERN ROOT C++ extractor.
    """
    import awkward as ak
    import uproot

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

    if has_pix_id:
        pix_ids = ak.to_numpy(arr["pixID"]).astype(np.int64, copy=False)
    else:
        pix_ids = np.arange(n_entries, dtype=np.int64)

    counts = ak.to_numpy(ak.num(ak_charges)).astype(np.int64, copy=False)
    flat_c = ak.to_numpy(ak.flatten(ak_charges)).astype(np.float64, copy=False)
    flat_t = ak.to_numpy(ak.flatten(ak_tots)).astype(np.float64, copy=False)

    if flat_c.size == 0:
        raise ValueError(f"No charge entries found in '{tree_name}' of {root_path}")

    min_len = int(counts.min()) if counts.size > 0 else 0
    max_len = int(counts.max()) if counts.size > 0 else 0

    # Fast path for fixed-length uniform charge grid (e.g., Scc46)
    used_fast_uniform = False
    if min_len == max_len and min_len > 0 and flat_c.size == n_entries * min_len:
        L = min_len
        c2d = flat_c.reshape(n_entries, L)
        ref_charges = c2d[0]
        if np.all(np.abs(c2d - ref_charges) <= 1e-3):
            order = np.argsort(ref_charges)
            is_sorted = bool(np.all(order == np.arange(L)))
            unique_charges = np.ascontiguousarray(
                ref_charges[order] if not is_sorted else ref_charges, dtype="<f8"
            )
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
            # Guard against any NaN in non-dead pixels (should not happen in uniform path)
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
        # General vectorized path (handles plateau-compressed Scc7 and any arbitrary charge grid)
        flat_c_q = np.rint(flat_c * 1000.0).astype(np.int64)
        uniq_q, first_idx, inv_idx = np.unique(flat_c_q, return_index=True, return_inverse=True)
        raw_uniq_c = flat_c[first_idx]

        # Merge any adjacent unique charges within 1e-3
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
        if pix_for_elem.size != flat_t.size:
            # Handle rare case where charges/tots lengths differ per entry
            t_counts = ak.to_numpy(ak.num(ak_tots)).astype(np.int64, copy=False)
            min_counts = np.minimum(counts, t_counts)
            # Re-slice cleanly if mismatched
            c_trimmed = ak_charges[:, : int(min_counts.max())]
            t_trimmed = ak_tots[:, : int(min_counts.max())]
            flat_c = ak.to_numpy(ak.flatten(c_trimmed)).astype(np.float64, copy=False)
            flat_t = ak.to_numpy(ak.flatten(t_trimmed)).astype(np.float64, copy=False)
            pix_for_elem = np.repeat(pix_ids, min_counts)
            inv_idx = np.searchsorted(unique_charges, flat_c - 1e-3)
            inv_idx = np.clip(inv_idx, 0, n_charges - 1)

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

        # Exact ZOH reconstruction via L2-cache-resident 1D forward-fill across n_charges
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

    # Atomic write to .itkbin
    out_bin_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_bin_path.with_suffix(out_bin_path.suffix + ".tmp")
    hdr_bytes = ITK_HEADER_STRUCT.pack(
        ITK_BIN_MAGIC,
        n_cols,
        n_rows,
        n_charges,
        flags,
        total_dead,
        0,
    )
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


class ITKDataset:
    """
    Memory-mapped ATLAS ITkPixV2 calibration dataset backed by a .itkbin cache
    and accelerated by the compiled C++14 (-O3) itk_fast_stats kernel.
    """

    def __init__(
        self,
        root_path: Path,
        cache_path: Path,
        engine_used: str,
        cache_hit: bool,
        load_time_ms: float,
    ) -> None:
        self.root_path = Path(root_path).resolve()
        self.cache_path = Path(cache_path).resolve()
        self.engine_used = engine_used
        self.cache_hit = cache_hit
        self.load_time_ms = float(load_time_ms)
        self._fast_stats_bin = _find_executable("itk_fast_stats")

        validated = _validate_itkbin(self.cache_path)
        if validated is None:
            raise ValueError(f"Invalid or corrupted .itkbin cache: {self.cache_path}")

        self.n_cols, self.n_rows, self.n_charges, self.flags, self.total_dead_pixels = validated
        self.total_pixels = self.n_cols * self.n_rows
        self.is_plateau_compressed = bool(self.flags & ITK_FLAG_PLATEAU_COMPRESSED)

        # Zero-copy read-only memory map (single OS file handle)
        self._mm: Optional[np.memmap] = np.memmap(self.cache_path, dtype=np.uint8, mode="r")

        self.charges: np.ndarray = np.frombuffer(
            self._mm, dtype="<f8", count=self.n_charges, offset=_offset_charges()
        )
        self.tot_zoh: np.ndarray = np.frombuffer(
            self._mm,
            dtype="<f4",
            count=self.n_charges * self.total_pixels,
            offset=_offset_tot_zoh(self.n_charges),
        ).reshape((self.n_charges, self.n_cols, self.n_rows))
        self.tot_raw: np.ndarray = np.frombuffer(
            self._mm,
            dtype="<f4",
            count=self.n_charges * self.total_pixels,
            offset=_offset_tot_raw(self.n_cols, self.n_rows, self.n_charges),
        ).reshape((self.n_charges, self.n_cols, self.n_rows))
        self.least_charge: np.ndarray = np.frombuffer(
            self._mm,
            dtype="<f4",
            count=self.total_pixels,
            offset=_offset_least_charge(self.n_cols, self.n_rows, self.n_charges),
        ).reshape((self.n_cols, self.n_rows))
        self.dead_mask: np.ndarray = np.frombuffer(
            self._mm,
            dtype=np.uint8,
            count=self.total_pixels,
            offset=_offset_dead_mask(self.n_cols, self.n_rows, self.n_charges),
        ).reshape((self.n_cols, self.n_rows))

    def close(self) -> None:
        if self._mm is not None:
            mm_obj = getattr(self._mm, "_mmap", None)
            self._mm = None
            if mm_obj is not None:
                try:
                    mm_obj.close()
                except Exception:
                    pass

    def __enter__(self) -> "ITKDataset":
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def _validate_charge_idx(self, charge_idx: int) -> int:
        idx = int(charge_idx)
        if idx < 0 or idx >= self.n_charges:
            raise ValueError(f"charge_idx {idx} out of range [0, {self.n_charges - 1}]")
        return idx

    def _validate_mode(self, mode: str) -> str:
        m = str(mode).lower().strip()
        if m not in ("zoh", "raw"):
            raise ValueError(f"mode must be 'zoh' or 'raw', got {mode!r}")
        return m

    def _normalize_regions(self, regions: Sequence[Dict[str, Any]]) -> List[Dict[str, Any]]:
        if not regions:
            raise ValueError("regions list must contain at least one region")
        if len(regions) > 64:
            raise ValueError("At most 64 regions are supported per query")
        norm: List[Dict[str, Any]] = []
        for i, reg in enumerate(regions):
            c0 = int(reg["col_min"])
            c1 = int(reg["col_max"])
            r0 = int(reg["row_min"])
            r1 = int(reg["row_max"])
            if not (0 <= c0 <= c1 < self.n_cols and 0 <= r0 <= r1 < self.n_rows):
                raise ValueError(
                    f"Region {i} bounds out of range: col [{c0}, {c1}], row [{r0}, {r1}] "
                    f"(chip is {self.n_cols}x{self.n_rows})"
                )
            item: Dict[str, Any] = {
                "id": str(reg.get("id", f"region_{i}")),
                "name": str(reg.get("name", f"Region {i + 1}")),
                "col_min": c0,
                "col_max": c1,
                "row_min": r0,
                "row_max": r1,
            }
            if "color" in reg:
                item["color"] = reg["color"]
            norm.append(item)
        return norm

    def info(self) -> Dict[str, Any]:
        dead_cols, dead_rows = np.nonzero(self.dead_mask)
        sample_n = min(len(dead_cols), 5000)
        dead_sample = [
            {
                "pixID": int(dead_cols[i]) * self.n_rows + int(dead_rows[i]),
                "col": int(dead_cols[i]),
                "row": int(dead_rows[i]),
            }
            for i in range(sample_n)
        ]
        return {
            "filename": self.root_path.name,
            "path": str(self.root_path),
            "engine_used": self.engine_used,
            "cpp_accel": self._fast_stats_bin is not None,
            "n_cols": self.n_cols,
            "n_rows": self.n_rows,
            "total_pixels": self.total_pixels,
            "n_charges": self.n_charges,
            "charges": [float(q) for q in self.charges],
            "is_plateau_compressed": self.is_plateau_compressed,
            "total_dead_pixels": self.total_dead_pixels,
            "dead_pixels_sample": dead_sample,
            "load_time_ms": round(self.load_time_ms, 3),
            "cache_hit": self.cache_hit,
            "cache_path": str(self.cache_path),
        }

    def get_chip_map_bytes(self, charge_idx: int, mode: str = "zoh") -> bytes:
        idx = self._validate_charge_idx(charge_idx)
        m = self._validate_mode(mode)
        cube = self.tot_zoh if m == "zoh" else self.tot_raw
        arr = np.ascontiguousarray(cube[idx], dtype="<f4")
        return arr.tobytes()

    def get_least_charge_bytes(self) -> bytes:
        return np.ascontiguousarray(self.least_charge, dtype="<f4").tobytes()

    def get_dead_mask_bytes(self) -> bytes:
        return np.ascontiguousarray(self.dead_mask, dtype=np.uint8).tobytes()

    def _compute_regions_cpp(
        self,
        norm_regions: List[Dict[str, Any]],
        norm_charges: List[int],
        mode: str,
        include_zero: bool,
    ) -> Dict[str, Any]:
        assert self._fast_stats_bin is not None
        reg_str = ",".join(
            f"{r['col_min']}:{r['col_max']}:{r['row_min']}:{r['row_max']}" for r in norm_regions
        )
        cmd = [
            str(self._fast_stats_bin),
            "--bin",
            str(self.cache_path),
            "--mode",
            mode,
            "--include-zero",
            "1" if include_zero else "0",
            "--charges",
            ",".join(str(k) for k in norm_charges),
            "--regions",
            reg_str,
            "--out-json",
        ]
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        if proc.returncode != 0:
            raise RuntimeError(
                f"itk_fast_stats exited with code {proc.returncode}: {proc.stderr.strip()}"
            )
        return json.loads(proc.stdout)

    def _compute_regions_numpy(
        self,
        norm_regions: List[Dict[str, Any]],
        norm_charges: List[int],
        mode: str,
        include_zero: bool,
    ) -> Dict[str, Any]:
        t0 = time.perf_counter()
        cube = self.tot_zoh if mode == "zoh" else self.tot_raw
        req_set = set(norm_charges)

        out_regions: List[Dict[str, Any]] = []
        for reg in norm_regions:
            c0, c1 = reg["col_min"], reg["col_max"]
            r0, r1 = reg["row_min"], reg["row_max"]
            n_c = c1 - c0 + 1
            n_r = r1 - r0 + 1
            n_pix = n_c * n_r

            sub_dead = self.dead_mask[c0 : c1 + 1, r0 : r1 + 1]
            n_dead = int(sub_dead.sum())

            full_curve: List[Dict[str, Any]] = []
            at_charges_map: Dict[int, Dict[str, Any]] = {}

            for k in range(self.n_charges):
                sub = cube[k, c0 : c1 + 1, r0 : r1 + 1]
                nan_mask = np.isnan(sub)
                miss_cnt = int(nan_mask.sum())
                valid_not_nan = ~nan_mask
                active_mask = valid_not_nan & (sub > 0.0)
                active_cnt = int(active_mask.sum())
                zero_cnt = int((valid_not_nan & (sub == 0.0)).sum())
                hit_eff_pct = (100.0 * active_cnt / n_pix) if n_pix > 0 else 0.0

                sel_mask = valid_not_nan if include_zero else active_mask
                vals = sub[sel_mask].astype(np.float64, copy=False)

                if vals.size == 0:
                    mean_v = std_v = med_v = min_v = max_v = None
                else:
                    mean_v = float(vals.mean())
                    diff = vals - mean_v
                    std_v = float(np.sqrt(np.mean(diff * diff)))
                    med_v = float(np.median(vals))
                    min_v = float(vals.min())
                    max_v = float(vals.max())

                step = {
                    "charge_idx": k,
                    "charge": float(self.charges[k]),
                    "mean": mean_v,
                    "std": std_v,
                    "median": med_v,
                    "min": min_v,
                    "max": max_v,
                    "active_count": active_cnt,
                    "zero_count": zero_cnt,
                    "missing_count": miss_cnt,
                    "hit_eff_pct": hit_eff_pct,
                }
                full_curve.append(step)

                if k in req_set:
                    h_counts, _ = np.histogram(vals, bins=HIST_EDGES_NP)
                    h_total = int(h_counts.sum())
                    if h_total > 0:
                        h_density = (h_counts.astype(np.float64) / (h_total * HIST_WIDTH)).tolist()
                    else:
                        h_density = [0.0] * HIST_BINS

                    sub_f64 = np.where(sel_mask, sub.astype(np.float64), 0.0)
                    row_cnt = sel_mask.sum(axis=0)
                    row_sum = sub_f64.sum(axis=0)
                    row_means = [
                        (float(row_sum[ri] / row_cnt[ri]) if row_cnt[ri] > 0 else None)
                        for ri in range(n_r)
                    ]

                    col_cnt = sel_mask.sum(axis=1)
                    col_sum = sub_f64.sum(axis=1)
                    col_means = [
                        (float(col_sum[ci] / col_cnt[ci]) if col_cnt[ci] > 0 else None)
                        for ci in range(n_c)
                    ]

                    at_charges_map[k] = {
                        **step,
                        "hist_counts": [int(x) for x in h_counts.tolist()],
                        "hist_density": h_density,
                        "row_means": row_means,
                        "col_means": col_means,
                    }

            out_regions.append(
                {
                    "col_min": c0,
                    "col_max": c1,
                    "row_min": r0,
                    "row_max": r1,
                    "n_pixels": n_pix,
                    "n_dead_all_pulses": n_dead,
                    "full_curve": full_curve,
                    "at_charges": [at_charges_map[k] for k in norm_charges],
                }
            )

        timing_ms = (time.perf_counter() - t0) * 1000.0
        return {
            "mode": mode,
            "include_zero": include_zero,
            "n_cols": self.n_cols,
            "n_rows": self.n_rows,
            "n_charges": self.n_charges,
            "timing_ms": timing_ms,
            "charges": [float(q) for q in self.charges],
            "regions": out_regions,
        }

    def compare_regions(
        self,
        regions: Sequence[Dict[str, Any]],
        charge_indices: Sequence[int],
        mode: str = "zoh",
        include_zero: bool = False,
        _force_numpy: bool = False,
    ) -> Dict[str, Any]:
        t0 = time.perf_counter()
        m = self._validate_mode(mode)
        inc_z = bool(include_zero)
        norm_regions = self._normalize_regions(regions)
        norm_charges = [self._validate_charge_idx(k) for k in charge_indices]

        cpp_timing_ms: Optional[float] = None
        if self._fast_stats_bin is not None and not _force_numpy:
            raw_res = self._compute_regions_cpp(norm_regions, norm_charges, m, inc_z)
            computed_by = "cpp_o3"
            cpp_timing_ms = float(raw_res.get("timing_ms", 0.0))
        else:
            raw_res = self._compute_regions_numpy(norm_regions, norm_charges, m, inc_z)
            computed_by = "numpy"

        # Merge region metadata (id, name, optional color)
        enriched_regions: List[Dict[str, Any]] = []
        for meta, rdata in zip(norm_regions, raw_res["regions"]):
            merged = {
                "id": meta["id"],
                "name": meta["name"],
                **rdata,
            }
            if "color" in meta:
                merged["color"] = meta["color"]
            enriched_regions.append(merged)

        # Pairwise comparisons for every requested charge_idx and every ordered pair (i, j), i < j
        pairwise: Dict[str, List[Dict[str, Any]]] = {}
        for q_pos, k in enumerate(norm_charges):
            q_val = float(self.charges[k])
            pairs: List[Dict[str, Any]] = []
            for i in range(len(enriched_regions)):
                ra = enriched_regions[i]
                mean_a = _clean_float(ra["at_charges"][q_pos]["mean"])
                for j in range(i + 1, len(enriched_regions)):
                    rb = enriched_regions[j]
                    mean_b = _clean_float(rb["at_charges"][q_pos]["mean"])
                    if mean_a is not None and mean_b is not None:
                        delta = mean_b - mean_a
                        if mean_a != 0.0:
                            ratio = mean_b / mean_a
                            pct_offset = (ratio - 1.0) * 100.0
                        else:
                            ratio = None
                            pct_offset = None
                    else:
                        delta = None
                        ratio = None
                        pct_offset = None

                    pairs.append(
                        {
                            "charge_idx": k,
                            "charge": q_val,
                            "region_a_id": ra["id"],
                            "region_a_name": ra["name"],
                            "region_b_id": rb["id"],
                            "region_b_name": rb["name"],
                            "mean_a": mean_a,
                            "mean_b": mean_b,
                            "delta": delta,
                            "ratio": ratio,
                            "pct_offset": pct_offset,
                        }
                    )
            pairwise[str(k)] = pairs

        total_ms = (time.perf_counter() - t0) * 1000.0
        return {
            "mode": m,
            "include_zero": inc_z,
            "computed_by": computed_by,
            "timing_ms": round(total_ms, 3),
            "cpp_timing_ms": round(cpp_timing_ms, 3) if cpp_timing_ms is not None else None,
            "charges": [float(q) for q in self.charges],
            "charge_indices": norm_charges,
            "hist_edges": list(HIST_EDGES_LIST),
            "regions": enriched_regions,
            "pairwise": pairwise,
        }

    def get_chip_summary(
        self,
        charge_idx: int,
        mode: str = "zoh",
        include_zero: bool = False,
    ) -> Dict[str, Any]:
        idx = self._validate_charge_idx(charge_idx)
        res = self.compare_regions(
            regions=[
                {
                    "id": "whole_chip",
                    "name": "Whole Chip",
                    "col_min": 0,
                    "col_max": self.n_cols - 1,
                    "row_min": 0,
                    "row_max": self.n_rows - 1,
                }
            ],
            charge_indices=[idx],
            mode=mode,
            include_zero=include_zero,
        )
        reg = res["regions"][0]
        ac = reg["at_charges"][0]
        return {
            "charge_idx": idx,
            "charge": float(self.charges[idx]),
            "mode": res["mode"],
            "include_zero": res["include_zero"],
            "computed_by": res["computed_by"],
            "timing_ms": res["timing_ms"],
            "cpp_timing_ms": res["cpp_timing_ms"],
            "n_pixels": reg["n_pixels"],
            "n_dead_all_pulses": reg["n_dead_all_pulses"],
            "mean": ac["mean"],
            "std": ac["std"],
            "median": ac["median"],
            "min": ac["min"],
            "max": ac["max"],
            "active_count": ac["active_count"],
            "zero_count": ac["zero_count"],
            "missing_count": ac["missing_count"],
            "hit_eff_pct": ac["hit_eff_pct"],
            "row_means": ac["row_means"],
            "col_means": ac["col_means"],
            "hist_edges": res["hist_edges"],
            "hist_counts": ac["hist_counts"],
            "hist_density": ac["hist_density"],
            "full_curve": reg["full_curve"],
        }

    def inspect_pixels(
        self,
        pixels: Sequence[Dict[str, Any]],
        charge_indices: Sequence[int],
        regions: Sequence[Dict[str, Any]] = (),
        mode: str = "zoh",
        include_zero: bool = False,
    ) -> Dict[str, Any]:
        m = self._validate_mode(mode)
        inc_z = bool(include_zero)
        norm_charges = [self._validate_charge_idx(k) for k in charge_indices]

        # Parse & validate requested pixels
        parsed_pixels: List[Tuple[int, int, int]] = []
        for item in pixels:
            if "pixID" in item or "pix_id" in item:
                pid = int(item.get("pixID", item.get("pix_id")))
                if pid < 0 or pid >= self.total_pixels:
                    raise ValueError(f"pixID {pid} out of range [0, {self.total_pixels - 1}]")
                col = pid // self.n_rows
                row = pid % self.n_rows
            else:
                col = int(item["col"])
                row = int(item["row"])
                if not (0 <= col < self.n_cols and 0 <= row < self.n_rows):
                    raise ValueError(f"Pixel ({col}, {row}) out of range ({self.n_cols}x{self.n_rows})")
                pid = col * self.n_rows + row
            parsed_pixels.append((pid, col, row))

        # Compute whole-chip + all provided regions in one accelerated batch
        whole_chip_spec = {
            "id": "__whole_chip__",
            "name": "Whole Chip",
            "col_min": 0,
            "col_max": self.n_cols - 1,
            "row_min": 0,
            "row_max": self.n_rows - 1,
        }
        norm_user_regions = self._normalize_regions(regions) if regions else []
        batch = self.compare_regions(
            regions=[whole_chip_spec] + norm_user_regions,
            charge_indices=norm_charges,
            mode=m,
            include_zero=inc_z,
        )
        chip_reg = batch["regions"][0]
        user_regs_stats = batch["regions"][1:]

        out_pixels: List[Dict[str, Any]] = []
        for pid, col, row in parsed_pixels:
            is_dead = bool(self.dead_mask[col, row] != 0)
            lc = _clean_float(self.least_charge[col, row])
            curve_zoh = [float(x) for x in self.tot_zoh[:, col, row]]
            curve_raw = [_clean_float(x) for x in self.tot_raw[:, col, row]]

            at_charges_list: List[Dict[str, Any]] = []
            for q_pos, k in enumerate(norm_charges):
                tot_z = curve_zoh[k]
                tot_r = curve_raw[k]
                tot_val = tot_z if m == "zoh" else tot_r

                chip_ac = chip_reg["at_charges"][q_pos]
                chip_mean = _clean_float(chip_ac["mean"])
                chip_std = _clean_float(chip_ac["std"])

                if tot_val is not None and chip_mean is not None:
                    chip_delta = tot_val - chip_mean
                    chip_zscore = (chip_delta / chip_std) if (chip_std is not None and chip_std > 0.0) else None
                else:
                    chip_delta = None
                    chip_zscore = None

                reg_comparisons: List[Dict[str, Any]] = []
                for rstat in user_regs_stats:
                    in_reg = (
                        rstat["col_min"] <= col <= rstat["col_max"]
                        and rstat["row_min"] <= row <= rstat["row_max"]
                    )
                    rac = rstat["at_charges"][q_pos]
                    rmean = _clean_float(rac["mean"])
                    rstd = _clean_float(rac["std"])
                    if tot_val is not None and rmean is not None:
                        rdelta = tot_val - rmean
                        rzscore = (rdelta / rstd) if (rstd is not None and rstd > 0.0) else None
                    else:
                        rdelta = None
                        rzscore = None

                    reg_comparisons.append(
                        {
                            "region_id": rstat["id"],
                            "region_name": rstat["name"],
                            "in_region": in_reg,
                            "region_mean": rmean,
                            "region_std": rstd,
                            "delta": rdelta,
                            "zscore": rzscore,
                        }
                    )

                at_charges_list.append(
                    {
                        "charge_idx": k,
                        "charge": float(self.charges[k]),
                        "tot": tot_val,
                        "tot_zoh": tot_z,
                        "tot_raw": tot_r,
                        "chip_mean": chip_mean,
                        "chip_std": chip_std,
                        "chip_delta": chip_delta,
                        "chip_zscore": chip_zscore,
                        "regions": reg_comparisons,
                    }
                )

            out_pixels.append(
                {
                    "pixID": pid,
                    "col": col,
                    "row": row,
                    "is_dead_all_pulses": is_dead,
                    "least_charge": lc,
                    "full_curve_zoh": curve_zoh,
                    "full_curve_raw": curve_raw,
                    "at_charges": at_charges_list,
                }
            )

        return {
            "mode": m,
            "include_zero": inc_z,
            "computed_by": batch["computed_by"],
            "charges": [float(q) for q in self.charges],
            "charge_indices": norm_charges,
            "pixels": out_pixels,
        }

    def export_root_macro(
        self,
        charge_indices: Sequence[int],
        regions: Sequence[Dict[str, Any]],
        pixels: Sequence[Dict[str, Any]],
        mode: str = "zoh",
        include_zero: bool = False,
    ) -> str:
        """
        Generate a standalone, runnable CERN ROOT .C macro reproducing the 2D chip maps,
        region histograms, empirical mean ToT vs Charge curves, and individual pixel traces.
        Strictly empirical data only — zero parametric curve models.
        """
        m = self._validate_mode(mode)
        inc_z = bool(include_zero)
        norm_charges = [self._validate_charge_idx(k) for k in charge_indices] if charge_indices else [0]
        norm_regions = (
            self._normalize_regions(regions)
            if regions
            else [
                {
                    "id": "whole_chip",
                    "name": "Whole Chip",
                    "col_min": 0,
                    "col_max": self.n_cols - 1,
                    "row_min": 0,
                    "row_max": self.n_rows - 1,
                }
            ]
        )

        norm_pixels: List[Tuple[int, int, int]] = []
        for item in pixels:
            if "pixID" in item or "pix_id" in item:
                pid = int(item.get("pixID", item.get("pix_id")))
                col = pid // self.n_rows
                row = pid % self.n_rows
            else:
                col = int(item["col"])
                row = int(item["row"])
                pid = col * self.n_rows + row
            if 0 <= col < self.n_cols and 0 <= row < self.n_rows:
                norm_pixels.append((pid, col, row))

        escaped_root = str(self.root_path).replace("\\", "/")
        use_zoh_literal = "true" if m == "zoh" else "false"
        inc_z_literal = "true" if inc_z else "false"

        charge_idx_init = ", ".join(str(k) for k in norm_charges)
        region_lines = []
        for r in norm_regions:
            safe_name = r["name"].replace('"', "'")
            region_lines.append(
                f'        {{"{safe_name}", {r["col_min"]}, {r["col_max"]}, {r["row_min"]}, {r["row_max"]}}}'
            )
        regions_block = ",\n".join(region_lines)

        pixel_lines = [f"        {{{pid}, {col}, {row}}}" for pid, col, row in norm_pixels]
        pixels_block = ",\n".join(pixel_lines)

        macro = f'''/*
 * Exported CERN ROOT Macro — ATLAS ITkPixV2 (RD53C) Empirical Calibration Analysis
 * Source ROOT file : {escaped_root}
 * Evaluation mode  : {m} (include_zero = {inc_z_literal})
 *
 * Strictly empirical statistics, histograms, profiles, and pixel traces.
 * Run with:
 *   root -l -b -q itk_exported_analysis.C
 */

#include <TCanvas.h>
#include <TFile.h>
#include <TGraph.h>
#include <TGraphErrors.h>
#include <TH1F.h>
#include <TH2F.h>
#include <TLegend.h>
#include <TMultiGraph.h>
#include <TStyle.h>
#include <TTree.h>
#include <TTreeReader.h>
#include <TTreeReaderValue.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

struct ITKRegionDef {{
    std::string name;
    int col_min;
    int col_max;
    int row_min;
    int row_max;
}};

struct ITKPixelDef {{
    int pixID;
    int col;
    int row;
}};

void itk_exported_analysis(const char* rootPath = "{escaped_root}",
                           const char* outRootPath = "itk_exported_results.root") {{
    gStyle->SetOptStat(0);
    gStyle->SetPalette(kViridis);

    const int N_COLS = {self.n_cols};
    const int N_ROWS = {self.n_rows};
    const int TOTAL_PIXELS = N_COLS * N_ROWS;
    const bool USE_ZOH = {use_zoh_literal};
    const bool INCLUDE_ZERO = {inc_z_literal};
    const double CHARGE_TOL = 1e-3;

    const std::vector<int> reqCharges = {{{charge_idx_init}}};
    const std::vector<ITKRegionDef> regions = {{
{regions_block}
    }};
    const std::vector<ITKPixelDef> targetPixels = {{
{pixels_block}
    }};

    std::unique_ptr<TFile> inFile(TFile::Open(rootPath, "READ"));
    if (!inFile || inFile->IsZombie()) {{
        std::cerr << "ERROR: Cannot open " << rootPath << std::endl;
        return;
    }}
    TTree* tree = dynamic_cast<TTree*>(inFile->Get("CalibrationTree"));
    if (!tree) {{
        std::cerr << "ERROR: CalibrationTree not found." << std::endl;
        return;
    }}
    const bool hasPixID = (tree->GetBranch("pixID") != nullptr);

    // Pass 1: Discover all unique sorted charge steps
    std::map<long long, double> qmap;
    {{
        TTreeReader reader(tree);
        TTreeReaderValue<std::vector<double>> chargesVal(reader, "charges");
        while (reader.Next()) {{
            for (double q : *chargesVal) {{
                if (!std::isfinite(q)) continue;
                long long key = static_cast<long long>(std::llround(q * 1000.0));
                if (qmap.find(key) == qmap.end()) qmap[key] = q;
            }}
        }}
    }}
    std::vector<double> uniqueCharges;
    for (const auto& kv : qmap) {{
        if (uniqueCharges.empty() || std::fabs(kv.second - uniqueCharges.back()) > CHARGE_TOL) {{
            uniqueCharges.push_back(kv.second);
        }}
    }}
    const int nCharges = static_cast<int>(uniqueCharges.size());
    const float qnan = std::numeric_limits<float>::quiet_NaN();

    // Charge-major cube [k * TOTAL_PIXELS + pixID]
    std::vector<float> totCube(static_cast<size_t>(nCharges) * TOTAL_PIXELS, USE_ZOH ? 0.0f : qnan);

    // Pass 2: Extract ZOH or Raw ToT cube
    {{
        TTreeReader reader(tree);
        TTreeReaderValue<std::vector<double>> chargesVal(reader, "charges");
        TTreeReaderValue<std::vector<double>> totsVal(reader, "tots");
        std::unique_ptr<TTreeReaderValue<Int_t>> pixVal;
        if (hasPixID) pixVal.reset(new TTreeReaderValue<Int_t>(reader, "pixID"));

        int entryIdx = 0;
        while (reader.Next()) {{
            int pid = hasPixID ? static_cast<int>(**pixVal) : entryIdx;
            ++entryIdx;
            if (pid < 0 || pid >= TOTAL_PIXELS) continue;

            const auto& cvec = *chargesVal;
            const auto& tvec = *totsVal;
            const size_t len = std::min(cvec.size(), tvec.size());
            if (len == 0) continue;

            bool hasPos = false;
            for (size_t i = 0; i < len; ++i) {{
                if (tvec[i] > 0.0) {{ hasPos = true; break; }}
            }}

            if (USE_ZOH) {{
                if (!hasPos) continue;  // Dead across all pulses -> stays 0.0f
                size_t ptr = 0;
                float lastTot = 0.0f;
                for (int k = 0; k < nCharges; ++k) {{
                    while (ptr < len && cvec[ptr] < uniqueCharges[k] - CHARGE_TOL) {{
                        lastTot = static_cast<float>(tvec[ptr]);
                        ++ptr;
                    }}
                    if (ptr < len && std::fabs(cvec[ptr] - uniqueCharges[k]) <= CHARGE_TOL) {{
                        lastTot = static_cast<float>(tvec[ptr]);
                        ++ptr;
                    }}
                    totCube[static_cast<size_t>(k) * TOTAL_PIXELS + pid] = lastTot;
                }}
            }} else {{
                for (size_t i = 0; i < len; ++i) {{
                    auto it = std::lower_bound(uniqueCharges.begin(), uniqueCharges.end(), cvec[i] - CHARGE_TOL);
                    if (it != uniqueCharges.end() && std::fabs(*it - cvec[i]) <= CHARGE_TOL) {{
                        int k = static_cast<int>(it - uniqueCharges.begin());
                        totCube[static_cast<size_t>(k) * TOTAL_PIXELS + pid] = static_cast<float>(tvec[i]);
                    }}
                }}
            }}
        }}
    }}

    std::unique_ptr<TFile> outFile(TFile::Open(outRootPath, "RECREATE"));
    const int colors[8] = {{kBlue + 1, kRed + 1, kGreen + 2, kMagenta + 1, kOrange + 7, kCyan + 2, kViolet + 1, kBlack}};

    // 1) 2D Chip Maps and Region 1D Histograms at requested charges
    for (int k : reqCharges) {{
        if (k < 0 || k >= nCharges) continue;
        const double qVal = uniqueCharges[k];
        TH2F* h2 = new TH2F(
            Form("h2_chip_q%d", k),
            Form("ATLAS ITkPixV2 ToT Map (%s, Q = %.0f e^{{-}});Column;Row;ToT", USE_ZOH ? "ZOH" : "Raw", qVal),
            N_COLS, -0.5, N_COLS - 0.5, N_ROWS, -0.5, N_ROWS - 0.5);

        for (int col = 0; col < N_COLS; ++col) {{
            for (int row = 0; row < N_ROWS; ++row) {{
                float v = totCube[static_cast<size_t>(k) * TOTAL_PIXELS + col * N_ROWS + row];
                if (!std::isnan(v)) h2->SetBinContent(col + 1, row + 1, v);
            }}
        }}
        h2->Write();

        TCanvas* cMap = new TCanvas(Form("c_map_q%d", k), Form("Chip Map Q=%.0f", qVal), 1000, 820);
        cMap->SetRightMargin(0.14);
        h2->Draw("COLZ");
        cMap->SaveAs(Form("itk_map_q%d.png", k));

        TCanvas* cHist = new TCanvas(Form("c_hist_q%d", k), Form("Region Histograms Q=%.0f", qVal), 1000, 650);
        TLegend* leg = new TLegend(0.62, 0.65, 0.89, 0.88);
        double maxY = 0.0;
        std::vector<TH1F*> hists;

        for (size_t ri = 0; ri < regions.size(); ++ri) {{
            const auto& reg = regions[ri];
            TH1F* h1 = new TH1F(
                Form("h1_reg%zu_q%d", ri, k),
                Form("Region ToT Distribution (%s, Q = %.0f e^{{-}});ToT;Probability Density", USE_ZOH ? "ZOH" : "Raw", qVal),
                160, 0.0, 16.0);
            double sum = 0.0;
            std::vector<double> vals;
            for (int col = reg.col_min; col <= reg.col_max; ++col) {{
                for (int row = reg.row_min; row <= reg.row_max; ++row) {{
                    float v = totCube[static_cast<size_t>(k) * TOTAL_PIXELS + col * N_ROWS + row];
                    if (!std::isnan(v) && (INCLUDE_ZERO || v > 0.0f)) {{
                        h1->Fill(v);
                        sum += v;
                        vals.push_back(v);
                    }}
                }}
            }}
            double mean = vals.empty() ? 0.0 : sum / vals.size();
            double sq = 0.0;
            for (double x : vals) sq += (x - mean) * (x - mean);
            double stddev = vals.empty() ? 0.0 : std::sqrt(sq / vals.size());
            std::cout << "[Q=" << qVal << " e-] Region '" << reg.name
                      << "' N=" << vals.size() << " Mean=" << mean << " Std=" << stddev << std::endl;

            if (h1->Integral("width") > 0.0) h1->Scale(1.0 / h1->Integral("width"));
            h1->SetLineColor(colors[ri % 8]);
            h1->SetLineWidth(2);
            if (h1->GetMaximum() > maxY) maxY = h1->GetMaximum();
            h1->Write();
            hists.push_back(h1);
            leg->AddEntry(h1, Form("%s (mean=%.3f, std=%.3f)", reg.name.c_str(), mean, stddev), "l");
        }}

        for (size_t ri = 0; ri < hists.size(); ++ri) {{
            hists[ri]->SetMaximum(maxY * 1.15 + 1e-6);
            hists[ri]->Draw(ri == 0 ? "HIST" : "HIST SAME");
        }}
        leg->Draw();
        cHist->SaveAs(Form("itk_region_hist_q%d.png", k));
    }}

    // 2) Empirical Mean ToT vs Charge curves per region
    TCanvas* cCurves = new TCanvas("c_region_curves", "Empirical Mean ToT vs Charge", 1000, 650);
    TMultiGraph* mg = new TMultiGraph();
    mg->SetTitle(Form("Empirical Mean ToT vs Charge (%s);Injected Charge [e^{{-}}];Mean ToT", USE_ZOH ? "ZOH" : "Raw"));
    TLegend* legC = new TLegend(0.14, 0.65, 0.48, 0.88);

    for (size_t ri = 0; ri < regions.size(); ++ri) {{
        const auto& reg = regions[ri];
        TGraphErrors* gr = new TGraphErrors();
        gr->SetName(Form("gr_region_%zu", ri));
        int pt = 0;
        for (int k = 0; k < nCharges; ++k) {{
            double sum = 0.0;
            std::vector<double> vals;
            for (int col = reg.col_min; col <= reg.col_max; ++col) {{
                for (int row = reg.row_min; row <= reg.row_max; ++row) {{
                    float v = totCube[static_cast<size_t>(k) * TOTAL_PIXELS + col * N_ROWS + row];
                    if (!std::isnan(v) && (INCLUDE_ZERO || v > 0.0f)) {{
                        sum += v;
                        vals.push_back(v);
                    }}
                }}
            }}
            if (!vals.empty()) {{
                double mean = sum / vals.size();
                double sq = 0.0;
                for (double x : vals) sq += (x - mean) * (x - mean);
                double stddev = std::sqrt(sq / vals.size());
                gr->SetPoint(pt, uniqueCharges[k], mean);
                gr->SetPointError(pt, 0.0, stddev);
                ++pt;
            }}
        }}
        gr->SetLineColor(colors[ri % 8]);
        gr->SetMarkerColor(colors[ri % 8]);
        gr->SetMarkerStyle(20);
        gr->SetLineWidth(2);
        gr->Write();
        mg->Add(gr, "LP");
        legC->AddEntry(gr, reg.name.c_str(), "lp");
    }}
    mg->Draw("A");
    legC->Draw();
    cCurves->SaveAs("itk_region_curves.png");

    // 3) Individual Pixel Empirical ToT vs Charge Traces
    if (!targetPixels.empty()) {{
        TCanvas* cPix = new TCanvas("c_pixel_curves", "Individual Pixel ToT Curves", 1000, 650);
        TMultiGraph* mgP = new TMultiGraph();
        mgP->SetTitle(Form("Individual Pixel ToT vs Charge (%s);Injected Charge [e^{{-}}];ToT", USE_ZOH ? "ZOH" : "Raw"));
        TLegend* legP = new TLegend(0.14, 0.65, 0.45, 0.88);

        for (size_t pi = 0; pi < targetPixels.size(); ++pi) {{
            const auto& px = targetPixels[pi];
            TGraph* gp = new TGraph();
            gp->SetName(Form("gr_pixel_%d", px.pixID));
            int pt = 0;
            for (int k = 0; k < nCharges; ++k) {{
                float v = totCube[static_cast<size_t>(k) * TOTAL_PIXELS + px.pixID];
                if (!std::isnan(v)) {{
                    gp->SetPoint(pt, uniqueCharges[k], v);
                    ++pt;
                }}
            }}
            gp->SetLineColor(colors[pi % 8]);
            gp->SetMarkerColor(colors[pi % 8]);
            gp->SetMarkerStyle(21);
            gp->SetLineWidth(2);
            gp->Write();
            mgP->Add(gp, "LP");
            legP->AddEntry(gp, Form("pixID %d (C%d, R%d)", px.pixID, px.col, px.row), "lp");
        }}
        mgP->Draw("A");
        legP->Draw();
        cPix->SaveAs("itk_pixel_curves.png");
    }}

    outFile->Close();
    std::cout << "[itk_exported_analysis] Done. Saved results to " << outRootPath << std::endl;
}}
'''
        return macro


def load_root_file(root_path: str | Path, force_rebuild: bool = False) -> ITKDataset:
    """
    Load an ATLAS ITkPixV2 calibration ROOT file into an ITKDataset.

    Auto-detects native CERN ROOT (compiled itk_root_extractor or root CLI macro),
    falling back to vectorized uproot + NumPy to build the .itkbin cache.
    Subsequent loads hit the .itkbin cache in < 0.05s via zero-copy np.memmap.
    """
    t0 = time.perf_counter()
    rp = Path(root_path).resolve()
    if not rp.is_file():
        raise FileNotFoundError(f"ROOT file not found: {rp}")

    st = rp.stat()
    CACHE_DIR.mkdir(parents=True, exist_ok=True)
    cache_name = f"{rp.stem}_{st.st_size}_{int(st.st_mtime)}.itkbin"
    cache_path = CACHE_DIR / cache_name

    cache_hit = False
    engine_used = "itkbin_memmap"

    if not force_rebuild and _validate_itkbin(cache_path) is not None:
        cache_hit = True
    else:
        built = False
        extractor_bin = _find_executable("itk_root_extractor")
        if extractor_bin is not None:
            if _build_itkbin_cern_root_cpp(extractor_bin, rp, cache_path):
                engine_used = "cern_root_cpp"
                built = True

        if not built:
            root_cli = shutil.which("root")
            if root_cli is not None:
                if _build_itkbin_cern_root_macro(root_cli, rp, cache_path):
                    engine_used = "cern_root_macro"
                    built = True

        if not built:
            _build_itkbin_uproot(rp, cache_path)
            engine_used = "uproot_numpy"

    load_time_ms = (time.perf_counter() - t0) * 1000.0
    return ITKDataset(
        root_path=rp,
        cache_path=cache_path,
        engine_used=engine_used,
        cache_hit=cache_hit,
        load_time_ms=load_time_ms,
    )
