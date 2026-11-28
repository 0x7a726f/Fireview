# ITK — ATLAS ITkPixV2 Calibration Masterboard GUI

An ultra-fast, 100% offline, **zero-fit** interactive Masterboard GUI and **C++ / CERN ROOT** analytics engine for exploring **ATLAS ITkPixV2 (RD53C)** pixel detector calibration `.root` files (`400 columns × 384 rows = 153,600 pixels`).

Built strictly around empirical pre-fit detector diagnostics (matching the 7th & 8th Analysis workflows: whole-chip 2D maps, arbitrary multi-region comparisons, specific pixel inspection, row/column profiles, turn-on charge maps, dead pixel locators, and 0.1-BC ToT distributions — **with zero parametric fit functions**).

---

## Key Features

1. **Whole-Chip 60 FPS Interactive 2D Master Map (`400 × 384`)**
   - Smoothly scrub across all injected charge levels (`1,000 e⁻` to `33,000 e⁻` or any charge grid in the `.root` file) with instant pixel-buffer rendering.
   - Switch live between 3 diagnostic map layers:
     - **ToT Map at Selected Charge**
     - **Least Injected Charge with ToT > 0 (Turn-on Map)**
     - **Dead Pixels Map (`ToT = 0 ∀Q`)**
   - Live 60 FPS hover readout (`Col`, `Row`, `pixID`, `ToT [BC]`, `Turn-on Q`, `Status`), cursor-anchored pan/zoom, 5 colormaps (`Viridis`, `Plasma`, `Inferno`, `Turbo`, `CERN Bird`), axis orientation swap (`X = Row, Y = Col` default matching 8th Analysis, or `X = Col, Y = Row`), and Dark / CERN Light theme toggle.
   - Instant toggle between **Zero-Order Hold (ZOH)** plateau reconstruction (recovers plateau-deduplicated steps in pre-irradiated `Scc7`) and **Raw Tree Entries**, plus **Active Only (`ToT > 0`)** vs. **Include `ToT = 0`**.

2. **Arbitrary Multi-Region Selection & Specific-Charge Comparison**
   - Draw as many arbitrary rectangular regions as you want directly on the 2D chip map, enter exact `(Col min..max, Row min..max)` bounds, or use one-click presets (`Cols 0–249` vs. `Cols 250–399`, `4 Irradiation Row Zones`, `Whole Chip`).
   - Compare region statistics (`Mean`, `Std σ`, `Median`, `Active/Dead Counts`, `Hit Efficiency %`) and pairwise offsets (`Δ<ToT>`, `Ratio B/A`, `% Offset`) at any combination of specific charges.
   - Interactive empirical charts: `Mean ToT vs Charge` (discrete points with optional `±1σ` bands — no fit curves), `0.1-BC ToT Distribution` step histograms (Density or Counts), and `Δ<ToT>` difference curve.

3. **Specific Pixel Inspector & Comparator**
   - Click any pixel on the chip map or enter `(Col, Row)` or `pixID` (`0..153599`) to pin one or multiple specific pixels.
   - Compare each pinned pixel directly against any selected region average and the whole-chip average (`ΔToT` and `Z-score`) across specific charges and the full scan, distinguishing raw-measured vs. ZOH-held points.

4. **7th / 8th Analysis Pre-Fit Diagnostics & Exports**
   - Dynamic **Row Average Profile (384 Rows)** and **Column Average Profile (400 Columns)** at any selected charge.
   - Multi-charge `0.1-BC` ToT distributions and searchable click-to-locate **Dead Pixel Table**.
   - One-click **CSV Table Export**, **2×-DPI PNG Plot Export**, and **Zero-Fit CERN ROOT C++ Macro (`.C`) Export**.

---

## High-Performance C++ & CERN ROOT Architecture

| Layer | File(s) | Purpose |
| :--- | :--- | :--- |
| **Native CERN ROOT Extractor** | `engine/itk_root_extractor.cpp`, `engine/extract_root_to_cache.C` | Streams `CalibrationTree` with `TFile` + `TTreeReader` (`ROOT::EnableImplicitMT()`) into a charge-major little-endian `.itkbin` binary cache (`[charge][col][row]`). Auto-used whenever CERN ROOT is installed. |
| **Compiled C++ `-O3` Analytics Kernel** | `engine/itk_fast_stats.cpp`, `engine/itk_bin_format.h` | OS memory-mapped (`CreateFileMapping`/`mmap`) C++14/17 `-O3` kernel computing multi-region means, population stds, exact `std::nth_element` medians, 160-bin histograms, and row/column profiles. |
| **Python Bridge & Fallback** | `backend/root_engine.py` | Auto-selects native CERN ROOT extractor or vectorized `uproot`+NumPy cache builder (~1.3–2.0 s cold build, **~1 ms warm mmap load**), dispatches region analytics to `itk_fast_stats` with bit-identical NumPy fallback. |
| **Masterboard Server & UI** | `backend/server.py`, `frontend/`, `app.py` | Zero-dependency threaded local HTTP server serving raw binary `Float32` chip buffers to a 100% offline HTML5 Canvas GUI, launched in a standalone Edge/Chrome `--app=` desktop window. |

---

## Quick Start

### 1. Install Python Dependencies
```bash
pip install -r requirements.txt
```

### 2. Compile the Native C++ / CERN ROOT Engine
- **Windows (MinGW `g++`) or Linux/macOS (standalone C++ `-O3` kernel):**
  ```bash
  cd engine
  g++ -std=c++14 -O3 -Wall -Wextra -o itk_fast_stats.exe itk_fast_stats.cpp   # Windows
  # or: make                                                                 # Linux/macOS (auto-builds ROOT extractor too if root-config exists)
  ```
- **With CERN ROOT installed (`root-config` in PATH):**
  ```bash
  cd engine
  make           # builds both itk_fast_stats and itk_root_extractor
  # or via CMake:
  cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build
  ```

### 3. Launch the Masterboard GUI
- **Windows double-click:** `launch_itk_app.bat`
- **Command line:**
  ```bash
  python app.py
  # or open a specific ROOT file directly:
  python app.py --file path/to/pixel_calib_scc7_7tot_6000e_1500Th.root
  ```

---

## Independent Mathematical Verification

Run the independent verification suite (checks raw `.root` files via `uproot` directly against the C++ `-O3` executable, Python backend, and live HTTP API across `406,000+` assertions):

```bash
python tests/verify_math.py
```

Verified benchmarks:
- **`Scc7` (`7ToT, 1500Th`):** `15` dead pixels; Raw @ `6 ke⁻` mean = `6.69472 BC` (Cols 0–249: `6.4835 BC`, Cols 250–399: `7.0257 BC`); ZOH @ `6 ke⁻` active mean = `6.5757 BC` (`153,585` active).
- **`Scc46` (`7ToT, 1500Th`):** `3,615` dead pixels; @ `6 ke⁻`: `5,734` unhit, `147,866` active, active mean = `6.9678 BC`, all-pixel mean = `6.7077 BC`; all 4 irradiation row zones verified to `< 1e-9 BC`.
- **Zero-fit guarantee:** Automated scan verifies `0` occurrences of `TF1`, `curve_fit`, `polyfit`, `->Fit(`, or `least_squares` across all source files and exported macros.
