# ITK — ATLAS ITkPixV2 Pure Native C++17 Calibration Masterboard

A **100% pure native 64-bit C++17 GPU-accelerated desktop GUI application** (`ITK_Masterboard.exe`) and **CERN ROOT C++ analytics engine** for exploring **ATLAS ITkPixV2 (RD53C)** pixel detector calibration `.root` files (`400 columns × 384 rows = 153,600 pixels`).

Built purely in **C++17** with **Win32 + DirectX 11 + Dear ImGui + ImPlot** (cross-platform CMake with OpenGL 3 + GLFW on Linux/macOS and native `#ifdef USE_CERN_ROOT` in-process `TFile`/`TTreeReader` linking).

Designed strictly around empirical pre-fit detector diagnostics (whole-chip 2D maps, arbitrary multi-region comparisons, specific pixel inspection, row/column profiles, turn-on charge maps, dead pixel locators, and `0.1-BC` ToT distributions — **strictly ZERO parametric fit functions anywhere**).

---

## Key Features

1. **GPU-Accelerated Whole-Chip 2D Master Map (`400 × 384`, 60+ FPS)**
   - Renders all `153,600` pixels directly via a `DXGI_FORMAT_R8G8B8A8_UNORM` GPU texture (`ID3D11Texture2D`) with nearest-neighbor sampling and automatic pixel grid at high zoom.
   - **Global Charge Scrubber** across all injected charges (`1,000 e⁻` to `33,000 e⁻` or any charge grid in the `.root` file) with Prev/Next steps, Auto-Sweep play/pause, and quick jumps (`1.5k`, `3k`, `6k MIP`, `9k`, `15k`, `30k`).
   - **3 Diagnostic Map Layers:** `ToT Map @ Selected Charge`, `Least Injected Charge with ToT > 0` (Turn-on map), and `Dead Pixels Map (ToT = 0 ∀Q)`.
   - Live 60 FPS hover readout (`Col`, `Row`, `pixID`, `ToT [BC]`, `Turn-on Q`, `Status`), scroll cursor-anchored zoom, right-drag pan, 5 colormaps (`Viridis`, `Plasma`, `Inferno`, `Turbo`, `CERN Bird`), axis swap (`X = Row, Y = Col` default matching 8th Analysis, or `X = Col, Y = Row`), Dark Slate / CERN Light themes, native Windows Open/Save dialogs, and window **Drag-and-Drop** (`WM_DROPFILES`).
   - Instant toggles for **ZOH Reconstructed** vs. **Raw Tree** (recovering plateau-deduplicated steps in pre-irradiated `Scc7`) and **Active Only (`ToT > 0`)** vs. **Include `ToT = 0`**.

2. **Arbitrary Multi-Region Selection & Specific-Charge Comparison (`Regions & Compare` Tab)**
   - Drag boxes directly on the 2D chip map to create arbitrary rectangular regions, enter exact `(Col min..max, Row min..max)` bounds, or use one-click presets (`Whole Chip`, `Cols 0–249 & 250–399`, `4 Irradiation Row Zones`).
   - Select any combination of specific charges to compare `Mean`, `Std σ`, `Median`, `Active/Dead Counts`, `Hit Efficiency %`, plus pairwise `Δ<ToT>`, `Ratio B/A`, and `% Offset`.
   - GPU-accelerated ImPlot empirical charts: `Mean ToT vs Injected Charge` (discrete points + optional `±1σ` shaded band — no fits), overlaid `0.1-BC` ToT histograms (Density or Counts), and empirical `Δ<ToT>` curve.

3. **Specific Pixel Inspector & Comparator (`Pixel Inspector` Tab)**
   - Click any pixel on the 2D map (`Pick Pixel` tool) or enter `(Col, Row)` / `pixID` (`0..153599`) to pin multiple specific pixels.
   - Inspect each pixel's full empirical ZOH & Raw ToT traces overlaid directly against selected Region averages and Whole-Chip averages, with exact `ΔToT` and `Z-score` tables across chosen specific charges.

4. **Always-Dead Pixels View & Dedicated Tab (`ToT = 0 ∀Q`)**
   - High-visibility vector crimson markers on the 2D chip map (`7×7 px` with automatic anti-overlap `(c,r)` callout labels when `N ≤ 40`, `3×3 px` when `N > 100`), optional `Dead Overlay` on any map layer, and a dedicated **Always-Dead** tab with per-region dead counts, dead-per-column/row histograms, click-to-zoom table, and CSV export.

5. **CERN / ATLAS Publication Diagram Export Studio (`Publication` Tab & `File -> Export CERN Publication Diagrams...`)**
   - Dedicated selective export region where you check any subset of **11 empirical diagrams** (2D ToT Map, Turn-on Map, Always-Dead Map, Mean ToT vs Charge, `Δ<ToT>`, Region ToT Histograms, Multi-Charge Histograms, Pixel vs Region Traces, Row Profile, Column Profile, Dead Spatial Profiles).
   - Renders natively in pure C++17 using full **CERN / ATLAS publication template** styling (pure white canvas, inward major/minor ticks on all 4 axes, right-aligned X title, top-aligned `-90°` Y title, bold-italic `ATLAS` + status header, framed `TLegend`, optional external stats box outside the plot frame — **strictly zero fit functions**).
   - Batch-exports directly to any chosen folder as **Antialiased High-Res PNG** (Win32 GDI+, `1200×800` / `1800×1200` / `2400×1600`), **Cross-Platform Vector SVG**, and/or a **Selective `ATLASStyle` CERN ROOT `.C` Macro**.

---

## Pure C++17 & CERN ROOT Project Layout

| Component | Path | Role |
| :--- | :--- | :--- |
| **Native C++17 Core & Built-In ROOT Reader** | `src/itk_core.hpp`, `src/itk_core.cpp`, `src/itk_native_root.hpp`, `src/itk_native_root.cpp`, `third_party/miniz/` | **Zero-dependency built-in C++17 CERN `.root` (`TFile`/`TBasket`/ZLIB) reader** (~0.9 s cold parse on any PC with no CERN ROOT installed), zero-copy OS memory-mapped `.itkbin` cache (`~0.35 ms` warm load), optional `#ifdef USE_CERN_ROOT` in-process `TFile`/`TTreeReader` (`ROOT::EnableImplicitMT()`), reusable-buffer empirical analytics (`std::nth_element` exact medians, double-precision mean/population std, 160-bin histograms, row/col profiles, pixel comparator), CSV & zero-fit ROOT `.C` macro generators. |
| **Native Win32 / DX11 GUI** | `src/main.cpp`, `src/itk_ui.hpp`, `src/itk_ui.cpp`, `src/itk_colormaps.hpp` | Standalone 64-bit native desktop window (`~1.18 MB`), DirectX 11 GPU heatmap textures, Dear ImGui + ImPlot Masterboard. |
| **CERN ROOT Extractor** | `engine/itk_root_extractor.cpp`, `engine/extract_root_to_cache.C`, `engine/Makefile` | Native CERN ROOT C++17 extractor & macro converting `.root` trees into `.itkbin` binary caches. |
| **C++ Verification & CLI** | `tests/verify_core.cpp`, `src/itk_cli_verify.cpp` | Native C++17 unit/benchmark test suite (`ITK_TestCore.exe`) and headless JSON/binary CLI (`ITK_VerifyCLI.exe`). |

---

## Build & Run

### Windows (MSVC 2019/2022 x64)
```bat
build_windows.bat
build\ITK_TestCore.exe
build\ITK_Masterboard.exe
:: Or pass a .root / .itkbin file directly:
build\ITK_Masterboard.exe --file "path\to\pixel_calib_scc7_7tot_6000e_1500Th.root"
```

### Cross-Platform CMake (Windows DX11 or Linux/macOS + Native CERN ROOT)
```bash
# With native in-process CERN ROOT TFile/TTreeReader support (recommended where ROOT is installed):
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DUSE_CERN_ROOT=ON
cmake --build build --parallel

# Standalone C++17 build (reads .itkbin caches directly and auto-uses `root` CLI if on PATH):
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```
