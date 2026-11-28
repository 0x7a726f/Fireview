#!/usr/bin/env python3
"""
ATLAS ITkPixV2 Masterboard Launcher (`app.py`).

Starts the local threaded HTTP server, auto-loads a calibration .root file if
specified (or discovered nearby), and opens a sleek desktop app window via
Edge/Chrome `--app=` mode with graceful fallback to the default web browser.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import threading
import time
import webbrowser
from pathlib import Path
from typing import Optional

APP_DIR = Path(__file__).resolve().parent
if str(APP_DIR) not in sys.path:
    sys.path.insert(0, str(APP_DIR))

from backend.server import create_server, discover_root_files, load_file_into_state


PREFERRED_DEFAULT_FILES = [
    "pixel_calib_scc7_7tot_6000e_1500Th.root",
    "pixel_calib_scc46_7tot_6000e_1500Th.root",
    "pixel_calib_scc46_5tot_6000e_1500Th.root",
]


def find_default_root_file() -> Optional[Path]:
    """Locate a preferred calibration .root file in the workspace if available."""
    search_dirs = [APP_DIR, APP_DIR.parent, Path.cwd()]
    for filename in PREFERRED_DEFAULT_FILES:
        for d in search_dirs:
            candidate = d / filename
            if candidate.is_file():
                return candidate.resolve()
    discovered = discover_root_files()
    if discovered:
        return Path(discovered[0]["path"])
    return None


def _find_chromium_app_browser() -> Optional[str]:
    """Find Edge or Chrome executable for native desktop `--app=` window mode."""
    candidates = []
    if sys.platform == "win32":
        prog_files = [
            os.environ.get("PROGRAMFILES", r"C:\Program Files"),
            os.environ.get("PROGRAMFILES(X86)", r"C:\Program Files (x86)"),
            os.environ.get("LOCALAPPDATA", ""),
        ]
        rel_paths = [
            r"Microsoft\Edge\Application\msedge.exe",
            r"Google\Chrome\Application\chrome.exe",
            r"BraveSoftware\Brave-Browser\Application\brave.exe",
        ]
        for base in prog_files:
            if not base:
                continue
            for rel in rel_paths:
                p = Path(base) / rel
                if p.is_file():
                    candidates.append(str(p))
    for name in ("msedge", "google-chrome", "chromium", "chromium-browser", "chrome"):
        found = shutil.which(name)
        if found:
            candidates.append(found)
    return candidates[0] if candidates else None


def open_desktop_window(url: str) -> None:
    """Open the Masterboard in an app-style desktop window or fallback browser."""
    browser_exe = _find_chromium_app_browser()
    if browser_exe:
        try:
            subprocess.Popen(
                [browser_exe, f"--app={url}", "--window-size=1520,940"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            return
        except OSError:
            pass
    webbrowser.open(url, new=1)


def parse_args(argv: Optional[list[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="ATLAS ITkPixV2 Calibration Masterboard GUI"
    )
    parser.add_argument(
        "--file",
        "-f",
        type=str,
        default=None,
        help="Path to a CERN .root calibration file to auto-load on startup.",
    )
    parser.add_argument(
        "--port",
        "-p",
        type=int,
        default=8765,
        help="Preferred local HTTP port (default: 8765; auto-picks free port if busy).",
    )
    parser.add_argument(
        "--no-browser",
        action="store_true",
        help="Start the local server without automatically opening a browser window.",
    )
    parser.add_argument(
        "--force-rebuild",
        action="store_true",
        help="Force regeneration of the .itkbin binary cache on startup load.",
    )
    return parser.parse_args(argv)


def main(argv: Optional[list[str]] = None) -> int:
    args = parse_args(argv)

    server, host, port = create_server(host="127.0.0.1", port=args.port)
    url = f"http://{host}:{port}"

    print("=" * 68)
    print("  ATLAS ITkPixV2 Calibration Masterboard (100% Offline, Zero-Fit)")
    print(f"  Server URL : {url}")
    print("=" * 68)

    initial_file: Optional[Path] = None
    if args.file:
        p = Path(args.file).expanduser().resolve()
        if p.is_file():
            initial_file = p
        else:
            print(f"[WARN] Requested file not found: {p}")
    else:
        initial_file = find_default_root_file()

    def _preload() -> None:
        if initial_file is not None:
            try:
                print(f"[LOAD] Loading {initial_file.name} ...")
                t0 = time.perf_counter()
                info = load_file_into_state(
                    str(initial_file), force_rebuild=args.force_rebuild
                )
                dt = (time.perf_counter() - t0) * 1000.0
                engine = info.get("engine", "unknown")
                n_q = info.get("n_charges", len(info.get("charges", [])))
                print(
                    f"[READY] Loaded {initial_file.name} ({n_q} charges, "
                    f"engine={engine}) in {dt:.1f} ms"
                )
            except Exception as exc:
                print(f"[WARN] Could not auto-load {initial_file}: {exc}")

    # Start server thread so the browser opens immediately while preload runs
    preload_thread = threading.Thread(target=_preload, daemon=True)
    preload_thread.start()

    if not args.no_browser:
        def _launch_ui() -> None:
            time.sleep(0.35)
            open_desktop_window(url)

        threading.Thread(target=_launch_ui, daemon=True).start()

    print("[INFO] Press Ctrl+C to stop the server.")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\n[INFO] Shutting down ITK App Masterboard server...")
    finally:
        server.shutdown()
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
