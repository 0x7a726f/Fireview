"""
Independent ATLAS ITkPixV2 (RD53C) Mathematical & Numerical Verification Suite
for the 100% Native C++17 Desktop Application (`ITK_Masterboard.exe` / `ITK_VerifyCLI.exe`).

Computes ground truth COMPLETELY INDEPENDENTLY from raw CERN ROOT files using
`uproot` + `awkward` + `numpy` (zero code shared with `ITK App`), and verifies
EVERY metric, binary map, pixel report, and export produced by the compiled
native C++17 core (`build/ITK_VerifyCLI.exe`, linked directly to `src/itk_core.cpp`).

Run with:
    E:\\Code\\ATLAS Pixel\\.venv\\Scripts\\python.exe "E:\\Code\\ATLAS Pixel\\ITK App\\tests\\verify_math.py"
"""

from __future__ import annotations

import csv
import io
import json
import math
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

import awkward as ak
import numpy as np
import uproot

# ---------------------------------------------------------------------------
# Paths & constants
# ---------------------------------------------------------------------------

TESTS_DIR = Path(__file__).resolve().parent
APP_DIR = TESTS_DIR.parent
WORKSPACE_DIR = APP_DIR.parent

SCC7_ROOT = WORKSPACE_DIR / "pixel_calib_scc7_7tot_6000e_1500Th.root"
SCC46_ROOT = WORKSPACE_DIR / "pixel_calib_scc46_7tot_6000e_1500Th.root"
VERIFY_CLI_EXE = APP_DIR / "build" / "ITK_VerifyCLI.exe"

GT_N_COLS = 400
GT_N_ROWS = 384
GT_TOTAL_PIXELS = GT_N_COLS * GT_N_ROWS
GT_HIST_BINS = 160
GT_HIST_EDGES = np.linspace(0.0, 16.0, GT_HIST_BINS + 1, dtype=np.float64)
GT_HIST_WIDTH = 0.1

ABS_TOL = 1e-4
REL_TOL = 1e-5


# ---------------------------------------------------------------------------
# Completely Independent Ground Truth Engine (uproot + awkward + numpy ONLY)
# ---------------------------------------------------------------------------

class IndependentGroundTruth:
    """
    Loads a raw ATLAS ITkPixV2 CalibrationTree directly via `uproot` and computes
    independent ground truth arrays (Raw, ZOH, least_charge, dead_mask) and
    strictly empirical statistics without sharing a single line of code with ITK App.
    """

    def __init__(self, root_path: Path) -> None:
        self.root_path = Path(root_path).resolve()
        if not self.root_path.is_file():
            raise FileNotFoundError(f"Missing ROOT file: {self.root_path}")

        with uproot.open(self.root_path) as rf:
            tree = rf["CalibrationTree"]
            arr = tree.arrays(["pixID", "charges", "tots"], library="ak")

        pix_ids = ak.to_numpy(arr["pixID"]).astype(np.int64)
        ak_charges = arr["charges"]
        ak_tots = arr["tots"]
        counts = ak.to_numpy(ak.num(ak_charges)).astype(np.int64)

        self.n_entries = int(len(pix_ids))
        self.min_vec_len = int(counts.min())
        self.max_vec_len = int(counts.max())

        flat_c = ak.to_numpy(ak.flatten(ak_charges)).astype(np.float64)
        flat_t = ak.to_numpy(ak.flatten(ak_tots)).astype(np.float64)

        # Unique sorted charge steps (1e-3 e- quantization)
        q_keys = np.rint(flat_c * 1000.0).astype(np.int64)
        _, first_pos, inv = np.unique(q_keys, return_index=True, return_inverse=True)
        unique_c = flat_c[first_pos]
        assert np.all(np.diff(unique_c) > 1e-3), "Unexpected near-duplicate charge steps"

        self.charges: np.ndarray = unique_c.astype(np.float64)
        self.n_charges: int = len(self.charges)
        self.n_cols: int = GT_N_COLS
        self.n_rows: int = GT_N_ROWS
        self.total_pixels: int = GT_TOTAL_PIXELS
        self.is_plateau_compressed: bool = (
            self.min_vec_len != self.n_charges or self.max_vec_len != self.n_charges
        )

        # Exact RD53C column-first coordinate mapping: col = pixID // 384, row = pixID % 384
        pix_for_elem = np.repeat(pix_ids, counts)
        cols_for_elem = pix_for_elem // self.n_rows
        rows_for_elem = pix_for_elem % self.n_rows
        assert np.array_equal(cols_for_elem * self.n_rows + rows_for_elem, pix_for_elem)

        # Raw 3D cube (n_charges, 400, 384), NaN where plateau-omitted
        tot_raw = np.full((self.n_charges, self.n_cols, self.n_rows), np.nan, dtype=np.float64)
        tot_raw[inv, cols_for_elem, rows_for_elem] = flat_t
        self.tot_raw_f64: np.ndarray = tot_raw
        self.tot_raw_f32: np.ndarray = tot_raw.astype("<f4")

        # Dead mask: 1 iff pixel never exhibits ToT > 0 at any charge step
        pos_mask = tot_raw > 0.0
        has_pos = pos_mask.any(axis=0)  # shape (400, 384)
        self.dead_mask: np.ndarray = (~has_pos).astype(np.uint8)
        self.total_dead_pixels: int = int(self.dead_mask.sum())

        # Sorted list of (pixID, col, row) for all permanently dead pixels
        dead_cols, dead_rows = np.nonzero(self.dead_mask)
        self.dead_pixels: List[Tuple[int, int, int]] = sorted(
            (int(c) * self.n_rows + int(r), int(c), int(r))
            for c, r in zip(dead_cols.tolist(), dead_rows.tolist())
        )

        # Least charge with ToT > 0 (NaN for permanently dead pixels)
        first_pos_k = pos_mask.argmax(axis=0)
        self.least_charge_f32: np.ndarray = np.where(
            has_pos, self.charges[first_pos_k], np.nan
        ).astype("<f4")

        # Independent Zero-Order Hold (ZOH) plateau reconstruction across charge steps
        tot_zoh = np.zeros((self.n_charges, self.n_cols, self.n_rows), dtype=np.float64)
        last_val = np.zeros((self.n_cols, self.n_rows), dtype=np.float64)
        for k in range(self.n_charges):
            sl = tot_raw[k]
            present = ~np.isnan(sl)
            last_val[present] = sl[present]
            tot_zoh[k] = last_val
        tot_zoh[:, self.dead_mask == 1] = 0.0
        self.tot_zoh_f64: np.ndarray = tot_zoh
        self.tot_zoh_f32: np.ndarray = tot_zoh.astype("<f4")

    def charge_index(self, q_target: float) -> int:
        matches = np.where(np.abs(self.charges - q_target) <= 1e-3)[0]
        assert len(matches) == 1, f"Charge {q_target} not uniquely found in {self.charges}"
        return int(matches[0])

    def _cube(self, mode: str) -> np.ndarray:
        if mode == "zoh":
            return self.tot_zoh_f64
        if mode == "raw":
            return self.tot_raw_f64
        raise ValueError(f"Unknown mode: {mode}")

    def _cube_f32(self, mode: str) -> np.ndarray:
        if mode == "zoh":
            return self.tot_zoh_f32
        if mode == "raw":
            return self.tot_raw_f32
        raise ValueError(f"Unknown mode: {mode}")

    def step_stats(
        self,
        col_min: int,
        col_max: int,
        row_min: int,
        row_max: int,
        charge_idx: int,
        mode: str,
        include_zero: bool,
    ) -> Dict[str, Any]:
        sub = self._cube(mode)[charge_idx, col_min : col_max + 1, row_min : row_max + 1]
        n_pix = (col_max - col_min + 1) * (row_max - row_min + 1)
        nan_mask = np.isnan(sub)
        missing_count = int(nan_mask.sum())
        valid_not_nan = ~nan_mask
        active_mask = valid_not_nan & (sub > 0.0)
        active_count = int(active_mask.sum())
        zero_count = int((valid_not_nan & (sub == 0.0)).sum())
        hit_eff_pct = 100.0 * active_count / n_pix if n_pix > 0 else 0.0

        sel = valid_not_nan if include_zero else active_mask
        vals = sub[sel]
        if vals.size == 0:
            has_value = False
            mean_v = std_v = med_v = min_v = max_v = None
        else:
            has_value = True
            mean_v = float(np.mean(vals))
            std_v = float(np.std(vals, ddof=0))
            med_v = float(np.median(vals))
            min_v = float(np.min(vals))
            max_v = float(np.max(vals))

        return {
            "charge_idx": charge_idx,
            "charge": float(self.charges[charge_idx]),
            "has_value": has_value,
            "mean": mean_v,
            "std": std_v,
            "median": med_v,
            "min": min_v,
            "max": max_v,
            "active_count": active_count,
            "zero_count": zero_count,
            "missing_count": missing_count,
            "hit_eff_pct": hit_eff_pct,
        }

    def detailed_stats(
        self,
        col_min: int,
        col_max: int,
        row_min: int,
        row_max: int,
        charge_idx: int,
        mode: str,
        include_zero: bool,
    ) -> Dict[str, Any]:
        summary = self.step_stats(col_min, col_max, row_min, row_max, charge_idx, mode, include_zero)
        sub = self._cube(mode)[charge_idx, col_min : col_max + 1, row_min : row_max + 1]
        n_c = col_max - col_min + 1
        n_r = row_max - row_min + 1
        sel = (~np.isnan(sub)) if include_zero else ((~np.isnan(sub)) & (sub > 0.0))
        vals = sub[sel]

        h_counts, _ = np.histogram(vals, bins=GT_HIST_EDGES)
        h_total = int(h_counts.sum())
        if h_total > 0:
            h_density = (h_counts.astype(np.float64) / (h_total * GT_HIST_WIDTH)).tolist()
        else:
            h_density = [0.0] * GT_HIST_BINS

        row_means: List[Optional[float]] = []
        for ri in range(n_r):
            r_sel = sel[:, ri]
            row_means.append(float(np.mean(sub[r_sel, ri])) if np.any(r_sel) else None)

        col_means: List[Optional[float]] = []
        for ci in range(n_c):
            c_sel = sel[ci, :]
            col_means.append(float(np.mean(sub[ci, c_sel])) if np.any(c_sel) else None)

        summary["hist_counts"] = [int(x) for x in h_counts.tolist()]
        summary["hist_density"] = h_density
        summary["row_means"] = row_means
        summary["col_means"] = col_means
        return summary

    def region_stats(
        self,
        region: Dict[str, Any],
        charge_indices: Sequence[int],
        mode: str,
        include_zero: bool,
    ) -> Dict[str, Any]:
        c0, c1 = int(region["col_min"]), int(region["col_max"])
        r0, r1 = int(region["row_min"]), int(region["row_max"])
        n_pix = (c1 - c0 + 1) * (r1 - r0 + 1)
        n_dead = int(self.dead_mask[c0 : c1 + 1, r0 : r1 + 1].sum())

        full_curve = [
            self.step_stats(c0, c1, r0, r1, k, mode, include_zero)
            for k in range(self.n_charges)
        ]
        at_charges = [
            self.detailed_stats(c0, c1, r0, r1, k, mode, include_zero)
            for k in charge_indices
        ]
        return {
            "name": region["name"],
            "col_min": c0,
            "col_max": c1,
            "row_min": r0,
            "row_max": r1,
            "n_pixels": n_pix,
            "n_dead_all_pulses": n_dead,
            "full_curve": full_curve,
            "at_charges": at_charges,
        }

    def compare_regions(
        self,
        regions: Sequence[Dict[str, Any]],
        charge_indices: Sequence[int],
        mode: str,
        include_zero: bool,
    ) -> Dict[str, Any]:
        reg_results = [
            self.region_stats(reg, charge_indices, mode, include_zero)
            for reg in regions
        ]
        pairwise: List[Dict[str, Any]] = []
        for q_pos, k in enumerate(charge_indices):
            for i in range(len(reg_results)):
                sa = reg_results[i]["at_charges"][q_pos]
                for j in range(i + 1, len(reg_results)):
                    sb = reg_results[j]["at_charges"][q_pos]
                    if sa["has_value"] and sb["has_value"]:
                        valid = True
                        ma = sa["mean"]
                        mb = sb["mean"]
                        delta = mb - ma
                        if ma != 0.0:
                            ratio_valid = True
                            ratio = mb / ma
                            pct_offset = (ratio - 1.0) * 100.0
                        else:
                            ratio_valid = False
                            ratio = None
                            pct_offset = None
                    else:
                        valid = False
                        ma = mb = delta = None
                        ratio_valid = False
                        ratio = pct_offset = None
                    pairwise.append(
                        {
                            "charge_idx": k,
                            "charge": float(self.charges[k]),
                            "idx_a": i,
                            "idx_b": j,
                            "name_a": reg_results[i]["name"],
                            "name_b": reg_results[j]["name"],
                            "valid": valid,
                            "mean_a": ma,
                            "mean_b": mb,
                            "delta": delta,
                            "ratio_valid": ratio_valid,
                            "ratio": ratio,
                            "pct_offset": pct_offset,
                        }
                    )
        return {"regions": reg_results, "pairwise": pairwise}

    def inspect_pixels(
        self,
        pixels: Sequence[Tuple[int, int]],
        charge_indices: Sequence[int],
        regions: Sequence[Dict[str, Any]],
        mode: str,
        include_zero: bool,
    ) -> List[Dict[str, Any]]:
        chip_stats = [
            self.step_stats(0, self.n_cols - 1, 0, self.n_rows - 1, k, mode, include_zero)
            for k in charge_indices
        ]
        reg_stats = [
            [
                self.step_stats(
                    int(r["col_min"]),
                    int(r["col_max"]),
                    int(r["row_min"]),
                    int(r["row_max"]),
                    k,
                    mode,
                    include_zero,
                )
                for r in regions
            ]
            for k in charge_indices
        ]

        def vs_target(name: str, st: Dict[str, Any], has_tot: bool, tot_val: Optional[float]) -> Dict[str, Any]:
            has_target = st["has_value"]
            t_mean = st["mean"] if has_target else None
            t_std = st["std"] if has_target else None
            if has_tot and has_target:
                has_delta = True
                delta = float(tot_val) - float(t_mean)
                if t_std is not None and t_std > 0.0:
                    has_z = True
                    zscore = delta / float(t_std)
                else:
                    has_z = False
                    zscore = None
            else:
                has_delta = False
                delta = None
                has_z = False
                zscore = None
            return {
                "target_name": name,
                "has_target": has_target,
                "target_mean": t_mean,
                "target_std": t_std,
                "has_delta": has_delta,
                "delta": delta,
                "has_zscore": has_z,
                "zscore": zscore,
            }

        reports: List[Dict[str, Any]] = []
        for col, row in pixels:
            pid = col * self.n_rows + row
            is_dead = bool(self.dead_mask[col, row] != 0)
            lc = float(self.least_charge_f32[col, row])
            has_lc = math.isfinite(lc)
            curve_zoh = [
                None if not math.isfinite(float(v)) else float(v)
                for v in self.tot_zoh_f32[:, col, row]
            ]
            curve_raw = [
                None if not math.isfinite(float(v)) else float(v)
                for v in self.tot_raw_f32[:, col, row]
            ]

            at_charges: List[Dict[str, Any]] = []
            for qi, k in enumerate(charge_indices):
                val = curve_zoh[k] if mode == "zoh" else curve_raw[k]
                has_tot = val is not None
                at_charges.append(
                    {
                        "charge_idx": k,
                        "charge": float(self.charges[k]),
                        "has_tot": has_tot,
                        "tot": val,
                        "vs_chip": vs_target("Whole Chip", chip_stats[qi], has_tot, val),
                        "vs_regions": [
                            vs_target(regions[ri]["name"], reg_stats[qi][ri], has_tot, val)
                            for ri in range(len(regions))
                        ],
                    }
                )

            reports.append(
                {
                    "pix_id": pid,
                    "col": col,
                    "row": row,
                    "is_dead_all_pulses": is_dead,
                    "has_least_charge": has_lc,
                    "least_charge": lc if has_lc else None,
                    "curve_zoh": curve_zoh,
                    "curve_raw": curve_raw,
                    "at_charges": at_charges,
                }
            )
        return reports


# ---------------------------------------------------------------------------
# Compiled Native C++17 CLI Invoker (`build/ITK_VerifyCLI.exe`)
# ---------------------------------------------------------------------------

def run_verify_cli(
    root_path: Path,
    mode: str = "zoh",
    include_zero: bool = False,
    charge_indices: Sequence[int] = (16,),
    regions: Sequence[Dict[str, Any]] = (),
    pixels: Sequence[Tuple[int, int]] = (),
    dump_maps: Sequence[Tuple[int, Path]] = (),
    dump_least: Optional[Path] = None,
    dump_dead: Optional[Path] = None,
    export_macro: Optional[Path] = None,
    export_csv: Optional[Path] = None,
    force_rebuild: bool = False,
) -> Dict[str, Any]:
    if not VERIFY_CLI_EXE.is_file():
        raise FileNotFoundError(f"Compiled native C++17 CLI not found: {VERIFY_CLI_EXE}")

    cmd: List[str] = [
        str(VERIFY_CLI_EXE),
        "--file",
        str(root_path),
        "--mode",
        mode,
        "--include-zero",
        "1" if include_zero else "0",
        "--charges",
        ",".join(str(int(k)) for k in charge_indices),
    ]
    if regions:
        reg_spec = ",".join(
            f"{r['name']}:{int(r['col_min'])}:{int(r['col_max'])}:{int(r['row_min'])}:{int(r['row_max'])}"
            for r in regions
        )
        cmd.extend(["--regions", reg_spec])
    if pixels:
        pix_spec = ",".join(f"{int(c)}:{int(r)}" for c, r in pixels)
        cmd.extend(["--pixels", pix_spec])
    for idx, out_path in dump_maps:
        cmd.extend(["--dump-map", f"{int(idx)}:{out_path}"])
    if dump_least is not None:
        cmd.extend(["--dump-least", str(dump_least)])
    if dump_dead is not None:
        cmd.extend(["--dump-dead", str(dump_dead)])
    if export_macro is not None:
        cmd.extend(["--export-macro", str(export_macro)])
    if export_csv is not None:
        cmd.extend(["--export-csv", str(export_csv)])
    if force_rebuild:
        cmd.append("--force-rebuild")

    proc = subprocess.run(cmd, capture_output=True, text=True, check=False, timeout=120)
    if proc.returncode != 0:
        raise RuntimeError(
            f"ITK_VerifyCLI.exe failed (exit={proc.returncode})\n"
            f"CMD: {' '.join(cmd)}\nSTDERR:\n{proc.stderr}"
        )
    return json.loads(proc.stdout)


# ---------------------------------------------------------------------------
# Numerical Error & Check Counter Tracker
# ---------------------------------------------------------------------------

class ErrorTracker:
    def __init__(self) -> None:
        self.max_abs_err: float = 0.0
        self.max_abs_label: str = ""
        self.csv_max_abs_err: float = 0.0
        self.csv_max_abs_label: str = ""
        self.float_checks: int = 0
        self.exact_checks: int = 0

    @property
    def total_checks(self) -> int:
        return self.float_checks + self.exact_checks

    def check_float(
        self,
        actual: Optional[float],
        expected: Optional[float],
        label: str,
        abs_tol: float = ABS_TOL,
        rel_tol: float = REL_TOL,
        track_max: bool = True,
        is_csv: bool = False,
    ) -> None:
        if expected is None:
            if actual is not None:
                raise AssertionError(f"[{label}] Expected None, got {actual!r}")
            self.exact_checks += 1
            return
        if actual is None:
            raise AssertionError(f"[{label}] Expected {expected!r}, got None")
        diff = abs(float(actual) - float(expected))
        tol = max(abs_tol, rel_tol * abs(float(expected)))
        if diff > tol:
            raise AssertionError(
                f"[{label}] Numerical mismatch: actual={actual:.12g}, "
                f"expected={expected:.12g}, abs_diff={diff:.3e} > tol={tol:.3e}"
            )
        if track_max:
            if is_csv:
                if diff > self.csv_max_abs_err:
                    self.csv_max_abs_err = diff
                    self.csv_max_abs_label = label
            else:
                if diff > self.max_abs_err:
                    self.max_abs_err = diff
                    self.max_abs_label = label
        self.float_checks += 1

    def check_exact(self, actual: Any, expected: Any, label: str) -> None:
        if actual != expected:
            raise AssertionError(f"[{label}] Exact mismatch: actual={actual!r} != expected={expected!r}")
        self.exact_checks += 1


# ---------------------------------------------------------------------------
# Shared Comparison Helpers
# ---------------------------------------------------------------------------

def compare_step_stats(
    tracker: ErrorTracker,
    actual: Dict[str, Any],
    expected: Dict[str, Any],
    prefix: str,
) -> None:
    tracker.check_exact(actual["charge_idx"], expected["charge_idx"], f"{prefix}.charge_idx")
    tracker.check_float(actual["charge"], expected["charge"], f"{prefix}.charge")
    tracker.check_exact(actual["has_value"], expected["has_value"], f"{prefix}.has_value")
    tracker.check_exact(actual["active_count"], expected["active_count"], f"{prefix}.active_count")
    tracker.check_exact(actual["zero_count"], expected["zero_count"], f"{prefix}.zero_count")
    tracker.check_exact(actual["missing_count"], expected["missing_count"], f"{prefix}.missing_count")
    tracker.check_float(actual["hit_eff_pct"], expected["hit_eff_pct"], f"{prefix}.hit_eff_pct")
    for field in ("mean", "std", "median", "min", "max"):
        tracker.check_float(actual[field], expected[field], f"{prefix}.{field}")


def compare_detailed_stats(
    tracker: ErrorTracker,
    actual: Dict[str, Any],
    expected: Dict[str, Any],
    prefix: str,
) -> None:
    compare_step_stats(tracker, actual, expected, prefix)

    # Exact 160-bin integer histogram equality
    tracker.check_exact(len(actual["hist_counts"]), GT_HIST_BINS, f"{prefix}.hist_counts.len")
    tracker.check_exact(actual["hist_counts"], expected["hist_counts"], f"{prefix}.hist_counts")

    # Density check + normalization integral (sum * 0.1 == 1.0 when non-empty)
    tracker.check_exact(len(actual["hist_density"]), GT_HIST_BINS, f"{prefix}.hist_density.len")
    h_total = sum(expected["hist_counts"])
    for bi in range(GT_HIST_BINS):
        tracker.check_float(
            actual["hist_density"][bi],
            expected["hist_density"][bi],
            f"{prefix}.hist_density[{bi}]",
        )
    dens_integral = float(sum(actual["hist_density"]) * GT_HIST_WIDTH)
    expected_integral = 1.0 if h_total > 0 else 0.0
    tracker.check_float(dens_integral, expected_integral, f"{prefix}.hist_density_integral")

    # Row & column profiles
    tracker.check_exact(len(actual["row_means"]), len(expected["row_means"]), f"{prefix}.row_means.len")
    for ri, (av, ev) in enumerate(zip(actual["row_means"], expected["row_means"])):
        tracker.check_float(av, ev, f"{prefix}.row_means[{ri}]")

    tracker.check_exact(len(actual["col_means"]), len(expected["col_means"]), f"{prefix}.col_means.len")
    for ci, (av, ev) in enumerate(zip(actual["col_means"], expected["col_means"])):
        tracker.check_float(av, ev, f"{prefix}.col_means[{ci}]")


def compare_pairwise(
    tracker: ErrorTracker,
    actual_list: Sequence[Dict[str, Any]],
    expected_list: Sequence[Dict[str, Any]],
    prefix: str,
) -> None:
    tracker.check_exact(len(actual_list), len(expected_list), f"{prefix}.len")
    for i, (ap, ep) in enumerate(zip(actual_list, expected_list)):
        lbl = f"{prefix}[{i}]({ep['name_a']}_vs_{ep['name_b']}@idx{ep['charge_idx']})"
        tracker.check_exact(ap["charge_idx"], ep["charge_idx"], f"{lbl}.charge_idx")
        tracker.check_float(ap["charge"], ep["charge"], f"{lbl}.charge")
        tracker.check_exact(ap["idx_a"], ep["idx_a"], f"{lbl}.idx_a")
        tracker.check_exact(ap["idx_b"], ep["idx_b"], f"{lbl}.idx_b")
        tracker.check_exact(ap["name_a"], ep["name_a"], f"{lbl}.name_a")
        tracker.check_exact(ap["name_b"], ep["name_b"], f"{lbl}.name_b")
        tracker.check_exact(ap["valid"], ep["valid"], f"{lbl}.valid")
        tracker.check_float(ap["mean_a"], ep["mean_a"], f"{lbl}.mean_a")
        tracker.check_float(ap["mean_b"], ep["mean_b"], f"{lbl}.mean_b")
        tracker.check_float(ap["delta"], ep["delta"], f"{lbl}.delta")
        tracker.check_exact(ap["ratio_valid"], ep["ratio_valid"], f"{lbl}.ratio_valid")
        tracker.check_float(ap["ratio"], ep["ratio"], f"{lbl}.ratio")
        tracker.check_float(ap["pct_offset"], ep["pct_offset"], f"{lbl}.pct_offset")


def compare_pixel_vs_target(
    tracker: ErrorTracker,
    actual: Dict[str, Any],
    expected: Dict[str, Any],
    prefix: str,
) -> None:
    tracker.check_exact(actual["target_name"], expected["target_name"], f"{prefix}.target_name")
    tracker.check_exact(actual["has_target"], expected["has_target"], f"{prefix}.has_target")
    tracker.check_float(actual["target_mean"], expected["target_mean"], f"{prefix}.target_mean")
    tracker.check_float(actual["target_std"], expected["target_std"], f"{prefix}.target_std")
    tracker.check_exact(actual["has_delta"], expected["has_delta"], f"{prefix}.has_delta")
    tracker.check_float(actual["delta"], expected["delta"], f"{prefix}.delta")
    tracker.check_exact(actual["has_zscore"], expected["has_zscore"], f"{prefix}.has_zscore")
    tracker.check_float(actual["zscore"], expected["zscore"], f"{prefix}.zscore")


def compare_pixel_reports(
    tracker: ErrorTracker,
    actual_list: Sequence[Dict[str, Any]],
    expected_list: Sequence[Dict[str, Any]],
    prefix: str,
) -> None:
    tracker.check_exact(len(actual_list), len(expected_list), f"{prefix}.len")
    for ap, ep in zip(actual_list, expected_list):
        plbl = f"{prefix}.pix({ep['col']},{ep['row']})"
        tracker.check_exact(ap["pix_id"], ep["pix_id"], f"{plbl}.pix_id")
        tracker.check_exact(ap["col"], ep["col"], f"{plbl}.col")
        tracker.check_exact(ap["row"], ep["row"], f"{plbl}.row")
        tracker.check_exact(ap["col"] * GT_N_ROWS + ap["row"], ap["pix_id"], f"{plbl}.coord_roundtrip")
        tracker.check_exact(ap["is_dead_all_pulses"], ep["is_dead_all_pulses"], f"{plbl}.is_dead")
        tracker.check_exact(ap["has_least_charge"], ep["has_least_charge"], f"{plbl}.has_least_charge")
        tracker.check_float(ap["least_charge"], ep["least_charge"], f"{plbl}.least_charge")

        tracker.check_exact(len(ap["curve_zoh"]), len(ep["curve_zoh"]), f"{plbl}.curve_zoh.len")
        for k, (av, ev) in enumerate(zip(ap["curve_zoh"], ep["curve_zoh"])):
            tracker.check_float(av, ev, f"{plbl}.curve_zoh[{k}]")

        tracker.check_exact(len(ap["curve_raw"]), len(ep["curve_raw"]), f"{plbl}.curve_raw.len")
        for k, (av, ev) in enumerate(zip(ap["curve_raw"], ep["curve_raw"])):
            tracker.check_float(av, ev, f"{plbl}.curve_raw[{k}]")

        tracker.check_exact(len(ap["at_charges"]), len(ep["at_charges"]), f"{plbl}.at_charges.len")
        for aq, eq in zip(ap["at_charges"], ep["at_charges"]):
            qlbl = f"{plbl}@idx{eq['charge_idx']}"
            tracker.check_exact(aq["charge_idx"], eq["charge_idx"], f"{qlbl}.charge_idx")
            tracker.check_float(aq["charge"], eq["charge"], f"{qlbl}.charge")
            tracker.check_exact(aq["has_tot"], eq["has_tot"], f"{qlbl}.has_tot")
            tracker.check_float(aq["tot"], eq["tot"], f"{qlbl}.tot")
            compare_pixel_vs_target(tracker, aq["vs_chip"], eq["vs_chip"], f"{qlbl}.vs_chip")
            tracker.check_exact(
                len(aq["vs_regions"]), len(eq["vs_regions"]), f"{qlbl}.vs_regions.len"
            )
            for ri, (ar, er) in enumerate(zip(aq["vs_regions"], eq["vs_regions"])):
                compare_pixel_vs_target(tracker, ar, er, f"{qlbl}.vs_regions[{ri}]")


def assert_float32_bit_exact(
    tracker: ErrorTracker,
    actual_bytes: bytes,
    expected_f32: np.ndarray,
    label: str,
) -> None:
    expected_bytes_len = expected_f32.size * 4
    tracker.check_exact(len(actual_bytes), expected_bytes_len, f"{label}.byte_len")
    actual = np.frombuffer(actual_bytes, dtype="<f4").reshape(expected_f32.shape)
    exp = np.ascontiguousarray(expected_f32, dtype="<f4")

    nan_actual = np.isnan(actual)
    nan_exp = np.isnan(exp)
    if not np.array_equal(nan_actual, nan_exp):
        n_diff = int(np.sum(nan_actual != nan_exp))
        raise AssertionError(f"[{label}] NaN mask mismatch on {n_diff} pixels")
    tracker.exact_checks += 1

    fin = ~nan_exp
    a_bits = actual[fin].view(np.uint32)
    e_bits = exp[fin].view(np.uint32)
    # Normalize -0.0f to +0.0f before bit comparison (both represent exact 0.0)
    a_bits = np.where(a_bits == np.uint32(0x80000000), np.uint32(0), a_bits)
    e_bits = np.where(e_bits == np.uint32(0x80000000), np.uint32(0), e_bits)
    if not np.array_equal(a_bits, e_bits):
        bad = np.nonzero(a_bits != e_bits)[0]
        first = int(bad[0])
        raise AssertionError(
            f"[{label}] Float32 bit mismatch on {len(bad)} finite pixels; "
            f"first finite idx={first}: actual={actual[fin][first]!r} (0x{int(a_bits[first]):08x}) "
            f"vs expected={exp[fin][first]!r} (0x{int(e_bits[first]):08x})"
        )
    tracker.exact_checks += int(expected_f32.size)


# ---------------------------------------------------------------------------
# Verification Test Suite
# ---------------------------------------------------------------------------

SCC7_REGIONS: List[Dict[str, Any]] = [
    {"name": "WholeChip", "col_min": 0, "col_max": 399, "row_min": 0, "row_max": 383},
    {"name": "Cols0_249", "col_min": 0, "col_max": 249, "row_min": 0, "row_max": 383},
    {"name": "Cols250_399", "col_min": 250, "col_max": 399, "row_min": 0, "row_max": 383},
    {"name": "CustomBox", "col_min": 100, "col_max": 150, "row_min": 50, "row_max": 120},
    {"name": "Even2Pix", "col_min": 0, "col_max": 1, "row_min": 0, "row_max": 0},
    {"name": "SingleActive", "col_min": 0, "col_max": 0, "row_min": 0, "row_max": 0},
    {"name": "SingleDead", "col_min": 5, "col_max": 5, "row_min": 139, "row_max": 139},
]

SCC46_REGIONS: List[Dict[str, Any]] = [
    {"name": "WholeChip", "col_min": 0, "col_max": 399, "row_min": 0, "row_max": 383},
    {"name": "Zone1_R0_129", "col_min": 0, "col_max": 399, "row_min": 0, "row_max": 129},
    {"name": "Zone2_R130_179", "col_min": 0, "col_max": 399, "row_min": 130, "row_max": 179},
    {"name": "Zone3_R180_330", "col_min": 0, "col_max": 399, "row_min": 180, "row_max": 330},
    {"name": "Zone4_R331_383", "col_min": 0, "col_max": 399, "row_min": 331, "row_max": 383},
]


class TestNativeITKCoreVerification(unittest.TestCase):
    gt_scc7: IndependentGroundTruth
    gt_scc46: IndependentGroundTruth
    tracker: ErrorTracker
    audit_files_scanned: int = 0
    audit_fit_hits: int = 0

    @classmethod
    def setUpClass(cls) -> None:
        cls.tracker = ErrorTracker()
        cls.gt_scc7 = IndependentGroundTruth(SCC7_ROOT)
        cls.gt_scc46 = IndependentGroundTruth(SCC46_ROOT)

    # ------------------------------------------------------------------
    # 1. Scc7 Geometry, Plateau Compression & Exact 15 Dead Pixels
    # ------------------------------------------------------------------
    def test_01_scc7_geometry_and_dead_pixels(self) -> None:
        gt = self.gt_scc7
        t = self.tracker

        res = run_verify_cli(SCC7_ROOT, mode="zoh", include_zero=False, charge_indices=[16])
        info = res["info"]

        t.check_exact(gt.n_cols, 400, "gt_scc7.n_cols")
        t.check_exact(gt.n_rows, 384, "gt_scc7.n_rows")
        t.check_exact(gt.total_pixels, 153600, "gt_scc7.total_pixels")
        t.check_exact(gt.n_charges, 51, "gt_scc7.n_charges")
        t.check_exact(gt.min_vec_len, 1, "gt_scc7.min_vec_len")
        t.check_exact(gt.max_vec_len, 51, "gt_scc7.max_vec_len")
        t.check_exact(gt.is_plateau_compressed, True, "gt_scc7.is_plateau_compressed")
        t.check_exact(gt.total_dead_pixels, 15, "gt_scc7.total_dead_pixels")

        t.check_exact(info["n_cols"], 400, "cli_scc7.n_cols")
        t.check_exact(info["n_rows"], 384, "cli_scc7.n_rows")
        t.check_exact(info["total_pixels"], 153600, "cli_scc7.total_pixels")
        t.check_exact(info["n_charges"], 51, "cli_scc7.n_charges")
        t.check_exact(info["is_plateau_compressed"], True, "cli_scc7.is_plateau_compressed")
        t.check_exact(info["total_dead_pixels"], 15, "cli_scc7.total_dead_pixels")

        t.check_exact(len(info["charges"]), gt.n_charges, "cli_scc7.charges.len")
        for k, (ac, ec) in enumerate(zip(info["charges"], gt.charges.tolist())):
            t.check_float(ac, ec, f"cli_scc7.charges[{k}]")

        cli_dead = [tuple(int(x) for x in item) for item in info["dead_pixels"]]
        t.check_exact(len(cli_dead), 15, "cli_scc7.dead_pixels.len")
        t.check_exact(cli_dead, gt.dead_pixels, "cli_scc7.dead_pixels.exact_coords")
        for pid, col, row in cli_dead:
            t.check_exact(pid // 384, col, f"cli_scc7.dead[{pid}].col")
            t.check_exact(pid % 384, row, f"cli_scc7.dead[{pid}].row")
            t.check_exact(col * 384 + row, pid, f"cli_scc7.dead[{pid}].roundtrip")
        t.check_exact((2059, 5, 139) in cli_dead, True, "cli_scc7.dead_contains_5_139")

    # ------------------------------------------------------------------
    # 2. Scc7 Literature Benchmarks @ 6,000 e- (idx=16)
    # ------------------------------------------------------------------
    def test_02_scc7_literature_benchmarks_6000e(self) -> None:
        gt = self.gt_scc7
        t = self.tracker
        idx_6000 = gt.charge_index(6000.0)
        t.check_exact(idx_6000, 16, "scc7.idx_6000")

        bench_regions = SCC7_REGIONS[:3]  # WholeChip, Cols0_249, Cols250_399

        # Raw mode @ 6,000 e-
        raw_res = run_verify_cli(
            SCC7_ROOT,
            mode="raw",
            include_zero=False,
            charge_indices=[idx_6000],
            regions=bench_regions,
        )
        raw_chip = raw_res["chip_summaries"][0]
        raw_regs = {r["name"]: r["at_charges"][0] for r in raw_res["compare_regions"]["regions"]}

        t.check_exact(raw_chip["active_count"], 135357, "scc7_raw_6000.active_count")
        t.check_float(raw_chip["mean"], 6.69472, "scc7_raw_6000.battaglia_mean", abs_tol=1e-4, track_max=False)
        t.check_float(raw_regs["WholeChip"]["mean"], 6.69472, "scc7_raw_6000.whole_mean", abs_tol=1e-4, track_max=False)
        t.check_float(raw_regs["Cols0_249"]["mean"], 6.483530, "scc7_raw_6000.cols0_249_mean", abs_tol=1e-5, track_max=False)
        t.check_float(raw_regs["Cols250_399"]["mean"], 7.025723, "scc7_raw_6000.cols250_399_mean", abs_tol=1e-5, track_max=False)

        # Exact against independent GT
        compare_detailed_stats(
            t, raw_chip, gt.detailed_stats(0, 399, 0, 383, idx_6000, "raw", False), "scc7_raw_6000.chip"
        )
        compare_detailed_stats(
            t, raw_regs["Cols0_249"], gt.detailed_stats(0, 249, 0, 383, idx_6000, "raw", False), "scc7_raw_6000.c0_249"
        )
        compare_detailed_stats(
            t, raw_regs["Cols250_399"], gt.detailed_stats(250, 399, 0, 383, idx_6000, "raw", False), "scc7_raw_6000.c250_399"
        )

        # ZOH mode @ 6,000 e-
        zoh_res = run_verify_cli(
            SCC7_ROOT,
            mode="zoh",
            include_zero=False,
            charge_indices=[idx_6000],
            regions=bench_regions,
        )
        zoh_chip = zoh_res["chip_summaries"][0]
        t.check_exact(zoh_chip["active_count"], 153585, "scc7_zoh_6000.active_count")
        t.check_exact(zoh_chip["zero_count"], 15, "scc7_zoh_6000.zero_count")
        t.check_exact(zoh_chip["missing_count"], 0, "scc7_zoh_6000.missing_count")
        t.check_float(zoh_chip["hit_eff_pct"], 99.990234375, "scc7_zoh_6000.hit_eff_pct", abs_tol=1e-4, track_max=False)
        t.check_float(zoh_chip["mean"], 6.575733, "scc7_zoh_6000.mean_7th8th", abs_tol=1e-5, track_max=False)
        compare_detailed_stats(
            t, zoh_chip, gt.detailed_stats(0, 399, 0, 383, idx_6000, "zoh", False), "scc7_zoh_6000.chip"
        )

    # ------------------------------------------------------------------
    # 3. Scc7: 7 Diverse Regions x 4 (mode, include_zero) x 4 Charges + 51-step full_curve
    # ------------------------------------------------------------------
    def test_03_scc7_7_regions_all_modes_and_full_curve(self) -> None:
        gt = self.gt_scc7
        t = self.tracker
        charge_indices = [gt.charge_index(q) for q in (1500.0, 6000.0, 18000.0, 33000.0)]

        for mode in ("zoh", "raw"):
            for include_zero in (False, True):
                tag = f"scc7.{mode}.iz{int(include_zero)}"
                res = run_verify_cli(
                    SCC7_ROOT,
                    mode=mode,
                    include_zero=include_zero,
                    charge_indices=charge_indices,
                    regions=SCC7_REGIONS,
                )

                # Verify chip_summaries
                t.check_exact(len(res["chip_summaries"]), len(charge_indices), f"{tag}.chip_summaries.len")
                for qi, k in enumerate(charge_indices):
                    gt_chip = gt.detailed_stats(0, 399, 0, 383, k, mode, include_zero)
                    compare_detailed_stats(t, res["chip_summaries"][qi], gt_chip, f"{tag}.chip[{k}]")

                # Verify all 7 regions (full 51-step curve + detailed at_charges + pairwise)
                gt_cmp = gt.compare_regions(SCC7_REGIONS, charge_indices, mode, include_zero)
                cli_cmp = res["compare_regions"]
                t.check_exact(len(cli_cmp["regions"]), len(SCC7_REGIONS), f"{tag}.regions.len")

                for ri, (ar, er) in enumerate(zip(cli_cmp["regions"], gt_cmp["regions"])):
                    rtag = f"{tag}.reg[{er['name']}]"
                    t.check_exact(ar["name"], er["name"], f"{rtag}.name")
                    t.check_exact(ar["col_min"], er["col_min"], f"{rtag}.col_min")
                    t.check_exact(ar["col_max"], er["col_max"], f"{rtag}.col_max")
                    t.check_exact(ar["row_min"], er["row_min"], f"{rtag}.row_min")
                    t.check_exact(ar["row_max"], er["row_max"], f"{rtag}.row_max")
                    t.check_exact(ar["n_pixels"], er["n_pixels"], f"{rtag}.n_pixels")
                    t.check_exact(ar["n_dead_all_pulses"], er["n_dead_all_pulses"], f"{rtag}.n_dead")

                    t.check_exact(len(ar["full_curve"]), gt.n_charges, f"{rtag}.full_curve.len")
                    for k in range(gt.n_charges):
                        compare_step_stats(t, ar["full_curve"][k], er["full_curve"][k], f"{rtag}.fc[{k}]")

                    t.check_exact(len(ar["at_charges"]), len(charge_indices), f"{rtag}.at_charges.len")
                    for qi, k in enumerate(charge_indices):
                        compare_detailed_stats(t, ar["at_charges"][qi], er["at_charges"][qi], f"{rtag}.q[{k}]")

                compare_pairwise(t, cli_cmp["pairwise"], gt_cmp["pairwise"], f"{tag}.pairwise")

    # ------------------------------------------------------------------
    # 4. Scc7 Specific Pixel Inspection (Boundary, Plateau-Deduplicated, Dead)
    # ------------------------------------------------------------------
    def test_04_scc7_specific_pixel_inspection(self) -> None:
        gt = self.gt_scc7
        t = self.tracker

        test_pixels = [(0, 0), (249, 383), (250, 0), (399, 383), (5, 139)]
        charge_indices = [gt.charge_index(q) for q in (1500.0, 6000.0, 18000.0, 32000.0, 33000.0)]
        k32000 = gt.charge_index(32000.0)
        qi32000 = charge_indices.index(k32000)

        for mode in ("zoh", "raw"):
            for include_zero in (False, True):
                tag = f"scc7_pix.{mode}.iz{int(include_zero)}"
                res = run_verify_cli(
                    SCC7_ROOT,
                    mode=mode,
                    include_zero=include_zero,
                    charge_indices=charge_indices,
                    regions=SCC7_REGIONS,
                    pixels=test_pixels,
                )
                gt_pix = gt.inspect_pixels(test_pixels, charge_indices, SCC7_REGIONS, mode, include_zero)
                compare_pixel_reports(t, res["inspect_pixels"], gt_pix, tag)

                # Explicit plateau-deduplicated assertion on pixID=0 (0,0) @ 32,000 e-
                p0 = res["inspect_pixels"][0]
                t.check_exact(p0["pix_id"], 0, f"{tag}.p0.pix_id")
                t.check_exact(p0["curve_raw"][k32000], None, f"{tag}.p0.raw_32000_is_null")
                t.check_float(p0["curve_zoh"][k32000], 11.0, f"{tag}.p0.zoh_32000_is_11")
                p0_at_32k = p0["at_charges"][qi32000]
                if mode == "raw":
                    t.check_exact(p0_at_32k["has_tot"], False, f"{tag}.p0.raw_32k.has_tot")
                    t.check_exact(p0_at_32k["tot"], None, f"{tag}.p0.raw_32k.tot")
                    t.check_exact(p0_at_32k["vs_chip"]["has_delta"], False, f"{tag}.p0.raw_32k.no_delta")
                    t.check_exact(p0_at_32k["vs_chip"]["has_zscore"], False, f"{tag}.p0.raw_32k.no_z")
                else:
                    t.check_exact(p0_at_32k["has_tot"], True, f"{tag}.p0.zoh_32k.has_tot")
                    t.check_float(p0_at_32k["tot"], 11.0, f"{tag}.p0.zoh_32k.tot")

                # Explicit permanently dead pixel assertion on (5,139) -> pixID=2059
                p_dead = res["inspect_pixels"][4]
                t.check_exact(p_dead["pix_id"], 2059, f"{tag}.pdead.pix_id")
                t.check_exact(p_dead["is_dead_all_pulses"], True, f"{tag}.pdead.is_dead")
                t.check_exact(p_dead["has_least_charge"], False, f"{tag}.pdead.has_least")
                t.check_exact(p_dead["least_charge"], None, f"{tag}.pdead.least_null")
                t.check_exact(all(v == 0.0 for v in p_dead["curve_zoh"]), True, f"{tag}.pdead.zoh_all_zero")

    # ------------------------------------------------------------------
    # 5. Scc46 Geometry, 3,615 Dead Pixels, Fixed-Length ZOH==Raw, 6000 e- Benchmarks
    # ------------------------------------------------------------------
    def test_05_scc46_geometry_dead_pixels_and_6000e_benchmarks(self) -> None:
        gt = self.gt_scc46
        t = self.tracker
        idx_6000 = gt.charge_index(6000.0)

        res_active = run_verify_cli(SCC46_ROOT, mode="zoh", include_zero=False, charge_indices=[idx_6000])
        res_all = run_verify_cli(SCC46_ROOT, mode="zoh", include_zero=True, charge_indices=[idx_6000])
        res_raw_active = run_verify_cli(SCC46_ROOT, mode="raw", include_zero=False, charge_indices=[idx_6000])
        res_raw_all = run_verify_cli(SCC46_ROOT, mode="raw", include_zero=True, charge_indices=[idx_6000])

        info = res_active["info"]
        t.check_exact(gt.n_cols, 400, "gt_scc46.n_cols")
        t.check_exact(gt.n_rows, 384, "gt_scc46.n_rows")
        t.check_exact(gt.n_charges, 51, "gt_scc46.n_charges")
        t.check_exact(gt.min_vec_len, 51, "gt_scc46.min_vec_len")
        t.check_exact(gt.max_vec_len, 51, "gt_scc46.max_vec_len")
        t.check_exact(gt.is_plateau_compressed, False, "gt_scc46.is_plateau_compressed")
        t.check_exact(gt.total_dead_pixels, 3615, "gt_scc46.total_dead_pixels")

        t.check_exact(info["n_cols"], 400, "cli_scc46.n_cols")
        t.check_exact(info["n_rows"], 384, "cli_scc46.n_rows")
        t.check_exact(info["total_pixels"], 153600, "cli_scc46.total_pixels")
        t.check_exact(info["n_charges"], 51, "cli_scc46.n_charges")
        t.check_exact(info["is_plateau_compressed"], False, "cli_scc46.is_plateau_compressed")
        t.check_exact(info["total_dead_pixels"], 3615, "cli_scc46.total_dead_pixels")

        cli_dead = [tuple(int(x) for x in item) for item in info["dead_pixels"]]
        t.check_exact(len(cli_dead), 3615, "cli_scc46.dead_pixels.len")
        t.check_exact(cli_dead, gt.dead_pixels, "cli_scc46.dead_pixels.exact_coords")

        # Exact 6,000 e- benchmarks
        s_act = res_active["chip_summaries"][0]
        s_all = res_all["chip_summaries"][0]
        t.check_exact(s_act["active_count"], 147866, "scc46_6000.active_count")
        t.check_exact(s_act["zero_count"], 5734, "scc46_6000.zero_count")
        t.check_exact(s_act["missing_count"], 0, "scc46_6000.missing_count")
        t.check_exact(s_act["active_count"] + s_act["zero_count"], 153600, "scc46_6000.total_sum")
        t.check_float(s_act["mean"], 6.967844, "scc46_6000.active_mean", abs_tol=1e-5, track_max=False)
        t.check_float(s_all["mean"], 6.707730, "scc46_6000.all_pixel_mean", abs_tol=1e-5, track_max=False)

        compare_detailed_stats(
            t, s_act, gt.detailed_stats(0, 399, 0, 383, idx_6000, "zoh", False), "scc46_6000.zoh_active"
        )
        compare_detailed_stats(
            t, s_all, gt.detailed_stats(0, 399, 0, 383, idx_6000, "zoh", True), "scc46_6000.zoh_all"
        )

        # Fixed-length dataset: ZOH == Raw identically
        t.check_exact(s_act, res_raw_active["chip_summaries"][0], "scc46_6000.zoh_eq_raw_active")
        t.check_exact(s_all, res_raw_all["chip_summaries"][0], "scc46_6000.zoh_eq_raw_all")

    # ------------------------------------------------------------------
    # 6. Scc46 All 4 Anatomical Irradiation Row Zones & Pixel Inspection
    # ------------------------------------------------------------------
    def test_06_scc46_irradiation_zones_and_pixels(self) -> None:
        gt = self.gt_scc46
        t = self.tracker
        charge_indices = [gt.charge_index(q) for q in (1500.0, 6000.0, 18000.0, 33000.0)]
        idx_6000 = gt.charge_index(6000.0)

        # Pick 1 permanently dead pixel and 1 high-threshold (unhit at 6000e- but alive overall) pixel from GT
        dead_pid, dead_c, dead_r = gt.dead_pixels[0]
        unhit_alive_mask = (gt.tot_zoh_f64[idx_6000] == 0.0) & (gt.dead_mask == 0)
        ua_cols, ua_rows = np.nonzero(unhit_alive_mask)
        t.check_exact(int(len(ua_cols)), 5734 - 3615, "scc46.unhit_at_6000_but_alive_count")
        ua_c, ua_r = int(ua_cols[0]), int(ua_rows[0])

        test_pixels = [(0, 0), (399, 383), (dead_c, dead_r), (ua_c, ua_r)]

        saved_by_iz: Dict[bool, Dict[str, Any]] = {}
        for include_zero in (False, True):
            for mode in ("zoh", "raw"):
                tag = f"scc46.{mode}.iz{int(include_zero)}"
                res = run_verify_cli(
                    SCC46_ROOT,
                    mode=mode,
                    include_zero=include_zero,
                    charge_indices=charge_indices,
                    regions=SCC46_REGIONS,
                    pixels=test_pixels,
                )

                gt_cmp = gt.compare_regions(SCC46_REGIONS, charge_indices, mode, include_zero)
                cli_cmp = res["compare_regions"]
                t.check_exact(len(cli_cmp["regions"]), len(SCC46_REGIONS), f"{tag}.regions.len")

                for ar, er in zip(cli_cmp["regions"], gt_cmp["regions"]):
                    rtag = f"{tag}.reg[{er['name']}]"
                    t.check_exact(ar["n_pixels"], er["n_pixels"], f"{rtag}.n_pixels")
                    t.check_exact(ar["n_dead_all_pulses"], er["n_dead_all_pulses"], f"{rtag}.n_dead")
                    t.check_exact(len(ar["full_curve"]), gt.n_charges, f"{rtag}.full_curve.len")
                    for k in range(gt.n_charges):
                        t.check_exact(ar["full_curve"][k]["missing_count"], 0, f"{rtag}.fc[{k}].zero_missing")
                        compare_step_stats(t, ar["full_curve"][k], er["full_curve"][k], f"{rtag}.fc[{k}]")
                    for qi, k in enumerate(charge_indices):
                        compare_detailed_stats(t, ar["at_charges"][qi], er["at_charges"][qi], f"{rtag}.q[{k}]")

                compare_pairwise(t, cli_cmp["pairwise"], gt_cmp["pairwise"], f"{tag}.pairwise")

                gt_pix = gt.inspect_pixels(test_pixels, charge_indices, SCC46_REGIONS, mode, include_zero)
                compare_pixel_reports(t, res["inspect_pixels"], gt_pix, f"{tag}.pixels")

                if mode == "zoh":
                    saved_by_iz[include_zero] = res
                else:
                    # Verify ZOH and Raw produce bit-identical analytics on Scc46
                    zoh_ref = saved_by_iz[include_zero]
                    t.check_exact(res["chip_summaries"], zoh_ref["chip_summaries"], f"{tag}.zoh_eq_raw.chip")
                    t.check_exact(
                        res["compare_regions"]["regions"],
                        zoh_ref["compare_regions"]["regions"],
                        f"{tag}.zoh_eq_raw.regions",
                    )
                    t.check_exact(
                        res["compare_regions"]["pairwise"],
                        zoh_ref["compare_regions"]["pairwise"],
                        f"{tag}.zoh_eq_raw.pairwise",
                    )
                    t.check_exact(res["inspect_pixels"], zoh_ref["inspect_pixels"], f"{tag}.zoh_eq_raw.pixels")

    # ------------------------------------------------------------------
    # 7. Bit-for-Bit Binary Dumps (--dump-map, --dump-least, --dump-dead)
    # ------------------------------------------------------------------
    def test_07_bit_for_bit_binary_dumps(self) -> None:
        t = self.tracker
        with tempfile.TemporaryDirectory(prefix="itk_verify_bin_") as tmpdir:
            tmp = Path(tmpdir)

            # Scc7: ZOH & Raw maps at 4 charges + least_charge + dead_mask
            scc7_indices = [self.gt_scc7.charge_index(q) for q in (1500.0, 6000.0, 32000.0, 33000.0)]
            scc7_zoh_files = [(k, tmp / f"scc7_zoh_{k}.bin") for k in scc7_indices]
            scc7_raw_files = [(k, tmp / f"scc7_raw_{k}.bin") for k in scc7_indices]
            scc7_least_file = tmp / "scc7_least.bin"
            scc7_dead_file = tmp / "scc7_dead.bin"

            run_verify_cli(
                SCC7_ROOT,
                mode="zoh",
                charge_indices=[scc7_indices[1]],
                dump_maps=scc7_zoh_files,
                dump_least=scc7_least_file,
                dump_dead=scc7_dead_file,
            )
            run_verify_cli(
                SCC7_ROOT,
                mode="raw",
                charge_indices=[scc7_indices[1]],
                dump_maps=scc7_raw_files,
            )

            for k, p in scc7_zoh_files:
                assert_float32_bit_exact(t, p.read_bytes(), self.gt_scc7.tot_zoh_f32[k], f"scc7.dump.zoh[{k}]")
            for k, p in scc7_raw_files:
                assert_float32_bit_exact(t, p.read_bytes(), self.gt_scc7.tot_raw_f32[k], f"scc7.dump.raw[{k}]")
            assert_float32_bit_exact(
                t, scc7_least_file.read_bytes(), self.gt_scc7.least_charge_f32, "scc7.dump.least_charge"
            )
            scc7_dead_arr = np.frombuffer(scc7_dead_file.read_bytes(), dtype=np.uint8).reshape(GT_N_COLS, GT_N_ROWS)
            if not np.array_equal(scc7_dead_arr, self.gt_scc7.dead_mask):
                raise AssertionError("Scc7 dead_mask binary dump does not match independent ground truth!")
            t.exact_checks += GT_TOTAL_PIXELS

            # Scc46: ZOH & Raw maps at 3 charges + least_charge + dead_mask (and ZOH == Raw bit-for-bit)
            scc46_indices = [self.gt_scc46.charge_index(q) for q in (1500.0, 6000.0, 33000.0)]
            scc46_zoh_files = [(k, tmp / f"scc46_zoh_{k}.bin") for k in scc46_indices]
            scc46_raw_files = [(k, tmp / f"scc46_raw_{k}.bin") for k in scc46_indices]
            scc46_least_file = tmp / "scc46_least.bin"
            scc46_dead_file = tmp / "scc46_dead.bin"

            run_verify_cli(
                SCC46_ROOT,
                mode="zoh",
                charge_indices=[scc46_indices[1]],
                dump_maps=scc46_zoh_files,
                dump_least=scc46_least_file,
                dump_dead=scc46_dead_file,
            )
            run_verify_cli(
                SCC46_ROOT,
                mode="raw",
                charge_indices=[scc46_indices[1]],
                dump_maps=scc46_raw_files,
            )

            for (k, pz), (_, pr) in zip(scc46_zoh_files, scc46_raw_files):
                zb = pz.read_bytes()
                rb = pr.read_bytes()
                assert_float32_bit_exact(t, zb, self.gt_scc46.tot_zoh_f32[k], f"scc46.dump.zoh[{k}]")
                assert_float32_bit_exact(t, rb, self.gt_scc46.tot_raw_f32[k], f"scc46.dump.raw[{k}]")
                t.check_exact(zb, rb, f"scc46.dump.zoh_eq_raw_bytes[{k}]")
            assert_float32_bit_exact(
                t, scc46_least_file.read_bytes(), self.gt_scc46.least_charge_f32, "scc46.dump.least_charge"
            )
            scc46_dead_arr = np.frombuffer(scc46_dead_file.read_bytes(), dtype=np.uint8).reshape(GT_N_COLS, GT_N_ROWS)
            if not np.array_equal(scc46_dead_arr, self.gt_scc46.dead_mask):
                raise AssertionError("Scc46 dead_mask binary dump does not match independent ground truth!")
            t.exact_checks += GT_TOTAL_PIXELS

    # ------------------------------------------------------------------
    # 8. Native C++ Exports (--export-csv & --export-macro)
    # ------------------------------------------------------------------
    def test_08_native_exports_csv_and_root_macro(self) -> None:
        t = self.tracker
        forbidden_re = re.compile(r"TF1|curve_fit|polyfit|->Fit\(|\.Fit\(|least_squares")

        def parse_opt_float(val: str) -> Optional[float]:
            s = val.strip()
            return None if s == "" else float(s)

        cases = [
            ("scc7_zoh", SCC7_ROOT, self.gt_scc7, "zoh", False, SCC7_REGIONS[:4], [(0, 0), (5, 139), (399, 383)]),
            ("scc7_raw", SCC7_ROOT, self.gt_scc7, "raw", False, SCC7_REGIONS[:3], [(0, 0), (250, 0)]),
            ("scc46_zoh", SCC46_ROOT, self.gt_scc46, "zoh", True, SCC46_REGIONS, [(0, 0), self.gt_scc46.dead_pixels[0][1:]]),
        ]

        with tempfile.TemporaryDirectory(prefix="itk_verify_exp_") as tmpdir:
            tmp = Path(tmpdir)
            for tag, root_path, gt, mode, iz, regs, pixs in cases:
                q_idxs = [gt.charge_index(6000.0), gt.charge_index(32000.0)]
                csv_path = tmp / f"{tag}.csv"
                macro_path = tmp / f"{tag}.C"

                run_verify_cli(
                    root_path,
                    mode=mode,
                    include_zero=iz,
                    charge_indices=q_idxs,
                    regions=regs,
                    pixels=pixs,
                    export_csv=csv_path,
                    export_macro=macro_path,
                )

                # --- Verify CSV ---
                csv_text = csv_path.read_text(encoding="utf-8")
                t.check_exact(len(csv_text) > 100, True, f"{tag}.csv.nonempty")
                sections: Dict[str, List[str]] = {}
                cur_sec: Optional[str] = None
                for line in csv_text.splitlines():
                    stripped = line.strip()
                    if not stripped or stripped.startswith("#"):
                        continue
                    if stripped.startswith("[") and stripped.endswith("]"):
                        cur_sec = stripped[1:-1]
                        sections[cur_sec] = []
                    elif cur_sec is not None:
                        sections[cur_sec].append(line)

                t.check_exact("REGION_COMPARISON" in sections, True, f"{tag}.csv.has_regions")
                t.check_exact("PAIRWISE_DIFFERENCES" in sections, True, f"{tag}.csv.has_pairwise")
                t.check_exact("PINNED_PIXELS" in sections, True, f"{tag}.csv.has_pixels")

                gt_cmp = gt.compare_regions(regs, q_idxs, mode, iz)
                gt_pix = gt.inspect_pixels(pixs, q_idxs, regs, mode, iz)

                # Check [REGION_COMPARISON]
                reg_rows = list(csv.DictReader(io.StringIO("\n".join(sections["REGION_COMPARISON"]))))
                t.check_exact(len(reg_rows), len(regs) * len(q_idxs), f"{tag}.csv.reg_rows.len")
                idx_r = 0
                for er in gt_cmp["regions"]:
                    for eq in er["at_charges"]:
                        row = reg_rows[idx_r]
                        idx_r += 1
                        rlbl = f"{tag}.csv.reg[{er['name']}@idx{eq['charge_idx']}]"
                        t.check_exact(row["region_name"], er["name"], f"{rlbl}.name")
                        t.check_exact(int(row["n_pixels"]), er["n_pixels"], f"{rlbl}.n_pixels")
                        t.check_exact(int(row["n_dead_all_pulses"]), er["n_dead_all_pulses"], f"{rlbl}.n_dead")
                        t.check_exact(int(row["charge_idx"]), eq["charge_idx"], f"{rlbl}.charge_idx")
                        t.check_float(parse_opt_float(row["mean_tot"]), eq["mean"], f"{rlbl}.mean", abs_tol=1e-4, is_csv=True)
                        t.check_float(parse_opt_float(row["std_tot"]), eq["std"], f"{rlbl}.std", abs_tol=1e-4, is_csv=True)
                        t.check_float(parse_opt_float(row["median_tot"]), eq["median"], f"{rlbl}.median", abs_tol=1e-4, is_csv=True)
                        t.check_float(parse_opt_float(row["min_tot"]), eq["min"], f"{rlbl}.min", abs_tol=1e-4, is_csv=True)
                        t.check_float(parse_opt_float(row["max_tot"]), eq["max"], f"{rlbl}.max", abs_tol=1e-4, is_csv=True)
                        t.check_exact(int(row["active_count"]), eq["active_count"], f"{rlbl}.active_count")
                        t.check_exact(int(row["zero_count"]), eq["zero_count"], f"{rlbl}.zero_count")
                        t.check_exact(int(row["missing_count"]), eq["missing_count"], f"{rlbl}.missing_count")
                        t.check_float(float(row["hit_eff_pct"]), eq["hit_eff_pct"], f"{rlbl}.hit_eff", abs_tol=2e-4, is_csv=True)

                # Check [PAIRWISE_DIFFERENCES]
                pw_rows = list(csv.DictReader(io.StringIO("\n".join(sections["PAIRWISE_DIFFERENCES"]))))
                t.check_exact(len(pw_rows), len(gt_cmp["pairwise"]), f"{tag}.csv.pw_rows.len")
                for row, ep in zip(pw_rows, gt_cmp["pairwise"]):
                    plbl = f"{tag}.csv.pw[{ep['name_a']}_vs_{ep['name_b']}@idx{ep['charge_idx']}]"
                    t.check_exact(row["region_a"], ep["name_a"], f"{plbl}.region_a")
                    t.check_exact(row["region_b"], ep["name_b"], f"{plbl}.region_b")
                    t.check_float(parse_opt_float(row["mean_a"]), ep["mean_a"], f"{plbl}.mean_a", abs_tol=1e-4, is_csv=True)
                    t.check_float(parse_opt_float(row["mean_b"]), ep["mean_b"], f"{plbl}.mean_b", abs_tol=1e-4, is_csv=True)
                    t.check_float(parse_opt_float(row["delta_b_minus_a"]), ep["delta"], f"{plbl}.delta", abs_tol=1e-4, is_csv=True)
                    t.check_float(parse_opt_float(row["ratio_b_over_a"]), ep["ratio"], f"{plbl}.ratio", abs_tol=1e-4, is_csv=True)
                    t.check_float(parse_opt_float(row["pct_offset"]), ep["pct_offset"], f"{plbl}.pct_offset", abs_tol=2e-4, is_csv=True)

                # Check [PINNED_PIXELS]
                px_rows = list(csv.DictReader(io.StringIO("\n".join(sections["PINNED_PIXELS"]))))
                t.check_exact(len(px_rows), len(pixs) * len(q_idxs), f"{tag}.csv.px_rows.len")
                idx_p = 0
                for ep in gt_pix:
                    for eq in ep["at_charges"]:
                        row = px_rows[idx_p]
                        idx_p += 1
                        plbl = f"{tag}.csv.pix({ep['col']},{ep['row']})@idx{eq['charge_idx']}"
                        t.check_exact(int(row["pix_id"]), ep["pix_id"], f"{plbl}.pix_id")
                        t.check_exact(int(row["is_dead_all_pulses"]), int(ep["is_dead_all_pulses"]), f"{plbl}.is_dead")
                        t.check_float(parse_opt_float(row["least_charge_e"]), ep["least_charge"], f"{plbl}.least", abs_tol=1e-2, is_csv=True)
                        t.check_float(parse_opt_float(row["pix_tot"]), eq["tot"], f"{plbl}.tot", abs_tol=1e-4, is_csv=True)
                        t.check_float(parse_opt_float(row["chip_mean"]), eq["vs_chip"]["target_mean"], f"{plbl}.chip_mean", abs_tol=1e-4, is_csv=True)
                        t.check_float(parse_opt_float(row["delta_vs_chip"]), eq["vs_chip"]["delta"], f"{plbl}.delta", abs_tol=1e-4, is_csv=True)
                        t.check_float(parse_opt_float(row["zscore_vs_chip"]), eq["vs_chip"]["zscore"], f"{plbl}.zscore", abs_tol=1e-4, is_csv=True)

                # --- Verify ROOT Macro ---
                macro_text = macro_path.read_text(encoding="utf-8")
                t.check_exact(len(macro_text) > 500, True, f"{tag}.macro.nonempty")
                t.check_exact("void itk_analysis(" in macro_text, True, f"{tag}.macro.entry_fn")
                t.check_exact("N_COLS = 400;" in macro_text, True, f"{tag}.macro.n_cols")
                t.check_exact("N_ROWS = 384;" in macro_text, True, f"{tag}.macro.n_rows")
                expected_zoh = "USE_ZOH = true;" if mode == "zoh" else "USE_ZOH = false;"
                t.check_exact(expected_zoh in macro_text, True, f"{tag}.macro.use_zoh")
                for r in regs:
                    reg_lit = f'{{"{r["name"]}", {r["col_min"]}, {r["col_max"]}, {r["row_min"]}, {r["row_max"]}}}'
                    t.check_exact(reg_lit in macro_text, True, f"{tag}.macro.region[{r['name']}]")
                for c, r in pixs:
                    t.check_exact(f"{{{c}, {r}}}" in macro_text, True, f"{tag}.macro.pixel({c},{r})")
                hits = forbidden_re.findall(macro_text)
                t.check_exact(hits, [], f"{tag}.macro.zero_fit_functions")

    # ------------------------------------------------------------------
    # 9. Strict Zero-Fit Codebase Audit
    # ------------------------------------------------------------------
    def test_09_strict_zero_fit_codebase_audit(self) -> None:
        t = self.tracker
        forbidden_patterns = [
            ("TF1", re.compile(r"\bTF1\b")),
            ("curve_fit", re.compile(r"\bcurve_fit\b")),
            ("polyfit", re.compile(r"\bpolyfit\b")),
            ("->Fit(", re.compile(r"->Fit\s*\(")),
            (".Fit(", re.compile(r"\.Fit\s*\(")),
            ("least_squares", re.compile(r"\bleast_squares\b")),
        ]

        candidates: List[Path] = []
        for sub in ("src", "engine", "tools"):
            sub_dir = APP_DIR / sub
            if sub_dir.is_dir():
                for p in sorted(sub_dir.rglob("*")):
                    if p.is_file():
                        candidates.append(p)
        for root_file in ("CMakeLists.txt", "build_windows.bat"):
            p = APP_DIR / root_file
            if p.is_file():
                candidates.append(p)

        # Exclude third_party/ and tests/verify_math.py explicitly
        self_path = Path(__file__).resolve()
        scanned: List[Path] = []
        violations: List[str] = []
        for p in candidates:
            rp = p.resolve()
            if rp == self_path or "third_party" in rp.parts:
                continue
            scanned.append(rp)
            text = rp.read_text(encoding="utf-8", errors="ignore")
            for lineno, line in enumerate(text.splitlines(), start=1):
                for pname, rx in forbidden_patterns:
                    if rx.search(line):
                        violations.append(f"{rp.relative_to(APP_DIR)}:{lineno}: matched {pname!r} -> {line.strip()}")

        type(self).audit_files_scanned = len(scanned)
        type(self).audit_fit_hits = len(violations)
        t.check_exact(len(scanned) > 0, True, "audit.scanned_files_gt_0")
        t.check_exact(violations, [], "audit.zero_fit_occurrences")


def main() -> int:
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(TestNativeITKCoreVerification)
    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)

    tracker = TestNativeITKCoreVerification.tracker
    print("\n" + "=" * 78)
    print("INDEPENDENT NATIVE C++17 NUMERICAL VERIFICATION SUMMARY")
    print("=" * 78)
    print(f"CLI Binary Verified : {VERIFY_CLI_EXE}")
    print(f"Tests Run           : {result.testsRun}")
    print(f"Failures / Errors   : {len(result.failures)} / {len(result.errors)}")
    print(f"Total Assertions    : {tracker.total_checks:,} "
          f"(float: {tracker.float_checks:,}, exact/bit/int: {tracker.exact_checks:,})")
    print(f"Max Core Float Error: {tracker.max_abs_err:.3e}  @ {tracker.max_abs_label}")
    print(f"Max CSV Round Error : {tracker.csv_max_abs_err:.3e}  @ {tracker.csv_max_abs_label}")
    print(f"Zero-Fit Audit      : {TestNativeITKCoreVerification.audit_files_scanned} first-party files scanned, "
          f"{TestNativeITKCoreVerification.audit_fit_hits} fit occurrences")
    print("=" * 78)
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
