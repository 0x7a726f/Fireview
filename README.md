# ITK — ATLAS ITkPixV2 Native C++17 Calibration Masterboard

A **100% native 64-bit C++17 GPU-accelerated desktop GUI application** (`ITK_Masterboard.exe`) and **CERN ROOT C++ analytics engine** for exploring **ATLAS ITkPixV2 (RD53C)** pixel detector calibration `.root` files (`400 columns × 384 rows = 153,600 pixels`).

Built with **Win32 + DirectX 11 + Dear ImGui + ImPlot** (cross-platform CMake with OpenGL 3 + GLFW on Linux/macOS and optional native `#ifdef USE_CERN_ROOT` in-process linking).

Designed strictly around empirical pre-fit detector diagnostics (matching the 7th & 8th Analysis workflows: whole-chip 2D maps, arbitrary multi-region comparisons, specific pixel inspection, row/column profiles, turn-on charge maps, dead pixel locators, and `0.1-BC` ToT distributions — **strictly ZERO parametric fit functions anywhere**).

---

## Key Features

1. **GPU-Accelerated Whole-Chip 2D Master Map (`400 × 384`, 60+ FPS)**
   - Renders all `153,600` pixels directly via a `DXGI_FORMAT_R8G8B8A8_UNORM` GPU texture (`ID3D11Texture2D`) with nearest-neighbor sampling and automatic pixel grid at high zoom.
   - **Global Charge Scrubber** across all injected charges (`1,000 e⁻` to `33,000 e⁻` or any charge grid in the `.root` file) with Prev/Next steps, Auto-Sweep play/pause, and quick jumps (`1.5k`, `3k`, `6k MIP`, `9k`, `15k`, `30k`).
   - **3 Diagnostic Map Layers:**
     - `ToT Map @ Selected Charge`
     - `Least Injected Charge with ToT > 0` (Turn-on threshold map)
     - `Dead Pixels Map (ToT = 0 ∀Q)` (Crimson markers)
   - Live 60 FPS hover readout (`Col`, `Row`, `pixID`, `ToT [BC]`, `Turn-on Q`, `Status`), scroll cursor-anchored zoom, right-drag pan, 5 colormaps (`Viridis`, `Plasma`, `Inferno`, `Turbo`, `CERN Bird`), axis swap (`X = Row, Y = Col` default matching 8th Analysis, or `X = Col, Y = Row`), Dark Slate / CERN Light theme toggle, native Windows file picker (`GetOpenFileNameA`), and window **Drag-and-Drop** (`WM_DROPFILES`).
   - Instant toggles for **ZOH Reconstructed** vs. **Raw Tree** (recovering plateau-deduplicated steps in pre-irradiated `Scc7`) and **Active Only (`ToT > 0`)** vs. **Include `ToT = 0`**.

2. **Arbitrary Multi-Region Selection & Specific-Charge Comparison (`Regions & Compare` Tab)**
   - Drag boxes directly on the 2D chip map to create arbitrary rectangular regions, enter exact `(Col min..max, Row min..max)` bounds, or use one-click presets (`Whole Chip`, `Cols 0–249 & 250–399`, `4 Irradiation Row Zones`).
   - Select any combination of specific charges to compare `Mean`, `Std σ`, `Median`, `Active/Dead Counts`, `Hit Efficiency %`, plus pairwise `Δ<ToT>`, `Ratio B/A`, and `% Offset`.
   - GPU-accelerated ImPlot empirical charts: `Mean ToT vs Injected Charge` (discrete points + optional `±1σ` shaded band — no fits), overlaid `0.1-BC` ToT histograms (Density or Counts), and empirical `Δ<ToT>` curve.

3. **Specific Pixel Inspector & Comparator (`Pixel Inspector` Tab)**
   - Click any pixel on the 2D map (`Pick Pixel` tool) or enter `(Col, Row)` / `pixID` (`0..153599`) to pin multiple specific pixels.
   - Inspect each pixel's full empirical ZOH & Raw ToT traces overlaid directly against selected Region averages and Whole-Chip averages, with exact `ΔToT` and `Z-score` tables across chosen specific charges.

4. **7th / 8th Analysis Diagnostics & Exports (`Profiles & Diagnostics` and `Export & CERN ROOT` Tabs)**
   - Dynamic **Row Average Profile (384 Rows)** and **Column Average Profile (400 Columns)** with `Col 250` guide.
   - Multi-charge `0.1-BC` ToT distributions (Whole Chip or any Region) and `ImGuiListClipper`-accelerated searchable click-to-locate **Dead Pixel Table**.
   - Native Windows Save dialogs for **CSV comparison tables** and standalone **zero-fit CERN ROOT C++ Macros (`.C`)** with live preview & clipboard copy.

---

## Native C++ & CERN ROOT Architecture

| Component | Path | Role |
| :--- | :--- | :--- |
| **Native C++17 Core** | `src/itk_core.hpp`, `src/itk_core.cpp`, `src/itk_bin_format.h` | Zero-copy OS memory-mapped `.itkbin` reader (`CreateFileMapping`/`mmap`, `~0.15–0.45 ms` warm load), `#ifdef USE_CERN_ROOT` in-process `TFile`/`TTreeReader` (`ROOT::EnableImplicitMT()`) loader, fast reusable-buffer empirical analytics (`std::nth_element` exact medians, two-pass double-precision mean/population std, 160-bin histograms, row/col profiles, pixel comparator), CSV & zero-fit ROOT `.C` macro generators. |
| **Native Win32 / DX11 GUI** | `src/main.cpp`, `src/itk_ui.hpp`, `src/itk_ui.cpp`, `src/itk_colormaps.hpp` | Standalone 64-bit native desktop window (`~1.18 MB`), DirectX 11 GPU heatmap textures, Dear ImGui + ImPlot Masterboard. |
| **Native CERN ROOT Extractor** | `engine/itk_root_extractor.cpp`, `engine/extract_root_to_cache.C` | Standalone CERN ROOT C++17 extractor & macro for systems with CERN ROOT installed. |
| **Headless Verification CLI** | `src/itk_cli_verify.cpp` (`build/ITK_VerifyCLI.exe`) | Linked directly against `src/itk_core.cpp` for automated independent ground-truth testing. |
| **Optional ROOT-less Fallback** | `tools/root_to_itkbin.py` | Automatically invoked once only if opening an uncached `.root` file on a machine without CERN ROOT installed; once cached as `.itkbin`, subsequent opens are 100% native C++ in `< 1 ms`. |

---

## Build & Run

### Windows (MSVC 2019/2022 x64 — Recommended)
```bat
build_windows.bat
build\ITK_Masterboard.exe
:: Or pass a .root / .itkbin file directly:
build\ITK_Masterboard.exe --file "path\to\pixel_calib_scc7_7tot_6000e_1500Th.root"
```

### Cross-Platform CMake (Windows DX11 or Linux/macOS + Optional Native CERN ROOT)
```bash
# Standard build:
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel

# With native in-process CERN ROOT TFile/TTreeReader support:
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DUSE_CERN_ROOT=ON
cmake --build build --parallel
```

---

## Independent Mathematical Verification

Run the independent verification suite comparing the compiled native C++17 core (`build/ITK_VerifyCLI.exe`) directly against independent raw-ROOT `uproot` ground truth on both `Scc7` (pre-irradiated) and `Scc46` (post-irradiated):

```bash
python tests/verify_math.py
```

Verified benchmarks:
- **`Scc7` (`7ToT, 1500Th`):** `15` dead pixels; Raw @ `6 ke⁻` mean = `6.694716 BC` (`Cols 0–249`: `6.483530 BC`, `Cols 250–399`: `7.025723 BC`); ZOH @ `6 ke⁻` active mean = `6.575733 BC` (`153,585` active).
- **`Scc46` (`7ToT, 1500Th`):** `3,615` dead pixels; @ `6 ke⁻`: `5,734` unhit, `147,866` active, active mean = `6.967844 BC`, all-pixel mean = `6.707730 BC`; exact 4 irradiation row zones (`Rows 0–129`, `130–179`, `180–330`, `331–383`).
- **Zero-fit guarantee:** Automated scan verifies `0` occurrences of `TF1`, `curve_fit`, `polyfit`, `->Fit(`, or `least_squares` across all first-party source files and exported macros.
