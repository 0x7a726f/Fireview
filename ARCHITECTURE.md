# ITK App — Native C++17 Architecture & Data Contract

## Core Rules
1. **Pixel Geometry (ATLAS ITkPixV2 / RD53C):**
   - `N_COLS = 400` (`0..399`), `N_ROWS = 384` (`0..383`), `TOTAL_PIXELS = 153,600`.
   - Column-first ROOT ordering: `col = pixID / 384`, `row = pixID % 384`, `pixID = col * 384 + row`.
2. **NO FIT FUNCTIONS ANYWHERE:**
   - Strictly zero `TF1`, `curve_fit`, `->Fit(`, `.Fit(`, `polyfit`, or parametric curve fitting anywhere in the C++ core, DX11/ImGui GUI, or exported ROOT `.C` macros.
3. **100% Native C++17 Desktop Stack:**
   - `src/main.cpp` — Win32 + DirectX 11 + `WM_DROPFILES` + native Open/Save dialogs + Dear ImGui + ImPlot host loop.
   - `src/itk_ui.hpp`, `src/itk_ui.cpp`, `src/itk_colormaps.hpp` — GPU-accelerated 2D chip map (`ID3D11Texture2D`) & 4-tab empirical Masterboard workbench.
   - `src/itk_core.hpp`, `src/itk_core.cpp`, `src/itk_bin_format.h` — OS memory-mapped `.itkbin` reader (`CreateFileMapping`/`mmap`), `#ifdef USE_CERN_ROOT` in-process `TFile`/`TTreeReader` loader, reusable-buffer empirical analytics, CSV & zero-fit CERN ROOT `.C` macro generators.
   - `src/itk_cli_verify.cpp` — Headless native C++ verification CLI linked directly to `src/itk_core.cpp`.
   - `engine/itk_root_extractor.cpp`, `engine/extract_root_to_cache.C` — Standalone native CERN ROOT C++ extractor & macro.
   - `tools/root_to_itkbin.py` — Optional one-time fallback `.root -> .itkbin` converter for hosts without CERN ROOT installed.
   - `third_party/imgui/`, `third_party/implot/` — Vendored MIT C++ GUI & scientific plotting libraries.
   - `tests/verify_math.py` — Independent ground-truth numerical & zero-fit verification suite.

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
