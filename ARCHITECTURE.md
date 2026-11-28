# ITK App — Architecture & Data Contract

## Core Rules
1. **Pixel Geometry (ATLAS ITkPixV2 / RD53C):**
   - `N_COLS = 400` (`0..399`), `N_ROWS = 384` (`0..383`), `TOTAL_PIXELS = 153,600`.
   - Column-first ROOT ordering: `col = pixID // 384`, `row = pixID % 384`, `pixID = col * 384 + row`.
2. **NO FIT FUNCTIONS ANYWHERE:**
   - Strictly zero `TF1`, `curve_fit`, `Fit()`, `polyfit`, or parametric curve fitting anywhere in the C++ engine, Python backend, GUI, or exported ROOT macros.
   - All curves and comparisons are purely empirical data (means, spreads, medians, histograms, profiles, deltas, ratios, per-pixel traces).
3. **Two Evaluation Modes (Instant Toggle):**
   - `zoh` (Default): Zero-Order Hold plateau reconstruction across all unique charge steps (recovers plateau-deduplicated entries in `Scc7`, identical to raw for `Scc46`). Matches 7th/8th Analysis.
   - `raw`: Raw tree entries only (`NaN` where charge step omitted from pixel vector; `0.0` where explicitly recorded as `ToT = 0`). Matches raw tree averages.
4. **Active vs All-Pixel Averaging Option (`include_zero: bool`):**
   - Default `include_zero = False`: averages over active pixels (`ToT > 0`, matching 7th/8th Analysis active distributions & mean curves).
   - Optional `include_zero = True`: averages over all non-NaN pixels including `ToT == 0` (matching Battaglia / all-pixel row & col maps).

## Binary Cache Format (`.itkbin` v1, Little-Endian)
Header (32 bytes):
- `magic[8]`: `"ITKBIN01"`
- `uint32_t n_cols` (`400`)
- `uint32_t n_rows` (`384`)
- `uint32_t n_charges` (e.g. `51`)
- `uint32_t flags` (bit 0 = `1` if variable-length / plateau-compressed file)
- `uint32_t total_dead_pixels`
- `uint32_t reserved` (`0`)

Contiguous Payload:
1. `double charges[n_charges]` (ascending sorted)
2. `float tot_zoh[n_charges][n_cols][n_rows]` (charge-major, C-order `(n_charges, 400, 384)`)
3. `float tot_raw[n_charges][n_cols][n_rows]` (charge-major, `NaN` for omitted plateau steps, `0.0` for explicit zero)
4. `float least_charge[n_cols][n_rows]` (`NaN` if dead across all pulses)
5. `uint8_t dead_mask[n_cols][n_rows]` (`1` if dead across all pulses, `0` otherwise)

## Directory Layout (`E:\Code\ATLAS Pixel\ITK App\`)
- `engine/`
  - `itk_bin_format.h` — Shared C/C++ header defining `.itkbin` structs & constants
  - `itk_root_extractor.cpp` — Native CERN ROOT C++17 high-performance extractor (`ROOT::EnableImplicitMT`, `TFile`, `TTreeReader` -> `.itkbin`)
  - `extract_root_to_cache.C` — CERN ROOT macro wrapper for interactive `root -l -b -q` execution
  - `itk_fast_stats.cpp` — Standalone high-performance C++14/17 `-O3` analytics kernel (compiled to `itk_fast_stats.exe` on Windows / `itk_fast_stats` on POSIX)
  - `Makefile` & `CMakeLists.txt` — Build files supporting both native CERN ROOT (`root-config`) and standalone `g++ -O3`
- `backend/`
  - `__init__.py`
  - `root_engine.py` — `ITKDataset` & `load_root_file()` managing ROOT/uproot ingestion, `.itkbin` caching, C++ kernel dispatch, NumPy fallback, and ROOT `.C` macro export
  - `server.py` — Threaded local HTTP server exposing REST + binary Float32 endpoints and native OS file picker
- `frontend/`
  - `index.html`, `styles.css`, `app.js` — 100% offline, 60 FPS HTML5 Canvas Masterboard GUI
- `tests/`
  - `verify_math.py` — Independent ground-truth mathematical & parity verification suite
- `app.py` — One-command launcher (starts server, opens desktop app window via Edge/Chrome `--app=` or browser)
- `launch_itk_app.bat` — Windows double-click launcher
- `README.md`, `requirements.txt`, `.gitignore`
