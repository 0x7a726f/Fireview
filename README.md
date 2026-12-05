<p align="center">
  <img src="assets/fireview_icon.png" alt="Fireview Icon" width="112" />
</p>

<h1 align="center">Fireview</h1>
<p align="center">
  <strong>C++17 calibration viewer for ATLAS ITkPixV2 (RD53C) pixel detectors</strong>
</p>

---

Fireview is a desktop application for inspecting ATLAS ITkPixV2 calibration `.root` files. It reads the 400 x 384 pixel array directly, without requiring CERN ROOT or Python.

It includes a built-in C++ `.root` reader and memory-mapped cache.

---

## Features

- GPU-accelerated 2D chip map (DirectX 11 compute shaders with automatic CPU fallback), raw or ZOH-reconstructed data, charge sweep controls, axis toggle, and colormaps.
- Multi-threaded `.root` reader, region analytics, incremental charge scrubbing, and parallel batch export.
- Region selection and comparison with free X/Y zoom, mean, median, standard deviation, active/dead counts, active pixel fraction, overlap-aware statistical standard error, and 0.1-BC histograms.
- Pixel inspector for pinning coordinates (`Col`, `Row`, or `pixID`) against regions or the whole chip with empirical pull [RMS] metrics.
- Dead-pixel analysis with column/row histograms and CSV export.
- Unified Export tab for CSV data tables and batch figures as PNG, SVG, or CERN ROOT `.C` macros.

---

## Build from Source

### Windows (MSVC 2019/2022 x64)

```bat
build_windows.bat
build\Fireview.exe
```

### Windows release package

```bat
package_release.bat v1.5.3
```

This creates `dist\Fireview_v1.5.3_win64.zip` (v1.5.3 uses dynamic `FontScaleDpi` scaling across monitors, hardens native `.root` basket/decompression bounds and DX11 resize recovery, ensures full ROOT macro colormap/TLatex/edge-case parity, enforces NaN gaps in ImPlot traces/profiles, and fixes status bar and HiDPI wrapping).

### CMake (Windows Win32 / DirectX 11)

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

To link CERN ROOT instead of using the built-in reader:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DUSE_CERN_ROOT=ON
cmake --build build --parallel
```
