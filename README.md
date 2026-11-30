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

- Whole-chip 2D map with raw or ZOH-reconstructed data, charge sweep controls, axis orientation toggle, and selectable colormaps.
- Region selection and comparison with unrestricted X/Y zoom, outlier-resistant plot framing, mean, median, standard deviation, active/dead counts, efficiency, and 0.1-BC histograms.
- Pixel inspector for pinning coordinates (`Col`, `Row`, or `pixID`) and comparing values against regions or the whole chip.
- Dedicated dead-pixel analysis with column/row histograms and CSV export.
- Selective batch export of publication-styled figures as PNG, SVG, or CERN ROOT `.C` macros (strictly empirical, no fit functions).

---

## Build from Source

### Windows (MSVC 2019/2022 x64)

```bat
build_windows.bat
build\Fireview.exe
```

### Windows release package

```bat
package_release.bat v1.3.4
```

This creates `dist\Fireview_v1.3.4_win64.zip` (static CRT, Windows OS system DLLs only, in-memory `miniz` ZLIB with archive/stdio APIs disabled).

### CMake

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

To link CERN ROOT instead of using the built-in reader:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DUSE_CERN_ROOT=ON
cmake --build build --parallel
```
