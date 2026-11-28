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

- Whole-chip 2D map with raw or reconstructed data, charge sweep controls, and selectable colormaps.
- Region selection and comparison using mean, median, standard deviation, active/dead counts, efficiency, and other measurements.
- Pixel inspector for pinning coordinates and comparing values with regions or the whole chip.
- Dedicated dead-pixel analysis with column and row histograms and CSV export.
- Batch export of plots as PNG, SVG, or CERN ROOT `.C` macros.

---

## Build from Source

### Windows (MSVC 2019/2022 x64)

```bat
build_windows.bat
build\Fireview.exe
```

### Windows release package

```bat
package_release.bat v1.3.3
```

This creates `dist\Fireview_v1.3.3_win64.zip`.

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
