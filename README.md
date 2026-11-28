<p align="center">
  <img src="assets/fireview_icon.png" alt="Fireview Icon" width="112" />
</p>

<h1 align="center">Fireview</h1>
<p align="center">
  <strong>Native C++17 Calibration Masterboard for ATLAS ITkPixV2 (RD53C) Pixel Detectors</strong>
</p>

---

**Fireview** is a standalone, 100% native 64-bit **C++17** GPU-accelerated desktop workstation (`Win32 + DirectX 11 + Dear ImGui + ImPlot`) for inspecting **ATLAS ITkPixV2 (RD53C)** calibration `.root` files (`400 columns × 384 rows = 153,600 pixels`).

It includes a **built-in, zero-dependency C++17 CERN `.root` file reader** (`TFile` / `TBasket` / ZLIB) and zero-copy OS memory-mapped caching (`.itkbin`), so `Fireview.exe` opens calibration `.root` files directly on any Windows PC without installing CERN ROOT or Python. All diagnostics are strictly empirical (**zero fit functions**).

---

## Features

- **Whole-Chip 2D Master Map (`400 × 384`, 60+ FPS DirectX 11):**
  - Scrub smoothly across all injected charges (`1,000`–`33,000 e⁻`) with quick-jump buttons and Auto-Sweep.
  - Switch live between **ToT Map @ Selected Q**, **Least Charge (`ToT > 0`) Turn-on Map**, and **Always-Dead Pixels (`ToT = 0 ∀Q`)** with high-visibility vector markers and automatic `(col, row)` callouts.
  - Instant toggles for **ZOH Reconstructed** vs. **Raw Tree**, **Active Only (`ToT > 0`)** vs. **Include `ToT = 0`**, 5 colormaps, axis swap (`Row/Col`), and **Dark Graphite / Lab Light** workstation themes.
- **Arbitrary Multi-Region Comparison & Effortless Box Removal:**
  - Drag boxes directly on the 2D chip map, enter exact `(Col, Row)` bounds, or load presets (`Whole Chip`, `Cols 0–249 & 250–399`, `4 Irradiation Row Zones`).
  - Remove any drawn box via the `[x]` button on its map tag, short right-click context menu, inline chips below the map, or `Ctrl+Z` / `Delete`.
  - Compare `Mean`, `Std σ`, `Median`, `Active/Dead Counts`, `Hit Eff %`, `Δ<ToT>`, `Ratio B/A`, `% Offset`, `0.1-BC` step histograms, and empirical curves across chosen specific charges.
- **Coordinate Pixel Picker & Inspector:**
  - Pin pixels by typing `(Col, Row)` or `pixID` right in the main chip toolbar (`Enter` to pin, `Go` to zoom), or by clicking on the 2D map.
  - Compare pinned pixels directly against region and whole-chip averages (`ΔToT`, `Z-score`, ZOH vs. Raw empirical traces).
- **Dedicated Always-Dead Pixels Tab:**
  - Per-region dead breakdown, dead-pixels-per-column (`0–399`) and dead-pixels-per-row (`0–383`) histograms, searchable click-to-zoom table, and CSV export.
- **CERN / ATLAS Publication Diagram Export Studio (`Publication` Tab):**
  - Select any subset of **11 empirical diagrams** and batch-export to any folder in full **CERN / ATLAS publication styling** (inward ticks on all 4 axes, right-aligned X title, top-aligned `-90°` Y title, bold-italic `ATLAS` header, framed `TLegend`, optional external stats box — zero fits) as **Antialiased PNG**, **Vector SVG**, and/or a **Selective `ATLASStyle` CERN ROOT `.C` Macro**.

---

## Build from Source

### Windows (MSVC 2019/2022 x64)
```bat
build_windows.bat
build\Fireview.exe
```

### Standalone Static-CRT Release Package (Win64)
```bat
package_release.bat v1.3.0
```
Produces `dist\Fireview_v1.3.0_win64.zip` containing `Fireview.exe` (statically linked `/MT /O2 /GL /LTCG`, strictly Windows OS system DLLs only).

### Cross-Platform CMake (Optional In-Process CERN ROOT)
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel

# Optional: compile with native CERN ROOT TFile/TTreeReader linking
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DUSE_CERN_ROOT=ON
cmake --build build --parallel
```
