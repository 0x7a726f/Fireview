"""
Local Threaded HTTP Server for ATLAS ITkPixV2 Masterboard (`backend/server.py`).

Uses Python's standard library `ThreadingHTTPServer` (zero extra web framework
dependencies), serves the 100% offline frontend from `frontend/`, and exposes
REST + raw binary Float32/Uint8 endpoints backed by `backend.root_engine`.

STRICTLY ZERO FIT FUNCTIONS anywhere in endpoints or exports.
"""

from __future__ import annotations

import csv
import email.parser
import email.policy
import io
import json
import math
import mimetypes
import os
import re
import socket
import subprocess
import sys
import threading
import time
import traceback
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple
from urllib.parse import parse_qs, unquote, urlparse

import numpy as np

APP_DIR = Path(__file__).resolve().parent.parent
FRONTEND_DIR = APP_DIR / "frontend"
CACHE_DIR = APP_DIR / ".itk_cache"
UPLOADS_DIR = CACHE_DIR / "uploads"
RECENT_FILES_JSON = CACHE_DIR / "recent_files.json"

N_COLS_DEFAULT = 400
N_ROWS_DEFAULT = 384


# ---------------------------------------------------------------------------
# Thread-safe application state
# ---------------------------------------------------------------------------

class AppState:
    def __init__(self) -> None:
        self.lock = threading.RLock()
        self.dataset: Any = None
        self.active_path: Optional[str] = None
        self.load_time_ms: float = 0.0
        self.recent_files: List[str] = self._load_recent()

    def _load_recent(self) -> List[str]:
        try:
            if RECENT_FILES_JSON.is_file():
                data = json.loads(RECENT_FILES_JSON.read_text(encoding="utf-8"))
                if isinstance(data, list):
                    return [str(p) for p in data if isinstance(p, str)]
        except Exception:
            pass
        return []

    def _save_recent(self) -> None:
        try:
            CACHE_DIR.mkdir(parents=True, exist_ok=True)
            RECENT_FILES_JSON.write_text(
                json.dumps(self.recent_files[:20], indent=2), encoding="utf-8"
            )
        except Exception:
            pass

    def add_recent(self, path: str) -> None:
        resolved = str(Path(path).resolve())
        with self.lock:
            self.recent_files = [p for p in self.recent_files if p != resolved]
            self.recent_files.insert(0, resolved)
            self.recent_files = self.recent_files[:20]
            self._save_recent()


STATE = AppState()


# ---------------------------------------------------------------------------
# JSON & data helpers
# ---------------------------------------------------------------------------

def sanitize_json(obj: Any) -> Any:
    """Recursively convert numpy types and NaN/Inf floats into strict JSON."""
    if obj is None or isinstance(obj, (bool, str)):
        return obj
    if isinstance(obj, (int, np.integer)):
        return int(obj)
    if isinstance(obj, (float, np.floating)):
        v = float(obj)
        return None if (math.isnan(v) or math.isinf(v)) else v
    if isinstance(obj, np.ndarray):
        return sanitize_json(obj.tolist())
    if isinstance(obj, dict):
        return {str(k): sanitize_json(v) for k, v in obj.items()}
    if isinstance(obj, (list, tuple)):
        return [sanitize_json(x) for x in obj]
    return str(obj)


def dumps_strict_json(obj: Any) -> bytes:
    return json.dumps(
        sanitize_json(obj), allow_nan=False, separators=(",", ":")
    ).encode("utf-8")


def _parse_bool(val: Any, default: bool = False) -> bool:
    if isinstance(val, bool):
        return val
    if val is None:
        return default
    s = str(val).strip().lower()
    if s in ("1", "true", "yes", "y", "on"):
        return True
    if s in ("0", "false", "no", "n", "off"):
        return False
    return default


def _sanitize_filename(name: str) -> str:
    base = Path(name).name
    cleaned = re.sub(r"[^A-Za-z0-9._-]+", "_", base).strip("._")
    if not cleaned:
        cleaned = f"upload_{int(time.time())}.root"
    if not cleaned.lower().endswith(".root"):
        cleaned += ".root"
    return cleaned


def _get_dataset_info(ds: Any, load_time_ms: float) -> Dict[str, Any]:
    info = dict(ds.info()) if hasattr(ds, "info") else {}
    info["loaded"] = True
    info["load_time_ms"] = round(float(info.get("load_time_ms", load_time_ms)), 2)
    if "engine" not in info:
        eng = str(info.get("engine_used", "uproot"))
        if info.get("cpp_accel"):
            info["engine"] = f"C++ -O3 / {eng}"
        else:
            info["engine"] = eng
    if "n_cols" not in info:
        info["n_cols"] = int(getattr(ds, "n_cols", N_COLS_DEFAULT))
    if "n_rows" not in info:
        info["n_rows"] = int(getattr(ds, "n_rows", N_ROWS_DEFAULT))
    if "charges" not in info and hasattr(ds, "charges"):
        info["charges"] = [float(c) for c in ds.charges]
    if "n_charges" not in info:
        info["n_charges"] = len(info.get("charges", []))
    if "path" not in info and STATE.active_path:
        info["path"] = STATE.active_path
    if "filename" not in info and info.get("path"):
        info["filename"] = Path(info["path"]).name
    return sanitize_json(info)


# ---------------------------------------------------------------------------
# Discovery, Loading, Native OS File Dialog
# ---------------------------------------------------------------------------

def discover_root_files() -> List[Dict[str, Any]]:
    """Find .root files in workspace, app directory, uploads, and recents."""
    candidates: List[Tuple[Path, str]] = []
    search_locations = [
        (APP_DIR.parent, "workspace"),
        (APP_DIR, "app"),
        (Path.cwd(), "cwd"),
        (UPLOADS_DIR, "uploads"),
    ]
    for folder, source in search_locations:
        try:
            if folder.is_dir():
                for p in sorted(folder.glob("*.root")):
                    if p.is_file():
                        candidates.append((p.resolve(), source))
        except Exception:
            pass

    with STATE.lock:
        recent_copy = list(STATE.recent_files)
        active_resolved = (
            str(Path(STATE.active_path).resolve()) if STATE.active_path else None
        )

    for rp in recent_copy:
        p = Path(rp)
        if p.is_file():
            candidates.append((p.resolve(), "recent"))

    seen = set()
    results: List[Dict[str, Any]] = []
    for p, source in candidates:
        key = str(p).lower() if sys.platform == "win32" else str(p)
        if key in seen:
            continue
        seen.add(key)
        try:
            st = p.stat()
            size_mb = round(st.st_size / (1024.0 * 1024.0), 2)
            mtime = int(st.st_mtime)
        except OSError:
            size_mb = 0.0
            mtime = 0
        results.append(
            {
                "path": str(p),
                "name": p.name,
                "size_mb": size_mb,
                "mtime": mtime,
                "source": source,
                "is_active": active_resolved is not None
                and (
                    str(p).lower() == active_resolved.lower()
                    if sys.platform == "win32"
                    else str(p) == active_resolved
                ),
            }
        )

    # Sort: active first, then preferred scc7/scc46 names, then alphabetical
    results.sort(key=lambda r: (not r["is_active"], r["name"].lower()))
    return results


def load_file_into_state(path: str, force_rebuild: bool = False) -> Dict[str, Any]:
    """Load a .root file via backend.root_engine and update global state."""
    resolved = Path(path).expanduser().resolve()
    if not resolved.is_file():
        raise FileNotFoundError(f"ROOT file not found: {resolved}")

    # Import lazily so server can boot cleanly and report helpful errors
    from backend import root_engine  # type: ignore

    t0 = time.perf_counter()
    try:
        ds = root_engine.load_root_file(str(resolved), force_rebuild=force_rebuild)
    except TypeError:
        ds = root_engine.load_root_file(str(resolved))
    dt_ms = (time.perf_counter() - t0) * 1000.0

    with STATE.lock:
        STATE.dataset = ds
        STATE.active_path = str(resolved)
        STATE.load_time_ms = dt_ms
    STATE.add_recent(str(resolved))
    return _get_dataset_info(ds, dt_ms)


def open_native_file_dialog(initial_dir: Optional[str] = None) -> Optional[str]:
    """
    Launch native OS file picker in a dedicated subprocess so Tk never blocks
    or hits Windows STA/MTA threading conflicts inside ThreadingHTTPServer.
    """
    start_dir = initial_dir or str(APP_DIR.parent)
    helper_code = (
        "import json, sys, tkinter as tk\n"
        "from tkinter import filedialog\n"
        "root = tk.Tk()\n"
        "root.withdraw()\n"
        "try:\n"
        "    root.attributes('-topmost', True)\n"
        "except Exception:\n"
        "    pass\n"
        "path = filedialog.askopenfilename(\n"
        "    parent=root,\n"
        "    title='Open ATLAS ITkPixV2 CERN ROOT Calibration File',\n"
        "    initialdir=sys.argv[1],\n"
        "    filetypes=[('CERN ROOT Files', '*.root'), ('All Files', '*.*')]\n"
        ")\n"
        "root.destroy()\n"
        "print(json.dumps({'path': path or None}))\n"
    )
    proc = subprocess.run(
        [sys.executable, "-c", helper_code, start_dir],
        capture_output=True,
        text=True,
        timeout=300,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"Native file dialog failed: {proc.stderr.strip() or proc.stdout.strip()}"
        )
    lines = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip()]
    if not lines:
        return None
    payload = json.loads(lines[-1])
    return payload.get("path") or None


# ---------------------------------------------------------------------------
# Array extraction helpers for binary endpoints
# ---------------------------------------------------------------------------

def _extract_chip_map(ds: Any, charge_idx: int, mode: str) -> Tuple[np.ndarray, float]:
    n_charges = len(ds.charges)
    if charge_idx < 0 or charge_idx >= n_charges:
        raise IndexError(f"charge_idx {charge_idx} out of range [0, {n_charges - 1}]")
    charge_val = float(ds.charges[charge_idx])

    if hasattr(ds, "get_chip_map"):
        arr = ds.get_chip_map(charge_idx, mode=mode)
    else:
        arr = ds.tot_zoh[charge_idx] if mode == "zoh" else ds.tot_raw[charge_idx]

    arr = np.ascontiguousarray(arr, dtype="<f4")
    return arr, charge_val


def _extract_least_charge(ds: Any) -> np.ndarray:
    if hasattr(ds, "get_least_charge_map"):
        arr = ds.get_least_charge_map()
    else:
        arr = ds.least_charge
    return np.ascontiguousarray(arr, dtype="<f4")


def _extract_dead_mask(ds: Any) -> np.ndarray:
    if hasattr(ds, "get_dead_mask"):
        arr = ds.get_dead_mask()
    else:
        arr = ds.dead_mask
    return np.ascontiguousarray(arr, dtype=np.uint8)


# ---------------------------------------------------------------------------
# Fallback zero-fit CERN ROOT macro & CSV exporters
# ---------------------------------------------------------------------------

def _fallback_root_macro(
    ds: Any,
    charge_indices: List[int],
    regions: List[Dict[str, Any]],
    pixels: List[Dict[str, Any]],
    mode: str,
    include_zero: bool,
) -> Dict[str, str]:
    """Generate a standalone, strictly zero-fit CERN ROOT C++ macro (.C)."""
    src_path = str(getattr(ds, "path", STATE.active_path or "calibration.root"))
    esc_path = src_path.replace("\\", "/")
    fname = Path(src_path).stem
    out_filename = f"itk_masterboard_{fname}_{mode}.C"

    charges = [float(c) for c in ds.charges]
    if not charge_indices:
        charge_indices = [min(16, len(charges) - 1)]
    valid_q_idx = [i for i in charge_indices if 0 <= i < len(charges)]
    sel_charges = [charges[i] for i in valid_q_idx]
    primary_q = sel_charges[0] if sel_charges else (charges[0] if charges else 6000.0)

    if not regions:
        regions = [
            {
                "name": "Whole Chip",
                "col_min": 0,
                "col_max": 399,
                "row_min": 0,
                "row_max": 383,
            }
        ]

    reg_lines = []
    for r in regions:
        rname = str(r.get("name", "Region")).replace('"', "'")
        reg_lines.append(
            f'    {{"{rname}", {int(r.get("col_min", 0))}, {int(r.get("col_max", 399))}, '
            f'{int(r.get("row_min", 0))}, {int(r.get("row_max", 383))}}},'
        )
    reg_block = "\n".join(reg_lines)

    pix_lines = []
    for p in pixels:
        if "pix_id" in p and p["pix_id"] is not None:
            pid = int(p["pix_id"])
            c, r = pid // 384, pid % 384
        else:
            c, r = int(p.get("col", 0)), int(p.get("row", 0))
            pid = c * 384 + r
        pix_lines.append(f"    {{{c}, {r}, {pid}}},")
    pix_block = "\n".join(pix_lines)

    q_list_str = ", ".join(f"{q:.1f}" for q in sel_charges)
    use_zoh = "true" if mode == "zoh" else "false"
    inc_zero = "true" if include_zero else "false"

    code = f"""// ============================================================================
// ATLAS ITkPixV2 Calibration Analysis Macro — Generated by ITK App Masterboard
// Source file : {esc_path}
// Mode        : {mode.upper()} (ZOH={use_zoh}, include_zero={inc_zero})
// Note        : Purely empirical visualization & statistics — ZERO fit functions.
// Run with    : root -l "{out_filename}"
// ============================================================================
#include <TCanvas.h>
#include <TFile.h>
#include <TGraph.h>
#include <TH1D.h>
#include <TH2D.h>
#include <TLegend.h>
#include <TMultiGraph.h>
#include <TStyle.h>
#include <TTree.h>
#include <TTreeReader.h>
#include <TTreeReaderValue.h>
#include <algorithm>
#include <cmath>
#include <iostream>
#include <map>
#include <string>
#include <vector>

struct ITKRegion {{
    std::string name;
    int col_min, col_max;
    int row_min, row_max;
}};

struct ITKPixel {{
    int col, row, pix_id;
}};

void {re.sub(r"[^A-Za-z0-9_]", "_", Path(out_filename).stem)}() {{
    gStyle->SetOptStat(0);
    gStyle->SetPalette(kViridis);

    const char* kFilePath = "{esc_path}";
    const bool kUseZOH = {use_zoh};
    const bool kIncludeZero = {inc_zero};
    const double kPrimaryCharge = {primary_q:.1f};
    const std::vector<double> kSelectedCharges = {{{q_list_str}}};

    const std::vector<ITKRegion> kRegions = {{
{reg_block}
    }};

    const std::vector<ITKPixel> kPixels = {{
{pix_block}
    }};

    TFile* f = TFile::Open(kFilePath, "READ");
    if (!f || f->IsZombie()) {{
        std::cerr << "[ERROR] Cannot open ROOT file: " << kFilePath << std::endl;
        return;
    }}

    // Locate pixel calibration tree
    TTree* tree = dynamic_cast<TTree*>(f->Get("CalibrationTree"));
    if (!tree) tree = dynamic_cast<TTree*>(f->Get("CalibTree"));
    if (!tree) tree = dynamic_cast<TTree*>(f->Get("tree"));
    if (!tree) {{
        for (auto* keyObj : *f->GetListOfKeys()) {{
            auto* obj = f->Get(keyObj->GetName());
            if (obj && obj->InheritsFrom(TTree::Class())) {{
                tree = dynamic_cast<TTree*>(obj);
                break;
            }}
        }}
    }}
    if (!tree) {{
        std::cerr << "[ERROR] No TTree found in file." << std::endl;
        return;
    }}

    std::vector<double>* qVec = nullptr;
    std::vector<double>* totVec = nullptr;
    if (tree->GetBranch("charges")) tree->SetBranchAddress("charges", &qVec);
    else if (tree->GetBranch("Charge")) tree->SetBranchAddress("Charge", &qVec);
    else if (tree->GetBranch("charge")) tree->SetBranchAddress("charge", &qVec);
    if (tree->GetBranch("tots")) tree->SetBranchAddress("tots", &totVec);
    else if (tree->GetBranch("ToT")) tree->SetBranchAddress("ToT", &totVec);
    else if (tree->GetBranch("tot")) tree->SetBranchAddress("tot", &totVec);

    const Long64_t nEntries = tree->GetEntries();
    std::cout << "[INFO] Entries: " << nEntries << " | Primary Q = " << kPrimaryCharge << " e-" << std::endl;

    // 2D Chip Map at Primary Charge (X = Row [0..383], Y = Col [0..399], matching 8th Analysis)
    auto* h2Map = new TH2D(
        "h2_tot_map",
        Form("ITkPixV2 ToT Map at Q = %.0f e- (%s);Row [0-383];Column [0-399];ToT [BC]",
             kPrimaryCharge, kUseZOH ? "ZOH" : "Raw"),
        384, -0.5, 383.5,
        400, -0.5, 399.5
    );

    // 0.1-BC binned ToT distributions per region at Primary Charge
    std::vector<TH1D*> hRegDist;
    const int colors[] = {{kAzure + 2, kOrange + 7, kGreen + 2, kMagenta + 1, kRed + 1, kCyan + 2}};
    for (size_t r = 0; r < kRegions.size(); ++r) {{
        auto* h = new TH1D(
            Form("h_reg_%zu", r),
            Form("ToT Distribution at Q = %.0f e-;ToT [BC];Entries", kPrimaryCharge),
            160, 0.0, 16.0
        );
        h->SetLineColor(colors[r % 6]);
        h->SetLineWidth(2);
        hRegDist.push_back(h);
    }}

    // Helper: evaluate pixel ToT at target Q using ZOH or Raw lookup
    auto evalToT = [&](const std::vector<double>& qs, const std::vector<double>& ts, double qTarget) -> double {{
        if (qs.empty() || qs.size() != ts.size()) return std::nan("");
        for (size_t i = 0; i < qs.size(); ++i) {{
            if (std::fabs(qs[i] - qTarget) < 1e-3) return ts[i];
        }}
        if (!kUseZOH) return std::nan("");
        // Zero-Order Hold: last recorded charge <= qTarget
        double val = std::nan("");
        for (size_t i = 0; i < qs.size(); ++i) {{
            if (qs[i] <= qTarget + 1e-3) val = ts[i];
            else break;
        }}
        return val;
    }};

    for (Long64_t pixID = 0; pixID < nEntries && pixID < 153600; ++pixID) {{
        tree->GetEntry(pixID);
        if (!qVec || !totVec) continue;
        int col = static_cast<int>(pixID / 384);
        int row = static_cast<int>(pixID % 384);
        double tot = evalToT(*qVec, *totVec, kPrimaryCharge);
        if (!std::isnan(tot)) {{
            h2Map->SetBinContent(row + 1, col + 1, tot);
            if (kIncludeZero || tot > 0.0) {{
                for (size_t r = 0; r < kRegions.size(); ++r) {{
                    const auto& reg = kRegions[r];
                    if (col >= reg.col_min && col <= reg.col_max &&
                        row >= reg.row_min && row <= reg.row_max) {{
                        hRegDist[r]->Fill(tot);
                    }}
                }}
            }}
        }}
    }}

    auto* c1 = new TCanvas("c_itk_map", "ITkPixV2 2D Chip Map", 1000, 860);
    c1->SetRightMargin(0.14);
    h2Map->Draw("COLZ");

    auto* c2 = new TCanvas("c_itk_dist", "ITkPixV2 Region ToT Distributions (No Fit)", 960, 620);
    c2->SetGrid();
    auto* leg = new TLegend(0.62, 0.70, 0.88, 0.88);
    double maxY = 0.0;
    for (auto* h : hRegDist) maxY = std::max(maxY, h->GetMaximum());
    for (size_t r = 0; r < hRegDist.size(); ++r) {{
        hRegDist[r]->SetMaximum(maxY * 1.15 + 1.0);
        hRegDist[r]->Draw(r == 0 ? "HIST" : "HIST SAME");
        leg->AddEntry(hRegDist[r],
            Form("%s (#mu=%.3f, #sigma=%.3f)", kRegions[r].name.c_str(),
                 hRegDist[r]->GetMean(), hRegDist[r]->GetStdDev()), "l");
    }}
    leg->Draw();

    if (!kPixels.empty()) {{
        std::cout << "\\n--- Pinned Specific Pixels ---" << std::endl;
        for (const auto& px : kPixels) {{
            if (px.pix_id < nEntries) {{
                tree->GetEntry(px.pix_id);
                double t = (qVec && totVec) ? evalToT(*qVec, *totVec, kPrimaryCharge) : std::nan("");
                std::cout << "  Pixel (" << px.col << ", " << px.row
                          << ") pixID=" << px.pix_id
                          << " -> ToT @ " << kPrimaryCharge << " e- = " << t << " BC" << std::endl;
            }}
        }}
    }}
}}
"""
    return {"filename": out_filename, "code": code}


def _build_export_csv(
    ds: Any,
    regions: List[Dict[str, Any]],
    pixels: List[Dict[str, Any]],
    charge_indices: List[int],
    mode: str,
    include_zero: bool,
) -> Tuple[str, str]:
    """Generate a clean multi-section CSV for Region & Pinned Pixel comparisons."""
    buf = io.StringIO()
    writer = csv.writer(buf)

    src_path = str(getattr(ds, "root_path", getattr(ds, "path", STATE.active_path or "dataset.root")))
    src_name = Path(src_path).stem
    filename = f"itk_comparison_{src_name}_{mode}.csv"

    writer.writerow(["# ATLAS ITkPixV2 Masterboard Empirical Comparison Export (No Fits)"])
    writer.writerow(["# Source File", src_path])
    writer.writerow(["# Mode", mode, "Include ToT=0", str(include_zero)])
    writer.writerow([])

    charges_all = [float(c) for c in ds.charges]

    # Section 1: Region Comparison
    if regions:
        reg_res = sanitize_json(
            ds.compare_regions(
                regions=regions,
                charge_indices=charge_indices,
                mode=mode,
                include_zero=include_zero,
            )
        )
        writer.writerow(["[REGION_COMPARISON]"])
        writer.writerow(
            [
                "charge_idx",
                "charge_e",
                "region_name",
                "col_min",
                "col_max",
                "row_min",
                "row_max",
                "total_pixels",
                "active_pixels",
                "hit_efficiency_pct",
                "dead_pixels",
                "mean_tot_bc",
                "std_tot_bc",
                "median_tot_bc",
            ]
        )

        for r in reg_res.get("regions", []):
            name = r.get("name", "Region")
            c0 = r.get("col_min", 0)
            c1 = r.get("col_max", 399)
            r0 = r.get("row_min", 0)
            r1 = r.get("row_max", 383)
            tot_pix = r.get("n_pixels", r.get("total_pixels", (c1 - c0 + 1) * (r1 - r0 + 1)))
            dead_pix = r.get("n_dead_all_pulses", r.get("dead_pixels", ""))
            at_list = r.get("at_charges", [])
            if isinstance(at_list, list):
                for st in at_list:
                    qi = st.get("charge_idx", "")
                    qv = st.get("charge", "")
                    writer.writerow(
                        [
                            qi,
                            qv,
                            name,
                            c0,
                            c1,
                            r0,
                            r1,
                            tot_pix,
                            st.get("active_count", ""),
                            st.get("hit_eff_pct", ""),
                            dead_pix,
                            st.get("mean", ""),
                            st.get("std", ""),
                            st.get("median", ""),
                        ]
                    )

        # Pairwise deltas (dict keyed by charge_idx string -> list of pair dicts)
        pairwise = reg_res.get("pairwise") or {}
        pair_rows: List[Dict[str, Any]] = []
        if isinstance(pairwise, dict):
            for _qk, plist in pairwise.items():
                if isinstance(plist, list):
                    pair_rows.extend(plist)
        elif isinstance(pairwise, list):
            pair_rows = pairwise

        if pair_rows:
            writer.writerow([])
            writer.writerow(["[PAIRWISE_DIFFERENCES]"])
            writer.writerow(
                [
                    "charge_idx",
                    "charge_e",
                    "region_a",
                    "region_b",
                    "mean_a_bc",
                    "mean_b_bc",
                    "delta_mean_bc",
                    "ratio_b_over_a",
                    "pct_offset",
                ]
            )
            for pw in pair_rows:
                writer.writerow(
                    [
                        pw.get("charge_idx", ""),
                        pw.get("charge", ""),
                        pw.get("region_a_name", pw.get("region_a", "")),
                        pw.get("region_b_name", pw.get("region_b", "")),
                        pw.get("mean_a", ""),
                        pw.get("mean_b", ""),
                        pw.get("delta", ""),
                        pw.get("ratio", ""),
                        pw.get("pct_offset", ""),
                    ]
                )

    # Section 2: Specific Pinned Pixels
    if pixels:
        px_res = sanitize_json(
            ds.inspect_pixels(
                pixels=pixels,
                charge_indices=charge_indices,
                regions=regions,
                mode=mode,
                include_zero=include_zero,
            )
        )
        writer.writerow([])
        writer.writerow(["[PINNED_PIXELS]"])
        writer.writerow(
            [
                "pix_id",
                "col",
                "row",
                "is_dead",
                "least_charge_e",
                "charge_idx",
                "charge_e",
                "tot_zoh_bc",
                "tot_raw_bc",
                "chip_mean_bc",
                "delta_vs_chip_bc",
                "zscore_vs_chip",
            ]
        )
        for p in px_res.get("pixels", []):
            pid = p.get("pixID", p.get("pix_id", ""))
            col = p.get("col", "")
            row = p.get("row", "")
            is_dead = p.get("is_dead_all_pulses", p.get("is_dead", False))
            lq = p.get("least_charge", "")
            at_list = p.get("at_charges", [])
            if isinstance(at_list, list) and at_list:
                for st in at_list:
                    writer.writerow(
                        [
                            pid,
                            col,
                            row,
                            is_dead,
                            lq,
                            st.get("charge_idx", ""),
                            st.get("charge", ""),
                            st.get("tot_zoh", ""),
                            st.get("tot_raw", ""),
                            st.get("chip_mean", ""),
                            st.get("chip_delta", ""),
                            st.get("chip_zscore", ""),
                        ]
                    )
            else:
                tz = p.get("full_curve_zoh") or p.get("tot_zoh") or []
                tr = p.get("full_curve_raw") or p.get("tot_raw") or []
                for qi in charge_indices:
                    if 0 <= qi < len(charges_all):
                        writer.writerow(
                            [
                                pid, col, row, is_dead, lq, qi, charges_all[qi],
                                tz[qi] if qi < len(tz) else "",
                                tr[qi] if qi < len(tr) else "",
                                "", "", "",
                            ]
                        )

    return filename, buf.getvalue()


# ---------------------------------------------------------------------------
# HTTP Request Handler
# ---------------------------------------------------------------------------

class ITKRequestHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, format: str, *args: Any) -> None:
        # Suppress noisy 200 logs for frequent binary map requests
        if args and isinstance(args[0], str) and "/api/chip_map" in args[0]:
            return
        if os.environ.get("ITK_DEBUG_HTTP") == "1":
            super().log_message(format, *args)

    def _send_bytes(
        self,
        data: bytes,
        content_type: str,
        status: int = HTTPStatus.OK,
        extra_headers: Optional[Dict[str, str]] = None,
    ) -> None:
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        if extra_headers:
            for k, v in extra_headers.items():
                self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)

    def _send_json(self, payload: Any, status: int = HTTPStatus.OK) -> None:
        self._send_bytes(
            dumps_strict_json(payload), "application/json; charset=utf-8", status=status
        )

    def _send_error_json(self, message: str, status: int = HTTPStatus.BAD_REQUEST) -> None:
        self._send_json({"error": message}, status=status)

    def _read_body(self) -> bytes:
        length = int(self.headers.get("Content-Length", "0") or "0")
        if length <= 0:
            return b""
        return self.rfile.read(length)

    def _read_json_body(self) -> Dict[str, Any]:
        raw = self._read_body()
        if not raw:
            return {}
        data = json.loads(raw.decode("utf-8"))
        if not isinstance(data, dict):
            raise ValueError("Expected JSON object in request body.")
        return data

    def _require_dataset(self) -> Any:
        with STATE.lock:
            ds = STATE.dataset
        if ds is None:
            self._send_error_json("No ROOT dataset loaded yet.", HTTPStatus.CONFLICT)
            return None
        return ds

    # ---- Static frontend serving ----

    def _serve_static(self, rel_path: str) -> None:
        if rel_path in ("", "/"):
            rel_path = "index.html"
        elif rel_path == "/favicon.ico":
            svg = (
                b'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 32">'
                b'<rect width="32" height="32" rx="6" fill="#0f172a"/>'
                b'<rect x="5" y="5" width="9" height="9" rx="2" fill="#38bdf8"/>'
                b'<rect x="18" y="5" width="9" height="9" rx="2" fill="#2d8cff"/>'
                b'<rect x="5" y="18" width="9" height="9" rx="2" fill="#10b981"/>'
                b'<rect x="18" y="18" width="9" height="9" rx="2" fill="#f59e0b"/>'
                b"</svg>"
            )
            self._send_bytes(svg, "image/svg+xml")
            return
        else:
            rel_path = rel_path.lstrip("/")

        target = (FRONTEND_DIR / rel_path).resolve()
        try:
            target.relative_to(FRONTEND_DIR.resolve())
        except ValueError:
            self._send_error_json("Forbidden path.", HTTPStatus.FORBIDDEN)
            return

        if not target.is_file():
            self._send_error_json(f"Static file not found: {rel_path}", HTTPStatus.NOT_FOUND)
            return

        mime, _ = mimetypes.guess_type(str(target))
        if not mime:
            mime = "application/octet-stream"
        if mime.startswith("text/") or mime in ("application/javascript", "application/json"):
            mime += "; charset=utf-8"

        self._send_bytes(target.read_bytes(), mime)

    # ---- GET routes ----

    def do_GET(self) -> None:
        parsed = urlparse(self.path)
        route = parsed.path
        qs = parse_qs(parsed.query)

        try:
            if not route.startswith("/api/"):
                self._serve_static(route)
                return

            if route == "/api/discover":
                self._send_json({"files": discover_root_files()})
                return

            if route == "/api/info":
                with STATE.lock:
                    ds = STATE.dataset
                    lt = STATE.load_time_ms
                if ds is None:
                    self._send_json({"loaded": False})
                else:
                    self._send_json(_get_dataset_info(ds, lt))
                return

            if route == "/api/chip_map":
                ds = self._require_dataset()
                if ds is None:
                    return
                charge_idx = int(qs.get("charge_idx", ["0"])[0])
                mode = (qs.get("mode", ["zoh"])[0] or "zoh").lower()
                if mode not in ("zoh", "raw"):
                    mode = "zoh"
                arr, charge_val = _extract_chip_map(ds, charge_idx, mode)
                self._send_bytes(
                    arr.tobytes(),
                    "application/octet-stream",
                    extra_headers={
                        "X-Cols": str(arr.shape[0]),
                        "X-Rows": str(arr.shape[1]),
                        "X-Charge": f"{charge_val:.6g}",
                        "X-Charge-Idx": str(charge_idx),
                        "X-Mode": mode,
                    },
                )
                return

            if route == "/api/least_charge":
                ds = self._require_dataset()
                if ds is None:
                    return
                arr = _extract_least_charge(ds)
                self._send_bytes(
                    arr.tobytes(),
                    "application/octet-stream",
                    extra_headers={
                        "X-Cols": str(arr.shape[0]),
                        "X-Rows": str(arr.shape[1]),
                    },
                )
                return

            if route == "/api/dead_mask":
                ds = self._require_dataset()
                if ds is None:
                    return
                arr = _extract_dead_mask(ds)
                self._send_bytes(
                    arr.tobytes(),
                    "application/octet-stream",
                    extra_headers={
                        "X-Cols": str(arr.shape[0]),
                        "X-Rows": str(arr.shape[1]),
                        "X-Dead-Count": str(int(np.count_nonzero(arr))),
                    },
                )
                return

            if route == "/api/dead_pixels":
                ds = self._require_dataset()
                if ds is None:
                    return
                mask = _extract_dead_mask(ds)
                cols, rows = np.nonzero(mask)
                n_rows = int(mask.shape[1])
                items = [
                    {
                        "pix_id": int(c) * n_rows + int(r),
                        "col": int(c),
                        "row": int(r),
                    }
                    for c, r in zip(cols.tolist(), rows.tolist())
                ]
                self._send_json({"count": len(items), "dead_pixels": items})
                return

            if route == "/api/chip_summary":
                ds = self._require_dataset()
                if ds is None:
                    return
                charge_idx = int(qs.get("charge_idx", ["0"])[0])
                mode = (qs.get("mode", ["zoh"])[0] or "zoh").lower()
                include_zero = _parse_bool(qs.get("include_zero", ["0"])[0], False)
                t0 = time.perf_counter()
                summary = ds.get_chip_summary(
                    charge_idx, mode=mode, include_zero=include_zero
                )
                dt_ms = (time.perf_counter() - t0) * 1000.0
                if isinstance(summary, dict) and "compute_time_ms" not in summary:
                    summary = dict(summary)
                    summary["compute_time_ms"] = round(dt_ms, 2)
                self._send_json(summary)
                return

            self._send_error_json(f"Unknown GET endpoint: {route}", HTTPStatus.NOT_FOUND)
        except Exception as exc:
            traceback.print_exc()
            self._send_error_json(str(exc), HTTPStatus.INTERNAL_SERVER_ERROR)

    # ---- POST routes ----

    def do_POST(self) -> None:
        parsed = urlparse(self.path)
        route = parsed.path
        qs = parse_qs(parsed.query)

        try:
            if route == "/api/browse":
                body = self._read_json_body() if int(self.headers.get("Content-Length", "0") or "0") > 0 else {}
                initial_dir = body.get("initial_dir")
                selected = open_native_file_dialog(initial_dir=initial_dir)
                self._send_json(
                    {
                        "cancelled": selected is None,
                        "path": selected,
                    }
                )
                return

            if route == "/api/load":
                body = self._read_json_body()
                path = body.get("path")
                if not path:
                    self._send_error_json("Missing 'path' in /api/load body.")
                    return
                force_rebuild = _parse_bool(body.get("force_rebuild", False), False)
                info = load_file_into_state(str(path), force_rebuild=force_rebuild)
                self._send_json(info)
                return

            if route == "/api/upload":
                raw = self._read_body()
                if not raw:
                    self._send_error_json("Empty upload body.")
                    return
                content_type = self.headers.get("Content-Type", "")
                filename = self.headers.get("X-Filename")
                file_bytes = raw

                if "multipart/form-data" in content_type.lower():
                    header_block = f"Content-Type: {content_type}\r\nMIME-Version: 1.0\r\n\r\n".encode(
                        "utf-8"
                    )
                    msg = email.parser.BytesParser(policy=email.policy.default).parsebytes(
                        header_block + raw
                    )
                    found_part = False
                    for part in msg.iter_parts():
                        part_fn = part.get_filename()
                        if part_fn or part.get_content_disposition() == "form-data":
                            payload = part.get_payload(decode=True)
                            if payload is not None:
                                file_bytes = payload
                                if part_fn and not filename:
                                    filename = part_fn
                                found_part = True
                                break
                    if not found_part:
                        self._send_error_json("Could not find file part in multipart upload.")
                        return

                safe_name = _sanitize_filename(unquote(filename or "uploaded.root"))
                UPLOADS_DIR.mkdir(parents=True, exist_ok=True)
                dest = (UPLOADS_DIR / safe_name).resolve()
                dest.write_bytes(file_bytes)

                autoload = _parse_bool(qs.get("autoload", ["1"])[0], True)
                if autoload:
                    info = load_file_into_state(str(dest), force_rebuild=True)
                    info["uploaded_path"] = str(dest)
                    self._send_json(info)
                else:
                    self._send_json({"uploaded_path": str(dest), "filename": safe_name})
                return

            if route == "/api/compare_regions":
                ds = self._require_dataset()
                if ds is None:
                    return
                body = self._read_json_body()
                regions = body.get("regions", [])
                charge_indices = [int(i) for i in body.get("charge_indices", [])]
                mode = str(body.get("mode", "zoh")).lower()
                include_zero = _parse_bool(body.get("include_zero", False), False)
                t0 = time.perf_counter()
                res = ds.compare_regions(
                    regions=regions,
                    charge_indices=charge_indices,
                    mode=mode,
                    include_zero=include_zero,
                )
                dt_ms = (time.perf_counter() - t0) * 1000.0
                if isinstance(res, dict) and "compute_time_ms" not in res:
                    res = dict(res)
                    res["compute_time_ms"] = round(dt_ms, 2)
                self._send_json(res)
                return

            if route == "/api/inspect_pixels":
                ds = self._require_dataset()
                if ds is None:
                    return
                body = self._read_json_body()
                pixels = body.get("pixels", [])
                charge_indices = [int(i) for i in body.get("charge_indices", [])]
                regions = body.get("regions", [])
                mode = str(body.get("mode", "zoh")).lower()
                include_zero = _parse_bool(body.get("include_zero", False), False)
                res = ds.inspect_pixels(
                    pixels=pixels,
                    charge_indices=charge_indices,
                    regions=regions,
                    mode=mode,
                    include_zero=include_zero,
                )
                self._send_json(res)
                return

            if route == "/api/export_root_macro":
                ds = self._require_dataset()
                if ds is None:
                    return
                body = self._read_json_body()
                charge_indices = [int(i) for i in body.get("charge_indices", [])]
                regions = body.get("regions", [])
                pixels = body.get("pixels", [])
                mode = str(body.get("mode", "zoh")).lower()
                include_zero = _parse_bool(body.get("include_zero", False), False)

                result: Optional[Dict[str, str]] = None
                for fn_name in ("export_root_macro", "generate_root_macro"):
                    fn = getattr(ds, fn_name, None)
                    if callable(fn):
                        try:
                            out = fn(
                                charge_indices=charge_indices,
                                regions=regions,
                                pixels=pixels,
                                mode=mode,
                                include_zero=include_zero,
                            )
                        except TypeError:
                            out = fn(
                                charge_indices=charge_indices,
                                regions=regions,
                                pixels=pixels,
                                mode=mode,
                            )
                        if isinstance(out, dict) and "code" in out:
                            result = {
                                "filename": str(out.get("filename", "itk_masterboard.C")),
                                "code": str(out["code"]),
                            }
                        elif isinstance(out, str):
                            stem = Path(
                                str(getattr(ds, "root_path", getattr(ds, "path", "itk")))
                            ).stem
                            result = {
                                "filename": f"itk_masterboard_{stem}_{mode}.C",
                                "code": out,
                            }
                        break

                if result is None:
                    result = _fallback_root_macro(
                        ds, charge_indices, regions, pixels, mode, include_zero
                    )
                self._send_json(result)
                return

            if route == "/api/export_csv":
                ds = self._require_dataset()
                if ds is None:
                    return
                body = self._read_json_body()
                regions = body.get("regions", [])
                pixels = body.get("pixels", [])
                charge_indices = [int(i) for i in body.get("charge_indices", [])]
                mode = str(body.get("mode", "zoh")).lower()
                include_zero = _parse_bool(body.get("include_zero", False), False)

                filename, csv_text = _build_export_csv(
                    ds, regions, pixels, charge_indices, mode, include_zero
                )
                self._send_bytes(
                    csv_text.encode("utf-8"),
                    "text/csv; charset=utf-8",
                    extra_headers={
                        "Content-Disposition": f'attachment; filename="{filename}"'
                    },
                )
                return

            self._send_error_json(f"Unknown POST endpoint: {route}", HTTPStatus.NOT_FOUND)
        except Exception as exc:
            traceback.print_exc()
            self._send_error_json(str(exc), HTTPStatus.INTERNAL_SERVER_ERROR)


# ---------------------------------------------------------------------------
# Server factory with automatic free-port selection
# ---------------------------------------------------------------------------

class ReusableThreadingHTTPServer(ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True


def _pick_free_port(host: str, preferred_port: int) -> int:
    for candidate in range(preferred_port, preferred_port + 50):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            try:
                s.bind((host, candidate))
                return candidate
            except OSError:
                continue
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind((host, 0))
        return int(s.getsockname()[1])


def create_server(
    host: str = "127.0.0.1", port: int = 8765
) -> Tuple[ReusableThreadingHTTPServer, str, int]:
    """Create and bind a ThreadingHTTPServer on `host`, auto-picking port if busy."""
    chosen_port = _pick_free_port(host, port)
    server = ReusableThreadingHTTPServer((host, chosen_port), ITKRequestHandler)
    actual_host, actual_port = server.server_address[:2]
    return server, str(actual_host), int(actual_port)


if __name__ == "__main__":
    srv, h, p = create_server("127.0.0.1", 8765)
    print(f"Serving ITK App on http://{h}:{p}")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        srv.shutdown()
        srv.server_close()
