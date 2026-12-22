<p align="center">
  <img src="assets/fireview_icon.png" alt="Fireview Icon" width="112" />
</p>

<h1 align="center">Fireview</h1>
<p align="center">
  <strong>C++17 calibration viewer for ATLAS ITkPixV2 (RD53C) pixel detectors — <code>.root</code> &amp; YARR <code>.json</code> compatible</strong>
</p>

---

Fireview is a standalone desktop application for inspecting ATLAS ITkPixV2 calibration `.root` files and YARR ToT scan `.json` files (both **plain single-energy 2D maps** and **multi-energy charge sweeps**). It reads the full `400 x 384` pixel matrix (`153,600` pixels, with zero row truncation) directly in pure C++17, without requiring CERN ROOT, Python, or external JSON libraries.

It includes a built-in C++ `.root` reader, a streaming C++17 YARR `.json` parser, and a memory-mapped `.itkbin` cache.

---

## Supported Input Formats

| Format | Examples | Notes |
| --- | --- | --- |
| **CERN ROOT Calibration Tree** (`.root`) | `pixel_calib_*.root` (`CalibrationTree`) | Built-in zero-dependency C++17 TFile/TBasket reader (ZLIB & uncompressed) or optional `-DUSE_CERN_ROOT=ON`. |
| **YARR 1-Energy ToT Map** (`.json`) | `0x*_MeanTotMap.json` (YARR v1.6.6+) and `0x*_MeanTotMap-0.json` (YARR v1.6.1) | Reads full `400 x 384` `Histo2d` matrix. Auto-detects injected charge (`targetCharge` from sibling `scanLog.json`, `InjCap`/`VcalPar` from `.json.after`, or filename tokens; falls back to `6,000 e-`). |
| **YARR Multi-Energy Sweep Folder** | `3D_ToT_Scans/` with `*_std_totscan/` subfolders or `20UPIM*/` module trees | Open via **File -> Open JSON Sweep / Module Folder...** (`Ctrl+Shift+O`), **Folder...**, or drag-and-drop a folder. Groups scans by `(module, chip)` and sorts ascending by `targetCharge`. |
| **Auto-Detected Sibling Sweep** | Opening one `0x*_MeanTotMap*.json` inside a sweep tree | Loads immediately as a 1-energy map and offers a one-click **Load N-Q Sweep** toolbar button whenever sibling `*_std_totscan` runs exist for the same chip. |
| **Multi-Select / Multi-Drop JSON Sweep** | Selecting or dragging multiple `.json` files at once | Multi-select in **Open...** (`Ctrl+O`) or drag-and-drop multiple `.json` maps onto the window to assemble an on-the-fly charge sweep. |
| **Self-Contained Sweep JSON** (`.json`) | `{"Charges":[...],"Maps":[...]}` or `{"scans":[{"charge":...,"Data":...}]}` | Directly parsed into a multi-charge cube from a single `.json` file. |
| **Fireview Binary Cache** (`.itkbin`) | `.itk_cache/*.itkbin` | Instant memory-mapped reload (~0.4 ms). |

Non-2D JSON files (such as `Histo1d`, `scanLog.json`, or chip configs) are validated and rejected with clear diagnostic messages without disturbing any currently loaded dataset.

---

## Features

- GPU-accelerated 2D chip map (DirectX 11 compute shaders with automatic CPU fallback), raw or ZOH-reconstructed data, charge sweep controls (and dedicated `Single Q` readout for 1-energy JSONs), axis toggle, and colormaps.
- Multi-threaded `.root` and `.json` sweep readers, region analytics, incremental charge scrubbing, and parallel batch export.
- Searchable **YARR JSON Dataset Picker** modal (`Folder...` / `Chips...`) for browsing multi-module production batches (R0 / R0.5 sweeps and 6 ke- tuning scans).
- Region selection and comparison with free X/Y zoom, mean, median, standard deviation, active/dead counts, active pixel fraction, overlap-aware statistical standard error, and 0.1-BC histograms.
- Pixel inspector for pinning coordinates (`Col`, `Row`, or `pixID`) against regions or the whole chip with empirical pull [RMS] metrics.
- Dead-pixel analysis with column/row histograms and CSV export.
- Unified Export tab for CSV data tables and batch figures as PNG, SVG, or standalone CERN ROOT `.C` macros (emitting `ReadYarrJson2D` automatically for JSON sources and `TTreeReader` for ROOT sources).

---

## Command-Line & Drag-and-Drop Usage

```bat
:: Open a single .root, .json, or .itkbin file
Fireview.exe path\to\0x35a78_MeanTotMap.json

:: Open and browse a YARR sweep or production module folder
Fireview.exe path\to\3D_ToT_Scans

:: Assemble a sweep from explicit JSON files
Fireview.exe q1000.json q3000.json q6000.json q15000.json
```

---

## Build from Source

### Windows (MSVC 2019/2022 x64)

```bat
build_windows.bat
build\Fireview.exe
```

### Windows release package

```bat
package_release.bat v1.6.0
```

This creates `dist\Fireview_v1.6.0_win64.zip` (v1.6.0 adds zero-dependency C++17 YARR `.json` support for plain single-energy maps, multi-folder charge sweeps, sibling-sweep auto-detection, multi-select/drop sweeps, self-contained sweep JSONs, full 400x384 matrix ingestion, and JSON-compatible ROOT `.C` macro export — building on v1.5.3's dynamic `FontScaleDpi` scaling, hardened `.root` decompression, DX11 resize recovery, overlap-aware SE, and full UTF-8 Unicode path support).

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
