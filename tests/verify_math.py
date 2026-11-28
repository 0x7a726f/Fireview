"""
Independent ATLAS ITkPixV2 (RD53C) Mathematical & Numerical Verification Suite.

Computes ground truth completely independently from raw CERN ROOT files using
`uproot` + `awkward` + `numpy` (zero code shared with ITK App for ground truth),
and verifies EVERY metric produced by:
  A) Compiled C++14 (-O3) analytics binary (`engine/itk_fast_stats.exe`)
  B) Python backend (`backend/root_engine.py`, both C++ accelerated and NumPy fallback)
  C) Live threaded HTTP API (`backend/server.py`, JSON + raw Float32/Uint8 binary + exports)

Run with:
    E:\\Code\\ATLAS Pixel\\.venv\\Scripts\\python.exe "E:\\Code\\ATLAS Pixel\\ITK App\\tests\\verify_math.py"
"""

from __future__ import annotations

import csv
import io
import json
import math
import os
import re
import subprocess
import sys
import threading
import unittest
import urllib.error
import urllib.parse
import urllib.request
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
FAST_STATS_EXE = APP_DIR / "engine" / "itk_fast_stats.exe"

GT_N_COLS = 400
GT_N_ROWS = 384
GT_TOTAL_PIXELS = GT_N_COLS * GT_N_ROWS
GT_HIST_BINS = 160
GT_HIST_EDGES = np.linspace(0.0, 16.0, GT_HIST_BINS + 1, dtype=np.float64)
GT_HIST_WIDTH = 0.1

ABS_TOL = 1e-4
REL_TOL = 1e-5

# Ensure ITK App is importable for testing backend modules (NOT used for ground truth)
if str(APP_DIR) not in sys.path:
    sys.path.insert(0, str(APP_DIR))


# ---------------------------------------------------------------------------
# Completely Independent Ground Truth Engine (uproot + numpy ONLY)
# ---------------------------------------------------------------------------

class IndependentGroundTruth:
    """
    Loads a raw ATLAS ITkPixV2 CalibrationTree directly via uproot and builds
    independent ground truth arrays and empirical statistics.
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

        self.n_entries = len(pix_ids)
        self.min_vec_len = int(counts.min())
        self.max_vec_len = int(counts.max())

        flat_c = ak.to_numpy(ak.flatten(ak_charges)).astype(np.float64)
        flat_t = ak.to_numpy(ak.flatten(ak_tots)).astype(np.float64)

        # Unique sorted charge steps (1e-3 e- quantization tolerance)
        q_keys = np.rint(flat_c * 1000.0).astype(np.int64)
        _, first_pos, inv = np.unique(q_keys, return_index=True, return_inverse=True)
        unique_c = flat_c[first_pos]
        # Verify strictly increasing with spacing > 1e-3
        assert np.all(np.diff(unique_c) > 1e-3), "Unexpected near-duplicate charge steps"

        self.charges: np.ndarray = unique_c.astype(np.float64)
        self.n_charges: int = len(self.charges)
        self.n_cols: int = GT_N_COLS
        self.n_rows: int = GT_N_ROWS
        self.total_pixels: int = GT_TOTAL_PIXELS
        self.is_plateau_compressed: bool = (
            self.min_vec_len != self.n_charges or self.max_vec_len != self.n_charges
        )

        # Explicit column-first coordinate mapping: col = pixID // 384, row = pixID % 384
        pix_for_elem = np.repeat(pix_ids, counts)
        cols_for_elem = pix_for_elem // self.n_rows
        rows_for_elem = pix_for_elem % self.n_rows

        # Verify round-trip pixID == col * 384 + row
        assert np.array_equal(cols_for_elem * self.n_rows + rows_for_elem, pix_for_elem)

        # Raw 3D cube (n_charges, n_cols, n_rows) initialized to NaN
        tot_raw = np.full((self.n_charges, self.n_cols, self.n_rows), np.nan, dtype=np.float64)
        tot_raw[inv, cols_for_elem, rows_for_elem] = flat_t
        self.tot_raw_f64: np.ndarray = tot_raw
        self.tot_raw_f32: np.ndarray = tot_raw.astype("<f4")

        # Dead mask: 1 iff pixel never has ToT > 0 at any charge step
        pos_mask = tot_raw > 0.0
        has_pos = pos_mask.any(axis=0)  # (400, 384)
        self.dead_mask: np.ndarray = (~has_pos).astype(np.uint8)
        self.total_dead_pixels: int = int(self.dead_mask.sum())

        # Sorted list of (pixID, col, row) for all permanently dead pixels
        dead_cols, dead_rows = np.nonzero(self.dead_mask)
        self.dead_pixels: List[Tuple[int, int, int]] = sorted(
            (int(c) * self.n_rows + int(r), int(c), int(r))
            for c, r in zip(dead_cols.tolist(), dead_rows.tolist())
        )

        # Least charge with ToT > 0 (NaN for permanently dead pixels)
        first_pos_k = pos_mask.argmax(axis=0)  # (400, 384)
        self.least_charge_f32: np.ndarray = np.where(
            has_pos, self.charges[first_pos_k], np.nan
        ).astype("<f4")

        # Independent Zero-Order Hold (ZOH) reconstruction across charge steps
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
            mean_v = std_v = med_v = min_v = max_v = None
        else:
            mean_v = float(np.mean(vals))
            std_v = float(np.std(vals, ddof=0))
            med_v = float(np.median(vals))
            min_v = float(np.min(vals))
            max_v = float(np.max(vals))

        return {
            "charge_idx": charge_idx,
            "charge": float(self.charges[charge_idx]),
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

    def region_stats(
        self,
        region: Dict[str, Any],
        charge_indices: Sequence[int],
        mode: str,
        include_zero: bool,
    ) -> Dict[str, Any]:
        c0, c1 = int(region["col_min"]), int(region["col_max"])
        r0, r1 = int(region["row_min"]), int(region["row_max"])
        n_c = c1 - c0 + 1
        n_r = r1 - r0 + 1
        n_pix = n_c * n_r
        n_dead = int(self.dead_mask[c0 : c1 + 1, r0 : r1 + 1].sum())

        full_curve = [
            self.step_stats(c0, c1, r0, r1, k, mode, include_zero)
            for k in range(self.n_charges)
        ]

        cube = self._cube(mode)
        at_charges: List[Dict[str, Any]] = []
        for k in charge_indices:
            summary = dict(full_curve[k])
            sub = cube[k, c0 : c1 + 1, r0 : r1 + 1]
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
            at_charges.append(summary)

        return {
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
            {
                "id": reg.get("id", f"region_{i}"),
                "name": reg.get("name", f"Region {i + 1}"),
                **self.region_stats(reg, charge_indices, mode, include_zero),
            }
            for i, reg in enumerate(regions)
        ]

        pairwise: Dict[str, List[Dict[str, Any]]] = {}
        for q_pos, k in enumerate(charge_indices):
            pairs: List[Dict[str, Any]] = []
            for i in range(len(reg_results)):
                ma = reg_results[i]["at_charges"][q_pos]["mean"]
                for j in range(i + 1, len(reg_results)):
                    mb = reg_results[j]["at_charges"][q_pos]["mean"]
                    if ma is not None and mb is not None:
                        delta = mb - ma
                        if ma != 0.0:
                            ratio = mb / ma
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
                            "charge": float(self.charges[k]),
                            "region_a_id": reg_results[i]["id"],
                            "region_b_id": reg_results[j]["id"],
                            "mean_a": ma,
                            "mean_b": mb,
                            "delta": delta,
                            "ratio": ratio,
                            "pct_offset": pct_offset,
                        }
                    )
            pairwise[str(k)] = pairs

        return {"regions": reg_results, "pairwise": pairwise}


# ---------------------------------------------------------------------------
# HTTP Client Helpers (stdlib urllib only)
# ---------------------------------------------------------------------------

def http_get_json(base_url: str, path: str) -> Tuple[int, Dict[str, str], Any]:
    req = urllib.request.Request(base_url + path, method="GET")
    with urllib.request.urlopen(req, timeout=30) as resp:
        raw = resp.read()
        return resp.status, dict(resp.headers.items()), json.loads(raw.decode("utf-8"))


def http_get_bytes(base_url: str, path: str) -> Tuple[int, Dict[str, str], bytes]:
    req = urllib.request.Request(base_url + path, method="GET")
    with urllib.request.urlopen(req, timeout=30) as resp:
        raw = resp.read()
        return resp.status, dict(resp.headers.items()), raw


def http_post_json(base_url: str, path: str, payload: Dict[str, Any]) -> Tuple[int, Dict[str, str], Any]:
    data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(
        base_url + path,
        data=data,
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=60) as resp:
        raw = resp.read()
        return resp.status, dict(resp.headers.items()), json.loads(raw.decode("utf-8"))


def http_post_bytes(base_url: str, path: str, payload: Dict[str, Any]) -> Tuple[int, Dict[str, str], bytes]:
    data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(
        base_url + path,
        data=data,
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=60) as resp:
        raw = resp.read()
        return resp.status, dict(resp.headers.items()), raw


# ---------------------------------------------------------------------------
# Direct C++ Engine Subprocess Invoker
# ---------------------------------------------------------------------------

def run_cpp_fast_stats(
    bin_path: Path,
    regions: Sequence[Dict[str, Any]],
    charge_indices: Sequence[int],
    mode: str,
    include_zero: bool,
) -> Dict[str, Any]:
    reg_str = ",".join(
        f"{int(r['col_min'])}:{int(r['col_max'])}:{int(r['row_min'])}:{int(r['row_max'])}"
        for r in regions
    )
    cmd = [
        str(FAST_STATS_EXE),
        "--bin",
        str(bin_path),
        "--mode",
        mode,
        "--include-zero",
        "1" if include_zero else "0",
        "--charges",
        ",".join(str(int(k)) for k in charge_indices),
        "--regions",
        reg_str,
        "--out-json",
    ]
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False, timeout=60)
    if proc.returncode != 0:
        raise RuntimeError(f"itk_fast_stats.exe failed ({proc.returncode}): {proc.stderr}")
    return json.loads(proc.stdout)


# ---------------------------------------------------------------------------
# Numerical Error Tracker & Assertions
# ---------------------------------------------------------------------------

class ErrorTracker:
    def __init__(self) -> None:
        self.max_abs_err: float = 0.0
        self.max_abs_label: str = ""
        self.checks_passed: int = 0

    def record(self, actual: Optional[float], expected: Optional[float], label: str) -> None:
        if expected is None:
            if actual is not None:
                raise AssertionError(f"[{label}] Expected None, got {actual!r}")
            self.checks_passed += 1
            return
        if actual is None:
            raise AssertionError(f"[{label}] Expected {expected!r}, got None")
        diff = abs(float(actual) - float(expected))
        tol = max(ABS_TOL, REL_TOL * abs(float(expected)))
        if diff > tol:
            raise AssertionError(
                f"[{label}] Numerical mismatch: actual={actual:.12g}, "
                f"expected={expected:.12g}, abs_diff={diff:.3e} > tol={tol:.3e}"
            )
        if diff > self.max_abs_err:
            self.max_abs_err = diff
            self.max_abs_label = label
        self.checks_passed += 1


# ---------------------------------------------------------------------------
# Main Verification Test Suite
# ---------------------------------------------------------------------------

class TestITKAppMathVerification(unittest.TestCase):
    gt_scc7: IndependentGroundTruth
    gt_scc46: IndependentGroundTruth
    ds_scc7: Any
    ds_scc46: Any
    server: Any
    server_thread: threading.Thread
    base_url: str
    tracker: ErrorTracker

    @classmethod
    def setUpClass(cls) -> None:
        cls.tracker = ErrorTracker()
        assert FAST_STATS_EXE.is_file(), f"Missing compiled C++ binary: {FAST_STATS_EXE}"

        print("\n[Setup] Loading completely independent uproot ground truth...")
        cls.gt_scc7 = IndependentGroundTruth(SCC7_ROOT)
        cls.gt_scc46 = IndependentGroundTruth(SCC46_ROOT)

        print("[Setup] Loading ITKDataset via backend.root_engine...")
        from backend import root_engine, server as srv_mod

        cls.ds_scc7 = root_engine.load_root_file(SCC7_ROOT, force_rebuild=False)
        cls.ds_scc46 = root_engine.load_root_file(SCC46_ROOT, force_rebuild=False)

        # Start live HTTP API on an ephemeral port
        cls.server, host, port = srv_mod.create_server("127.0.0.1", 0)
        assert port > 0, f"Expected ephemeral port > 0, got {port}"
        cls.base_url = f"http://{host}:{port}"
        cls.server_thread = threading.Thread(
            target=cls.server.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True
        )
        cls.server_thread.start()
        print(f"[Setup] Live HTTP server started on {cls.base_url}")

    @classmethod
    def tearDownClass(cls) -> None:
        if getattr(cls, "server", None) is not None:
            cls.server.shutdown()
            cls.server.server_close()
        if getattr(cls, "server_thread", None) is not None:
            cls.server_thread.join(timeout=5.0)
        if getattr(cls, "ds_scc7", None) is not None:
            cls.ds_scc7.close()
        if getattr(cls, "ds_scc46", None) is not None:
            cls.ds_scc46.close()
        print(
            f"\n[Summary] Total float assertions passed: {cls.tracker.checks_passed:,} | "
            f"Max abs diff vs independent uproot GT: {cls.tracker.max_abs_err:.3e} "
            f"({cls.tracker.max_abs_label})"
        )

    # --- Reusable strict comparison helpers ---

    def _assert_step_equal(self, actual: Dict[str, Any], expected: Dict[str, Any], ctx: str) -> None:
        self.assertEqual(int(actual["charge_idx"]), int(expected["charge_idx"]), f"{ctx}.charge_idx")
        self.tracker.record(actual["charge"], expected["charge"], f"{ctx}.charge")
        self.assertEqual(int(actual["active_count"]), int(expected["active_count"]), f"{ctx}.active_count")
        self.assertEqual(int(actual["zero_count"]), int(expected["zero_count"]), f"{ctx}.zero_count")
        self.assertEqual(int(actual["missing_count"]), int(expected["missing_count"]), f"{ctx}.missing_count")
        for key in ("mean", "std", "median", "min", "max", "hit_eff_pct"):
            self.tracker.record(actual[key], expected[key], f"{ctx}.{key}")

    def _assert_region_equal(
        self, actual: Dict[str, Any], expected: Dict[str, Any], ctx: str
    ) -> None:
        for ikey in ("col_min", "col_max", "row_min", "row_max", "n_pixels", "n_dead_all_pulses"):
            self.assertEqual(int(actual[ikey]), int(expected[ikey]), f"{ctx}.{ikey}")

        # Full curve across ALL 51 charges
        self.assertEqual(len(actual["full_curve"]), len(expected["full_curve"]), f"{ctx}.full_curve.len")
        for k, (a_st, e_st) in enumerate(zip(actual["full_curve"], expected["full_curve"])):
            self._assert_step_equal(a_st, e_st, f"{ctx}.full_curve[{k}]")

        # Detailed at_charges (summary, 160-bin histograms, row & col profiles)
        self.assertEqual(len(actual["at_charges"]), len(expected["at_charges"]), f"{ctx}.at_charges.len")
        for qi, (a_ac, e_ac) in enumerate(zip(actual["at_charges"], expected["at_charges"])):
            qctx = f"{ctx}.at_charges[{qi}](k={e_ac['charge_idx']})"
            self._assert_step_equal(a_ac, e_ac, qctx)

            # Exact integer equality on all 160 histogram bins!
            self.assertEqual(len(a_ac["hist_counts"]), GT_HIST_BINS, f"{qctx}.hist_counts.len")
            self.assertEqual(a_ac["hist_counts"], e_ac["hist_counts"], f"{qctx}.hist_counts exact mismatch")

            # Histogram density normalization & bin-by-bin equality
            self.assertEqual(len(a_ac["hist_density"]), GT_HIST_BINS, f"{qctx}.hist_density.len")
            for b, (ad, ed) in enumerate(zip(a_ac["hist_density"], e_ac["hist_density"])):
                self.tracker.record(ad, ed, f"{qctx}.hist_density[{b}]")
            if sum(a_ac["hist_counts"]) > 0:
                area = sum(a_ac["hist_density"]) * GT_HIST_WIDTH
                self.assertAlmostEqual(area, 1.0, places=5, msg=f"{qctx}.hist_density area != 1.0")
            else:
                self.assertEqual(sum(a_ac["hist_density"]), 0.0, f"{qctx}.hist_density should be 0")

            # Row means
            self.assertEqual(len(a_ac["row_means"]), len(e_ac["row_means"]), f"{qctx}.row_means.len")
            for ri, (ar, er) in enumerate(zip(a_ac["row_means"], e_ac["row_means"])):
                self.tracker.record(ar, er, f"{qctx}.row_means[{ri}]")

            # Column means
            self.assertEqual(len(a_ac["col_means"]), len(e_ac["col_means"]), f"{qctx}.col_means.len")
            for ci, (ac_v, ec_v) in enumerate(zip(a_ac["col_means"], e_ac["col_means"])):
                self.tracker.record(ac_v, ec_v, f"{qctx}.col_means[{ci}]")

    def _assert_pairwise_equal(
        self, actual_pw: Dict[str, List[Dict[str, Any]]], expected_pw: Dict[str, List[Dict[str, Any]]], ctx: str
    ) -> None:
        self.assertEqual(set(actual_pw.keys()), set(expected_pw.keys()), f"{ctx}.pairwise keys")
        for qk, e_list in expected_pw.items():
            a_list = actual_pw[qk]
            self.assertEqual(len(a_list), len(e_list), f"{ctx}.pairwise[{qk}].len")
            for idx, (ap, ep) in enumerate(zip(a_list, e_list)):
                pctx = f"{ctx}.pairwise[{qk}][{idx}]({ep['region_a_id']}->{ep['region_b_id']})"
                self.assertEqual(ap["region_a_id"], ep["region_a_id"], pctx)
                self.assertEqual(ap["region_b_id"], ep["region_b_id"], pctx)
                for fkey in ("mean_a", "mean_b", "delta", "ratio", "pct_offset"):
                    self.tracker.record(ap[fkey], ep[fkey], f"{pctx}.{fkey}")

    def _load_over_http(self, root_path: Path) -> Dict[str, Any]:
        status, _, body = http_post_json(
            self.base_url, "/api/load", {"path": str(root_path), "force_rebuild": False}
        )
        self.assertEqual(status, 200)
        self.assertTrue(body["loaded"])
        return body

    # -----------------------------------------------------------------------
    # TEST 1: Scc7 Geometry, Coordinate Mapping & Exact 15 Dead Pixels
    # -----------------------------------------------------------------------

    def test_01_scc7_geometry_and_dead_pixels(self) -> None:
        gt = self.gt_scc7
        ds = self.ds_scc7

        # Ground truth sanity checks
        self.assertEqual(gt.n_cols, 400)
        self.assertEqual(gt.n_rows, 384)
        self.assertEqual(gt.total_pixels, 153600)
        self.assertEqual(gt.n_charges, 51)
        self.assertEqual(gt.min_vec_len, 1)
        self.assertEqual(gt.max_vec_len, 51)
        self.assertTrue(gt.is_plateau_compressed)
        self.assertEqual(gt.total_dead_pixels, 15)

        # Python ITKDataset geometry & dead pixels
        self.assertEqual(ds.n_cols, 400)
        self.assertEqual(ds.n_rows, 384)
        self.assertEqual(ds.n_charges, 51)
        self.assertTrue(ds.is_plateau_compressed)
        self.assertEqual(ds.total_dead_pixels, 15)
        self.assertEqual(ds.tot_zoh.shape, (51, 400, 384))
        self.assertEqual(ds.tot_raw.shape, (51, 400, 384))
        self.assertTrue(np.array_equal(ds.charges, gt.charges))

        info = ds.info()
        info_dead = sorted(
            (int(d["pixID"]), int(d["col"]), int(d["row"])) for d in info["dead_pixels_sample"]
        )
        self.assertEqual(info_dead, gt.dead_pixels, "ITKDataset.info() dead pixels mismatch!")

        # Check every single dead pixel coordinate formula pixID = col * 384 + row
        for pid, col, row in info_dead:
            self.assertEqual(col, pid // 384)
            self.assertEqual(row, pid % 384)
            self.assertEqual(pid, col * 384 + row)
            self.assertEqual(int(ds.dead_mask[col, row]), 1)

        # Live HTTP API: /api/discover, /api/load, /api/info, /api/dead_pixels
        st_disc, _, disc = http_get_json(self.base_url, "/api/discover")
        self.assertEqual(st_disc, 200)
        self.assertGreaterEqual(len(disc["files"]), 2)

        loaded_info = self._load_over_http(SCC7_ROOT)
        self.assertEqual(loaded_info["n_cols"], 400)
        self.assertEqual(loaded_info["n_rows"], 384)
        self.assertEqual(loaded_info["n_charges"], 51)
        self.assertEqual(loaded_info["total_dead_pixels"], 15)
        self.assertTrue(loaded_info["is_plateau_compressed"])

        st_info, _, api_info = http_get_json(self.base_url, "/api/info")
        self.assertEqual(st_info, 200)
        self.assertEqual(api_info["total_dead_pixels"], 15)

        st_dp, _, api_dp = http_get_json(self.base_url, "/api/dead_pixels")
        self.assertEqual(st_dp, 200)
        self.assertEqual(api_dp["count"], 15)
        http_dead = sorted(
            (int(d["pix_id"]), int(d["col"]), int(d["row"])) for d in api_dp["dead_pixels"]
        )
        self.assertEqual(http_dead, gt.dead_pixels, "HTTP /api/dead_pixels mismatch!")

    # -----------------------------------------------------------------------
    # TEST 2: Scc7 Physics Benchmarks @ 6,000 e- (Battaglia & 7th/8th Analysis)
    # -----------------------------------------------------------------------

    def test_02_scc7_physics_benchmarks_6000e(self) -> None:
        gt = self.gt_scc7
        ds = self.ds_scc7
        self._load_over_http(SCC7_ROOT)

        q6000 = gt.charge_index(6000.0)
        self.assertEqual(q6000, 16)
        self.assertAlmostEqual(float(gt.charges[q6000]), 6000.0, places=6)

        regions = [
            {"id": "whole", "name": "Whole Chip", "col_min": 0, "col_max": 399, "row_min": 0, "row_max": 383},
            {"id": "secA", "name": "Cols 0-249", "col_min": 0, "col_max": 249, "row_min": 0, "row_max": 383},
            {"id": "secB", "name": "Cols 250-399", "col_min": 250, "col_max": 399, "row_min": 0, "row_max": 383},
        ]

        # ---- Raw mode @ 6,000 e- ----
        gt_raw = gt.compare_regions(regions, [q6000], mode="raw", include_zero=False)
        w_raw = gt_raw["regions"][0]["at_charges"][0]
        a_raw = gt_raw["regions"][1]["at_charges"][0]
        b_raw = gt_raw["regions"][2]["at_charges"][0]

        # Independent GT vs Battaglia & Calib_mean_ToT_Columns_*.txt
        self.assertEqual(w_raw["active_count"], 135357)
        self.assertEqual(w_raw["missing_count"], 153600 - 135357)
        self.assertAlmostEqual(w_raw["mean"], 6.69472, delta=1e-4)
        self.assertAlmostEqual(a_raw["mean"], 6.4835297057753705, delta=1e-4)
        self.assertAlmostEqual(b_raw["mean"], 7.02572257342584, delta=1e-4)

        # Verify across C++ CLI, Python C++, Python NumPy, HTTP /api/compare_regions & /api/chip_summary
        cpp_raw = run_cpp_fast_stats(ds.cache_path, regions, [q6000], mode="raw", include_zero=False)
        py_cpp_raw = ds.compare_regions(regions, [q6000], mode="raw", include_zero=False, _force_numpy=False)
        py_np_raw = ds.compare_regions(regions, [q6000], mode="raw", include_zero=False, _force_numpy=True)
        _, _, http_raw = http_post_json(
            self.base_url,
            "/api/compare_regions",
            {"regions": regions, "charge_indices": [q6000], "mode": "raw", "include_zero": False},
        )
        _, _, http_sum_raw = http_get_json(
            self.base_url, f"/api/chip_summary?charge_idx={q6000}&mode=raw&include_zero=0"
        )

        self.assertEqual(py_cpp_raw["computed_by"], "cpp_o3")
        self.assertEqual(py_np_raw["computed_by"], "numpy")
        self.assertEqual(http_raw["computed_by"], "cpp_o3")

        for label, res in [
            ("scc7_6k_raw_cpp", cpp_raw),
            ("scc7_6k_raw_py_cpp", py_cpp_raw),
            ("scc7_6k_raw_py_np", py_np_raw),
            ("scc7_6k_raw_http", http_raw),
        ]:
            for ri in range(3):
                self._assert_region_equal(res["regions"][ri], gt_raw["regions"][ri], f"{label}.reg[{ri}]")
            if "pairwise" in res:
                self._assert_pairwise_equal(res["pairwise"], gt_raw["pairwise"], label)

        self.assertEqual(http_sum_raw["active_count"], 135357)
        self.assertAlmostEqual(http_sum_raw["mean"], 6.69472, delta=1e-4)
        self.tracker.record(http_sum_raw["mean"], w_raw["mean"], "scc7_6k_raw_chip_summary.mean")

        # ---- ZOH mode @ 6,000 e- ----
        gt_zoh = gt.compare_regions(regions, [q6000], mode="zoh", include_zero=False)
        w_zoh = gt_zoh["regions"][0]["at_charges"][0]
        self.assertEqual(w_zoh["active_count"], 153585)
        self.assertEqual(w_zoh["zero_count"], 15)
        self.assertEqual(w_zoh["missing_count"], 0)
        self.assertAlmostEqual(w_zoh["hit_eff_pct"], 100.0 * 153585 / 153600, places=5)
        self.assertAlmostEqual(w_zoh["hit_eff_pct"], 99.9902, delta=1e-4)
        self.assertAlmostEqual(w_zoh["mean"], 6.5757, delta=1e-4)

        cpp_zoh = run_cpp_fast_stats(ds.cache_path, regions, [q6000], mode="zoh", include_zero=False)
        py_cpp_zoh = ds.compare_regions(regions, [q6000], mode="zoh", include_zero=False, _force_numpy=False)
        py_np_zoh = ds.compare_regions(regions, [q6000], mode="zoh", include_zero=False, _force_numpy=True)
        _, _, http_zoh = http_post_json(
            self.base_url,
            "/api/compare_regions",
            {"regions": regions, "charge_indices": [q6000], "mode": "zoh", "include_zero": False},
        )
        _, _, http_sum_zoh = http_get_json(
            self.base_url, f"/api/chip_summary?charge_idx={q6000}&mode=zoh&include_zero=0"
        )

        for label, res in [
            ("scc7_6k_zoh_cpp", cpp_zoh),
            ("scc7_6k_zoh_py_cpp", py_cpp_zoh),
            ("scc7_6k_zoh_py_np", py_np_zoh),
            ("scc7_6k_zoh_http", http_zoh),
        ]:
            for ri in range(3):
                self._assert_region_equal(res["regions"][ri], gt_zoh["regions"][ri], f"{label}.reg[{ri}]")
            if "pairwise" in res:
                self._assert_pairwise_equal(res["pairwise"], gt_zoh["pairwise"], label)

        self.assertEqual(http_sum_zoh["active_count"], 153585)
        self.assertEqual(http_sum_zoh["n_dead_all_pulses"], 15)
        self.tracker.record(http_sum_zoh["mean"], w_zoh["mean"], "scc7_6k_zoh_chip_summary.mean")

    # -----------------------------------------------------------------------
    # TEST 3: Scc7 Arbitrary 6-Region Comparisons across 4 Charges, ZOH/Raw, IncZero
    # -----------------------------------------------------------------------

    def test_03_scc7_multiregion_cpp_numpy_http(self) -> None:
        gt = self.gt_scc7
        ds = self.ds_scc7
        self._load_over_http(SCC7_ROOT)

        dead_pid, dead_c, dead_r = gt.dead_pixels[0]
        self.assertEqual(dead_pid, 2059)

        regions = [
            {"id": "whole", "name": "Whole Chip", "col_min": 0, "col_max": 399, "row_min": 0, "row_max": 383},
            {"id": "secA", "name": "Cols 0-249", "col_min": 0, "col_max": 249, "row_min": 0, "row_max": 383},
            {"id": "secB", "name": "Cols 250-399", "col_min": 250, "col_max": 399, "row_min": 0, "row_max": 383},
            # 51 cols x 71 rows = 3,621 pixels (contains dead pixel (130,63) -> 3,620 active EVEN, 3,621 all ODD!)
            {"id": "box", "name": "Custom Box 100..150 x 50..120", "col_min": 100, "col_max": 150, "row_min": 50, "row_max": 120},
            # 2-pixel region with strictly distinct values to verify even-N midpoint median averaging
            {"id": "two_pix", "name": "2-Pixel Distinct (0..1, 0)", "col_min": 0, "col_max": 1, "row_min": 0, "row_max": 0},
            # 1-pixel active region (0, 0)
            {"id": "pix_active", "name": "1-Pixel Active (0,0)", "col_min": 0, "col_max": 0, "row_min": 0, "row_max": 0},
            # 1-pixel permanently dead region (pixID=2059)
            {"id": "pix_dead", "name": f"1-Pixel Dead ({dead_c},{dead_r})", "col_min": dead_c, "col_max": dead_c, "row_min": dead_r, "row_max": dead_r},
        ]

        q_indices = [
            gt.charge_index(1500.0),
            gt.charge_index(6000.0),
            gt.charge_index(18000.0),
            gt.charge_index(33000.0),
        ]

        # Confirm we exercise BOTH odd and even N in median calculations (incl. distinct 2-element midpoint)
        whole_n_zoh_6k = gt.step_stats(0, 399, 0, 383, q_indices[1], "zoh", False)["active_count"]
        box_n_zoh_6k = gt.step_stats(100, 150, 50, 120, q_indices[1], "zoh", False)["active_count"]
        self.assertEqual(whole_n_zoh_6k % 2, 1, "Expected odd active count in whole chip (153,585) for odd-median test")
        self.assertEqual(box_n_zoh_6k, 3620, "Custom box 100..150 x 50..120 contains 1 dead pixel (130,63) -> 3620 active (even)")
        two_vals = sorted([float(gt.tot_zoh_f64[q_indices[1], 0, 0]), float(gt.tot_zoh_f64[q_indices[1], 1, 0])])
        self.assertNotEqual(two_vals[0], two_vals[1], "Expected distinct values in 2-pixel region for midpoint median test")

        for mode in ("zoh", "raw"):
            for include_zero in (False, True):
                tag = f"scc7_{mode}_inc0={int(include_zero)}"
                gt_res = gt.compare_regions(regions, q_indices, mode=mode, include_zero=include_zero)

                cpp_res = run_cpp_fast_stats(ds.cache_path, regions, q_indices, mode=mode, include_zero=include_zero)
                py_cpp = ds.compare_regions(regions, q_indices, mode=mode, include_zero=include_zero, _force_numpy=False)
                py_np = ds.compare_regions(regions, q_indices, mode=mode, include_zero=include_zero, _force_numpy=True)
                _, _, http_res = http_post_json(
                    self.base_url,
                    "/api/compare_regions",
                    {
                        "regions": regions,
                        "charge_indices": q_indices,
                        "mode": mode,
                        "include_zero": include_zero,
                    },
                )

                self.assertEqual(py_cpp["computed_by"], "cpp_o3")
                self.assertEqual(py_np["computed_by"], "numpy")
                self.assertEqual(http_res["computed_by"], "cpp_o3")

                for src_name, res in [
                    (f"{tag}.cpp_exe", cpp_res),
                    (f"{tag}.py_cpp", py_cpp),
                    (f"{tag}.py_np", py_np),
                    (f"{tag}.http", http_res),
                ]:
                    self.assertEqual(len(res["regions"]), len(regions))
                    for ri in range(len(regions)):
                        self._assert_region_equal(res["regions"][ri], gt_res["regions"][ri], f"{src_name}.reg[{ri}]")
                    if "pairwise" in res:
                        self._assert_pairwise_equal(res["pairwise"], gt_res["pairwise"], src_name)

    # -----------------------------------------------------------------------
    # TEST 4: Scc7 inspect_pixels (Boundaries, Plateau-Deduplicated, Dead, Delta & Z-score)
    # -----------------------------------------------------------------------

    def test_04_scc7_inspect_pixels(self) -> None:
        gt = self.gt_scc7
        ds = self.ds_scc7
        self._load_over_http(SCC7_ROOT)

        q_1000 = gt.charge_index(1000.0)
        q_6000 = gt.charge_index(6000.0)
        q_32000 = gt.charge_index(32000.0)
        q_33000 = gt.charge_index(33000.0)
        q_indices = [q_1000, q_6000, q_32000, q_33000]

        # Confirm pixID=0 is plateau-deduplicated at 32000 e- in raw GT!
        self.assertTrue(np.isnan(gt.tot_raw_f64[q_32000, 0, 0]), "GT check: pixID=0 must be NaN at 32000e- in Raw")
        self.assertAlmostEqual(float(gt.tot_zoh_f64[q_32000, 0, 0]), 11.0, places=6)

        # Confirm pixID=2059 (col=5, row=139) is permanently dead in GT!
        self.assertEqual(int(gt.dead_mask[5, 139]), 1)

        pixels_req = [
            {"col": 0, "row": 0},       # pixID=0 (boundary + plateau-dedup at 32000e-)
            {"col": 249, "row": 383},   # pixID=95999 (SecA upper boundary)
            {"col": 250, "row": 0},     # pixID=96000 (SecB lower boundary)
            {"col": 399, "row": 383},   # pixID=153599 (chip upper corner)
            {"pixID": 2059},            # col=5, row=139 (permanently dead, queried by pixID!)
        ]
        expected_coords = [
            (0, 0, 0),
            (95999, 249, 383),
            (96000, 250, 0),
            (153599, 399, 383),
            (2059, 5, 139),
        ]

        regions = [
            {"id": "secA", "name": "Cols 0-249", "col_min": 0, "col_max": 249, "row_min": 0, "row_max": 383},
            {"id": "secB", "name": "Cols 250-399", "col_min": 250, "col_max": 399, "row_min": 0, "row_max": 383},
            {"id": "single0", "name": "Single (0,0)", "col_min": 0, "col_max": 0, "row_min": 0, "row_max": 0},
            {"id": "singleDead", "name": "Single Dead", "col_min": 5, "col_max": 5, "row_min": 139, "row_max": 139},
        ]

        for mode in ("zoh", "raw"):
            # Ground truth chip & region stats
            whole_gt = gt.region_stats(
                {"col_min": 0, "col_max": 399, "row_min": 0, "row_max": 383},
                q_indices,
                mode=mode,
                include_zero=False,
            )
            regs_gt = [
                gt.region_stats(r, q_indices, mode=mode, include_zero=False) for r in regions
            ]

            py_res = ds.inspect_pixels(
                pixels=pixels_req, charge_indices=q_indices, regions=regions, mode=mode, include_zero=False
            )
            st, _, http_res = http_post_json(
                self.base_url,
                "/api/inspect_pixels",
                {
                    "pixels": pixels_req,
                    "charge_indices": q_indices,
                    "regions": regions,
                    "mode": mode,
                    "include_zero": False,
                },
            )
            self.assertEqual(st, 200)

            for src_name, res in [(f"inspect_{mode}_py", py_res), (f"inspect_{mode}_http", http_res)]:
                self.assertEqual(len(res["pixels"]), len(expected_coords))
                for p_idx, (pid, col, row) in enumerate(expected_coords):
                    px = res["pixels"][p_idx]
                    pctx = f"{src_name}.pix[{pid}]({col},{row})"
                    self.assertEqual(px["pixID"], pid, pctx)
                    self.assertEqual(px["col"], col, pctx)
                    self.assertEqual(px["row"], row, pctx)

                    exp_dead = bool(gt.dead_mask[col, row] != 0)
                    self.assertEqual(px["is_dead_all_pulses"], exp_dead, pctx)

                    exp_lc = None if np.isnan(gt.least_charge_f32[col, row]) else float(gt.least_charge_f32[col, row])
                    self.tracker.record(px["least_charge"], exp_lc, f"{pctx}.least_charge")

                    # Check full 51-step ZOH and Raw curves
                    self.assertEqual(len(px["full_curve_zoh"]), 51)
                    self.assertEqual(len(px["full_curve_raw"]), 51)
                    for k in range(51):
                        ez = float(gt.tot_zoh_f64[k, col, row])
                        er = None if np.isnan(gt.tot_raw_f64[k, col, row]) else float(gt.tot_raw_f64[k, col, row])
                        self.tracker.record(px["full_curve_zoh"][k], ez, f"{pctx}.curve_zoh[{k}]")
                        self.tracker.record(px["full_curve_raw"][k], er, f"{pctx}.curve_raw[{k}]")

                    # Explicit check on plateau-deduplicated pixID=0 @ 32000 e-
                    if pid == 0:
                        st32 = px["at_charges"][2]
                        self.assertEqual(st32["charge_idx"], q_32000)
                        self.assertIsNone(st32["tot_raw"], f"{pctx}: 32000e- raw must be None")
                        self.assertAlmostEqual(st32["tot_zoh"], 11.0, places=6)
                        if mode == "raw":
                            self.assertIsNone(st32["tot"])
                            self.assertIsNone(st32["chip_delta"])
                            self.assertIsNone(st32["chip_zscore"])
                        else:
                            self.assertAlmostEqual(st32["tot"], 11.0, places=6)

                    # Explicit check on permanently dead pixID=2059
                    if pid == 2059:
                        self.assertTrue(px["is_dead_all_pulses"])
                        self.assertIsNone(px["least_charge"])
                        self.assertEqual(px["at_charges"][0]["tot_raw"], 0.0)
                        self.assertIsNone(px["at_charges"][1]["tot_raw"])
                        self.assertEqual(px["at_charges"][1]["tot_zoh"], 0.0)

                    # Check chip & region delta and z-score for every requested charge
                    for q_pos, k in enumerate(q_indices):
                        ac = px["at_charges"][q_pos]
                        qctx = f"{pctx}.q[{k}]"
                        ez = float(gt.tot_zoh_f64[k, col, row])
                        er = None if np.isnan(gt.tot_raw_f64[k, col, row]) else float(gt.tot_raw_f64[k, col, row])
                        etot = ez if mode == "zoh" else er
                        self.tracker.record(ac["tot"], etot, f"{qctx}.tot")
                        self.tracker.record(ac["tot_zoh"], ez, f"{qctx}.tot_zoh")
                        self.tracker.record(ac["tot_raw"], er, f"{qctx}.tot_raw")

                        cm = whole_gt["at_charges"][q_pos]["mean"]
                        cs = whole_gt["at_charges"][q_pos]["std"]
                        ec_delta = (etot - cm) if (etot is not None and cm is not None) else None
                        ec_z = (ec_delta / cs) if (ec_delta is not None and cs is not None and cs > 0.0) else None
                        self.tracker.record(ac["chip_mean"], cm, f"{qctx}.chip_mean")
                        self.tracker.record(ac["chip_std"], cs, f"{qctx}.chip_std")
                        self.tracker.record(ac["chip_delta"], ec_delta, f"{qctx}.chip_delta")
                        self.tracker.record(ac["chip_zscore"], ec_z, f"{qctx}.chip_zscore")

                        self.assertEqual(len(ac["regions"]), len(regions))
                        for r_i, (r_spec, r_gt) in enumerate(zip(regions, regs_gt)):
                            rc = ac["regions"][r_i]
                            rctx = f"{qctx}.reg[{r_spec['id']}]"
                            exp_in = (
                                r_spec["col_min"] <= col <= r_spec["col_max"]
                                and r_spec["row_min"] <= row <= r_spec["row_max"]
                            )
                            self.assertEqual(rc["in_region"], exp_in, rctx)
                            rm = r_gt["at_charges"][q_pos]["mean"]
                            rs = r_gt["at_charges"][q_pos]["std"]
                            er_delta = (etot - rm) if (etot is not None and rm is not None) else None
                            er_z = (er_delta / rs) if (er_delta is not None and rs is not None and rs > 0.0) else None
                            self.tracker.record(rc["region_mean"], rm, f"{rctx}.region_mean")
                            self.tracker.record(rc["region_std"], rs, f"{rctx}.region_std")
                            self.tracker.record(rc["delta"], er_delta, f"{rctx}.delta")
                            self.tracker.record(rc["zscore"], er_z, f"{rctx}.zscore")

    # -----------------------------------------------------------------------
    # TEST 5: Scc46 Geometry, 3,615 Dead Pixels, 6k e- Benchmarks & ZOH == Raw
    # -----------------------------------------------------------------------

    def test_05_scc46_geometry_dead_and_benchmarks(self) -> None:
        gt = self.gt_scc46
        ds = self.ds_scc46

        # Ground truth checks
        self.assertEqual(gt.n_cols, 400)
        self.assertEqual(gt.n_rows, 384)
        self.assertEqual(gt.n_charges, 51)
        self.assertEqual(gt.min_vec_len, 51)
        self.assertEqual(gt.max_vec_len, 51)
        self.assertFalse(gt.is_plateau_compressed)
        self.assertEqual(gt.total_dead_pixels, 3615)

        # Verify ZOH == Raw everywhere on Scc46 (zero NaN / zero missing anywhere)
        self.assertFalse(np.isnan(gt.tot_raw_f64).any(), "Scc46 raw GT must have zero NaNs")
        self.assertTrue(np.array_equal(gt.tot_zoh_f32, gt.tot_raw_f32), "Scc46 GT ZOH != Raw")
        self.assertFalse(np.isnan(ds.tot_raw).any(), "Scc46 ITKDataset tot_raw must have zero NaNs")
        self.assertTrue(np.array_equal(ds.tot_zoh, ds.tot_raw), "Scc46 ITKDataset tot_zoh != tot_raw")

        # Verify Python ITKDataset dead pixels (all 3,615 exact!)
        self.assertEqual(ds.total_dead_pixels, 3615)
        self.assertFalse(ds.is_plateau_compressed)
        self.assertTrue(np.array_equal(ds.dead_mask, gt.dead_mask))

        # Load Scc46 over HTTP & verify all 3,615 dead pixels via /api/dead_pixels
        info_http = self._load_over_http(SCC46_ROOT)
        self.assertEqual(info_http["total_dead_pixels"], 3615)
        self.assertFalse(info_http["is_plateau_compressed"])

        st_dp, _, api_dp = http_get_json(self.base_url, "/api/dead_pixels")
        self.assertEqual(st_dp, 200)
        self.assertEqual(api_dp["count"], 3615)
        http_dead = sorted(
            (int(d["pix_id"]), int(d["col"]), int(d["row"])) for d in api_dp["dead_pixels"]
        )
        self.assertEqual(http_dead, gt.dead_pixels, "Scc46 HTTP /api/dead_pixels mismatch!")

        # Benchmarks @ 6,000 e- (idx=16) matching Eighth Analysis/README.md
        q6000 = gt.charge_index(6000.0)
        self.assertEqual(q6000, 16)

        gt_active = gt.step_stats(0, 399, 0, 383, q6000, mode="zoh", include_zero=False)
        gt_all = gt.step_stats(0, 399, 0, 383, q6000, mode="zoh", include_zero=True)

        self.assertEqual(gt_active["zero_count"], 5734)
        self.assertEqual(gt_active["active_count"], 147866)
        self.assertEqual(gt_active["missing_count"], 0)
        self.assertEqual(gt_active["active_count"] + gt_active["zero_count"], 153600)
        # Exact ground truth vs Eighth Analysis/README.md (6.97 BC active, 6.71 BC all-pixel)
        self.assertAlmostEqual(gt_active["mean"], 6.967844262720565, delta=1e-4)
        self.assertEqual(round(gt_active["mean"], 2), 6.97)
        self.assertAlmostEqual(gt_all["mean"], 6.707729555673431, delta=1e-4)
        self.assertEqual(round(gt_all["mean"], 2), 6.71)

        # Verify ZOH and Raw give identical results across C++, NumPy, HTTP on both include_zero settings
        whole_reg = [{"id": "whole", "name": "Whole Chip", "col_min": 0, "col_max": 399, "row_min": 0, "row_max": 383}]
        for inc_z, gt_expected in [(False, gt_active), (True, gt_all)]:
            res_zoh_cpp = run_cpp_fast_stats(ds.cache_path, whole_reg, [q6000], mode="zoh", include_zero=inc_z)
            res_raw_cpp = run_cpp_fast_stats(ds.cache_path, whole_reg, [q6000], mode="raw", include_zero=inc_z)
            _, _, sum_zoh = http_get_json(
                self.base_url, f"/api/chip_summary?charge_idx={q6000}&mode=zoh&include_zero={int(inc_z)}"
            )
            _, _, sum_raw = http_get_json(
                self.base_url, f"/api/chip_summary?charge_idx={q6000}&mode=raw&include_zero={int(inc_z)}"
            )
            self._assert_step_equal(res_zoh_cpp["regions"][0]["at_charges"][0], gt_expected, f"scc46_6k_zoh_cpp_inc0={int(inc_z)}")
            self._assert_step_equal(res_raw_cpp["regions"][0]["at_charges"][0], gt_expected, f"scc46_6k_raw_cpp_inc0={int(inc_z)}")
            self._assert_step_equal(sum_zoh, gt_expected, f"scc46_6k_zoh_http_inc0={int(inc_z)}")
            self._assert_step_equal(sum_raw, gt_expected, f"scc46_6k_raw_http_inc0={int(inc_z)}")

            # Verify zero missing_count across ALL 51 steps of full_curve
            for step in res_raw_cpp["regions"][0]["full_curve"]:
                self.assertEqual(step["missing_count"], 0)

    # -----------------------------------------------------------------------
    # TEST 6: Scc46 4 Anatomical Irradiation Row Zones
    # -----------------------------------------------------------------------

    def test_06_scc46_anatomical_row_zones(self) -> None:
        gt = self.gt_scc46
        ds = self.ds_scc46
        self._load_over_http(SCC46_ROOT)

        zones = [
            {"id": "z1", "name": "Zone 1 (Rows 0-129)", "col_min": 0, "col_max": 399, "row_min": 0, "row_max": 129},
            {"id": "z2", "name": "Zone 2 (Rows 130-179)", "col_min": 0, "col_max": 399, "row_min": 130, "row_max": 179},
            {"id": "z3", "name": "Zone 3 (Rows 180-330)", "col_min": 0, "col_max": 399, "row_min": 180, "row_max": 330},
            {"id": "z4", "name": "Zone 4 (Rows 331-383)", "col_min": 0, "col_max": 399, "row_min": 331, "row_max": 383},
        ]
        # Verify complete non-overlapping partition of all 384 rows -> 153,600 pixels
        self.assertEqual(
            sum((z["col_max"] - z["col_min"] + 1) * (z["row_max"] - z["row_min"] + 1) for z in zones),
            153600,
        )

        q_indices = [
            gt.charge_index(1500.0),
            gt.charge_index(6000.0),
            gt.charge_index(18000.0),
            gt.charge_index(33000.0),
        ]

        for include_zero in (False, True):
            tag = f"scc46_zones_inc0={int(include_zero)}"
            gt_res = gt.compare_regions(zones, q_indices, mode="zoh", include_zero=include_zero)

            cpp_zoh = run_cpp_fast_stats(ds.cache_path, zones, q_indices, mode="zoh", include_zero=include_zero)
            cpp_raw = run_cpp_fast_stats(ds.cache_path, zones, q_indices, mode="raw", include_zero=include_zero)
            py_cpp = ds.compare_regions(zones, q_indices, mode="zoh", include_zero=include_zero, _force_numpy=False)
            py_np = ds.compare_regions(zones, q_indices, mode="zoh", include_zero=include_zero, _force_numpy=True)
            _, _, http_res = http_post_json(
                self.base_url,
                "/api/compare_regions",
                {
                    "regions": zones,
                    "charge_indices": q_indices,
                    "mode": "zoh",
                    "include_zero": include_zero,
                },
            )

            # Verify zone dead pixels sum to exactly 3,615
            self.assertEqual(sum(r["n_dead_all_pulses"] for r in gt_res["regions"]), 3615)

            for src_name, res in [
                (f"{tag}.cpp_zoh", cpp_zoh),
                (f"{tag}.cpp_raw", cpp_raw),
                (f"{tag}.py_cpp", py_cpp),
                (f"{tag}.py_np", py_np),
                (f"{tag}.http", http_res),
            ]:
                for ri in range(4):
                    self._assert_region_equal(res["regions"][ri], gt_res["regions"][ri], f"{src_name}.zone[{ri}]")
                if "pairwise" in res:
                    self._assert_pairwise_equal(res["pairwise"], gt_res["pairwise"], src_name)

    # -----------------------------------------------------------------------
    # TEST 7: Binary Endpoints Bit-for-Bit Verification (Scc7 & Scc46)
    # -----------------------------------------------------------------------

    def _assert_f32_bit_exact(self, actual: np.ndarray, expected: np.ndarray, label: str) -> None:
        self.assertEqual(actual.shape, expected.shape, f"{label} shape mismatch")
        self.assertEqual(actual.dtype, np.dtype("<f4"), f"{label} dtype mismatch")
        self.assertTrue(
            np.array_equal(actual, expected, equal_nan=True),
            f"{label}: Float32 array values/NaNs differ from independent ground truth!",
        )
        # Strict IEEE-754 uint32 bit-level equality on all non-NaN entries
        valid = ~np.isnan(expected)
        actual_bits = actual.view(np.uint32)[valid]
        expected_bits = expected.view(np.uint32)[valid]
        self.assertTrue(
            np.array_equal(actual_bits, expected_bits),
            f"{label}: IEEE-754 Float32 bit representation differs on non-NaN pixels!",
        )

    def test_07_binary_endpoints_bit_for_bit(self) -> None:
        for ds_label, root_path, gt in [
            ("scc7", SCC7_ROOT, self.gt_scc7),
            ("scc46", SCC46_ROOT, self.gt_scc46),
        ]:
            self._load_over_http(root_path)
            q16 = 16

            # 1) /api/chip_map?charge_idx=16&mode=zoh
            st, hdrs, raw_bytes = http_get_bytes(self.base_url, f"/api/chip_map?charge_idx={q16}&mode=zoh")
            self.assertEqual(st, 200)
            self.assertEqual(hdrs.get("X-Cols"), "400")
            self.assertEqual(hdrs.get("X-Rows"), "384")
            self.assertEqual(hdrs.get("X-Mode"), "zoh")
            self.assertEqual(len(raw_bytes), GT_TOTAL_PIXELS * 4)
            arr_zoh = np.frombuffer(raw_bytes, dtype="<f4").reshape((400, 384))
            self._assert_f32_bit_exact(arr_zoh, gt.tot_zoh_f32[q16], f"{ds_label}_chip_map_zoh_q16")

            # 2) /api/chip_map?charge_idx=16&mode=raw
            st, hdrs, raw_bytes = http_get_bytes(self.base_url, f"/api/chip_map?charge_idx={q16}&mode=raw")
            self.assertEqual(st, 200)
            self.assertEqual(hdrs.get("X-Cols"), "400")
            self.assertEqual(hdrs.get("X-Rows"), "384")
            self.assertEqual(hdrs.get("X-Mode"), "raw")
            self.assertEqual(len(raw_bytes), GT_TOTAL_PIXELS * 4)
            arr_raw = np.frombuffer(raw_bytes, dtype="<f4").reshape((400, 384))
            self._assert_f32_bit_exact(arr_raw, gt.tot_raw_f32[q16], f"{ds_label}_chip_map_raw_q16")

            # 3) /api/least_charge
            st, hdrs, raw_bytes = http_get_bytes(self.base_url, "/api/least_charge")
            self.assertEqual(st, 200)
            self.assertEqual(hdrs.get("X-Cols"), "400")
            self.assertEqual(hdrs.get("X-Rows"), "384")
            self.assertEqual(len(raw_bytes), GT_TOTAL_PIXELS * 4)
            arr_lc = np.frombuffer(raw_bytes, dtype="<f4").reshape((400, 384))
            self._assert_f32_bit_exact(arr_lc, gt.least_charge_f32, f"{ds_label}_least_charge")

            # 4) /api/dead_mask
            st, hdrs, raw_bytes = http_get_bytes(self.base_url, "/api/dead_mask")
            self.assertEqual(st, 200)
            self.assertEqual(hdrs.get("X-Cols"), "400")
            self.assertEqual(hdrs.get("X-Rows"), "384")
            self.assertEqual(int(hdrs.get("X-Dead-Count", "-1")), gt.total_dead_pixels)
            self.assertEqual(len(raw_bytes), GT_TOTAL_PIXELS)
            arr_dm = np.frombuffer(raw_bytes, dtype=np.uint8).reshape((400, 384))
            self.assertTrue(
                np.array_equal(arr_dm, gt.dead_mask),
                f"{ds_label}_dead_mask: bit-for-bit Uint8 mismatch!",
            )

    # -----------------------------------------------------------------------
    # TEST 8: Export Endpoints & Full Codebase Zero-Fit Audit
    # -----------------------------------------------------------------------

    def test_08_exports_and_zero_fit_audit(self) -> None:
        # Check static index.html serves cleanly
        st_idx, _, idx_bytes = http_get_bytes(self.base_url, "/")
        self.assertEqual(st_idx, 200)
        self.assertIn(b"<!DOCTYPE html>", idx_bytes)

        self._load_over_http(SCC7_ROOT)
        gt = self.gt_scc7
        q6000 = gt.charge_index(6000.0)
        regions = [
            {"id": "secA", "name": "Cols 0-249", "col_min": 0, "col_max": 249, "row_min": 0, "row_max": 383},
            {"id": "secB", "name": "Cols 250-399", "col_min": 250, "col_max": 399, "row_min": 0, "row_max": 383},
        ]
        pixels = [{"col": 0, "row": 0}, {"pixID": 2059}]

        # 1) /api/export_root_macro
        st_m, _, macro_resp = http_post_json(
            self.base_url,
            "/api/export_root_macro",
            {
                "charge_indices": [q6000],
                "regions": regions,
                "pixels": pixels,
                "mode": "zoh",
                "include_zero": False,
            },
        )
        self.assertEqual(st_m, 200)
        self.assertTrue(macro_resp["filename"].endswith(".C"))
        code = macro_resp["code"]
        self.assertGreater(len(code), 500)
        self.assertIn("Cols 0-249", code)
        self.assertIn("Cols 250-399", code)
        self.assertIn("2059", code)
        self.assertIn("CalibrationTree", code)

        # Zero fit tokens inside exported ROOT macro!
        forbidden_patterns = [
            (r"\bTF1\b", "TF1"),
            (r"\bcurve_fit\b", "curve_fit"),
            (r"\bpolyfit\b", "polyfit"),
            (r"->\s*Fit\s*\(", "->Fit("),
            (r"\.\s*Fit\s*\(", ".Fit("),
            (r"\bleast_squares\b", "least_squares"),
        ]
        for pat, desc in forbidden_patterns:
            self.assertIsNone(
                re.search(pat, code),
                f"Forbidden fit pattern '{desc}' found in exported ROOT macro!",
            )

        # 2) /api/export_csv
        st_c, hdrs_c, csv_bytes = http_post_bytes(
            self.base_url,
            "/api/export_csv",
            {
                "charge_indices": [q6000],
                "regions": regions,
                "pixels": pixels,
                "mode": "raw",
                "include_zero": False,
            },
        )
        self.assertEqual(st_c, 200)
        self.assertIn("text/csv", hdrs_c.get("Content-Type", ""))
        csv_text = csv_bytes.decode("utf-8")
        rows = list(csv.reader(io.StringIO(csv_text)))
        flat_text = "\n".join(",".join(r) for r in rows)
        self.assertIn("[REGION_COMPARISON]", flat_text)
        self.assertIn("[PAIRWISE_DIFFERENCES]", flat_text)
        self.assertIn("[PINNED_PIXELS]", flat_text)

        # Parse CSV numbers and verify against independent GT (Scc7 Raw @ 6000 e-)
        gt_raw = gt.compare_regions(regions, [q6000], mode="raw", include_zero=False)
        gt_means = {
            "Cols 0-249": gt_raw["regions"][0]["at_charges"][0]["mean"],
            "Cols 250-399": gt_raw["regions"][1]["at_charges"][0]["mean"],
        }
        found_csv_regions: Dict[str, float] = {}
        in_reg_sec = False
        for r in rows:
            if not r:
                in_reg_sec = False
                continue
            if r[0] == "[REGION_COMPARISON]":
                in_reg_sec = True
                continue
            if in_reg_sec and r[0] != "charge_idx" and len(r) >= 12:
                found_csv_regions[r[2]] = float(r[11])

        self.assertEqual(set(found_csv_regions.keys()), set(gt_means.keys()))
        for rname, gt_m in gt_means.items():
            self.tracker.record(found_csv_regions[rname], gt_m, f"export_csv.{rname}.mean")

        # 3) Full Codebase Zero-Fit Audit across ALL source files in ITK App
        source_exts = {".cpp", ".h", ".c", ".py", ".js", ".html", ".css"}
        self_path = Path(__file__).resolve()
        violations: List[str] = []
        scanned_files = 0

        for path in sorted(APP_DIR.rglob("*")):
            if not path.is_file():
                continue
            if path.resolve() == self_path:
                continue
            if any(part.startswith(".") or part == "__pycache__" for part in path.relative_to(APP_DIR).parts):
                continue
            if path.suffix.lower() not in source_exts:
                continue
            scanned_files += 1
            text = path.read_text(encoding="utf-8", errors="ignore")
            for lineno, line in enumerate(text.splitlines(), start=1):
                for pat, desc in forbidden_patterns:
                    if re.search(pat, line):
                        violations.append(f"{path.relative_to(APP_DIR)}:{lineno} [{desc}]: {line.strip()}")

        self.assertGreater(scanned_files, 5, "Expected to scan ITK App source files")
        self.assertEqual(
            violations,
            [],
            f"ZERO-FIT AUDIT FAILED! Found {len(violations)} violation(s):\n" + "\n".join(violations),
        )
        print(f"\n[Zero-Fit Audit] Scanned {scanned_files} source files in ITK App -> 0 fit functions found.")


if __name__ == "__main__":
    loader = unittest.TestLoader()
    suite = loader.loadTestsFromTestCase(TestITKAppMathVerification)
    runner = unittest.TextTestRunner(verbosity=2)
    result = runner.run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
