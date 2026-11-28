/* ============================================================================
 * ATLAS ITkPixV2 Masterboard — 100% Offline Interactive Frontend Engine
 * Pure HTML5 Canvas + Vanilla ES2020 · 60 FPS Chip Map · Zero External CDNs
 * STRICTLY ZERO FIT FUNCTIONS ANYWHERE (100% Empirical Data & Statistics)
 * ============================================================================ */

(() => {
  "use strict";

  const N_COLS = 400;
  const N_ROWS = 384;
  const TOTAL_PIXELS = N_COLS * N_ROWS;
  const HIST_BINS = 160;
  const HIST_MIN = 0.0;
  const HIST_MAX = 16.0;
  const HIST_BIN_W = 0.1;

  const PALETTE_ACCENTS = [
    "#38bdf8", "#f59e0b", "#10b981", "#a855f7",
    "#f43f5e", "#06b6d4", "#eab308", "#ec4899",
    "#60a5fa", "#34d399", "#fb923c", "#c084fc",
  ];

  // --------------------------------------------------------------------------
  // 1. Scientific 256-Entry Colormap Lookup Tables (100% Offline)
  // --------------------------------------------------------------------------

  const COLORMAP_STOPS = {
    viridis: [
      [0.0, [68, 1, 84]], [0.13, [72, 40, 120]], [0.25, [62, 74, 137]],
      [0.38, [49, 104, 142]], [0.5, [38, 130, 142]], [0.63, [31, 158, 137]],
      [0.75, [53, 183, 121]], [0.88, [109, 205, 89]], [1.0, [253, 231, 37]],
    ],
    plasma: [
      [0.0, [13, 8, 135]], [0.14, [75, 3, 161]], [0.29, [125, 3, 168]],
      [0.43, [168, 34, 150]], [0.57, [203, 70, 121]], [0.71, [229, 107, 93]],
      [0.86, [248, 148, 65]], [1.0, [240, 249, 33]],
    ],
    inferno: [
      [0.0, [0, 0, 4]], [0.14, [27, 12, 65]], [0.29, [74, 12, 107]],
      [0.43, [120, 28, 109]], [0.57, [165, 44, 96]], [0.71, [207, 68, 70]],
      [0.86, [237, 105, 37]], [0.95, [251, 155, 6]], [1.0, [252, 255, 164]],
    ],
    turbo: [
      [0.0, [48, 18, 59]], [0.125, [70, 107, 227]], [0.25, [40, 188, 235]],
      [0.375, [50, 242, 152]], [0.5, [164, 252, 60]], [0.625, [238, 207, 58]],
      [0.75, [251, 126, 33]], [0.875, [208, 47, 5]], [1.0, [122, 4, 3]],
    ],
    bird: [
      // Authentic CERN ROOT kBird palette stops
      [0.0, [53, 42, 135]], [0.125, [15, 92, 221]], [0.25, [18, 125, 216]],
      [0.375, [7, 156, 207]], [0.5, [21, 177, 180]], [0.625, [89, 189, 140]],
      [0.75, [165, 190, 107]], [0.875, [225, 185, 82]], [1.0, [249, 251, 14]],
    ],
  };

  const COLORMAPS = {};
  for (const [name, stops] of Object.entries(COLORMAP_STOPS)) {
    const lut = new Uint8Array(256 * 3);
    for (let i = 0; i < 256; i++) {
      const t = i / 255;
      let s0 = stops[0];
      let s1 = stops[stops.length - 1];
      for (let k = 0; k < stops.length - 1; k++) {
        if (t >= stops[k][0] && t <= stops[k + 1][0]) {
          s0 = stops[k];
          s1 = stops[k + 1];
          break;
        }
      }
      const span = Math.max(1e-9, s1[0] - s0[0]);
      const f = (t - s0[0]) / span;
      lut[i * 3] = Math.round(s0[1][0] + f * (s1[1][0] - s0[1][0]));
      lut[i * 3 + 1] = Math.round(s0[1][1] + f * (s1[1][1] - s0[1][1]));
      lut[i * 3 + 2] = Math.round(s0[1][2] + f * (s1[1][2] - s0[1][2]));
    }
    COLORMAPS[name] = lut;
  }

  // --------------------------------------------------------------------------
  // 2. Global Masterboard State
  // --------------------------------------------------------------------------

  const STATE = {
    info: null, // active dataset metadata
    charges: [],
    chargeIdx: 16,
    mode: "zoh", // "zoh" | "raw"
    includeZero: false,
    theme: "dark",

    // Map viewer settings
    layer: "tot", // "tot" | "least_charge" | "dead"
    tool: "region", // "region" | "pixel" | "pan"
    colormap: "viridis",
    swapAxes: false, // false => X=Row[0..383], Y=Col[0..399] (8th Analysis default)
    fixedScale: true, // true => 0..15 BC for ToT map
    zoom: { scale: 1, panX: 0, panY: 0 },
    hoverPix: null, // { col, row }
    dragRect: null, // { c0, r0, c1, r1 }
    highlightedRegionId: null,

    // Binary buffers (Float32Array / Uint8Array)
    mapCache: new Map(), // `${mode}:${chargeIdx}` -> Float32Array
    currentTotBuf: null,
    leastChargeBuf: null,
    deadMaskBuf: null,
    deadPixels: [],

    // Regions & Pixels & Specific Charges
    nextRegionId: 1,
    regions: [],
    selectedCharges: [], // array of charge indices
    pinnedPixels: [], // [{ col, row, pix_id, color }]

    // Analytics cache
    chipSummary: null,
    regionCompare: null,
    pixelInspect: null,

    // UI state
    activeTab: "regions",
    histNorm: "density",
    mcHistNorm: "density",
    multiChargeScope: "chip", // "chip" or region id
    deltaIdxA: 0,
    deltaIdxB: 1,
    playing: false,
    playTimer: null,
    macroFilename: "itk_masterboard.C",
    macroCode: "",

    // Chart hover / redraw registry
    chartMeta: new Map(),
  };

  // Offscreen heatmap canvas cache
  const offscreenMap = document.createElement("canvas");
  const offscreenCtx = offscreenMap.getContext("2d");
  let mapImageDirty = true;
  let mapBoundsCache = { vmin: 0, vmax: 15 };
  let mapPlotRect = { x: 64, y: 30, w: 300, h: 300 };

  // Request sequence guards (prevent stale out-of-order responses while scrubbing)
  let mapSeq = 0;
  let summarySeq = 0;
  let regionSeq = 0;
  let pixelSeq = 0;
  let scrubDebounce = null;

  // --------------------------------------------------------------------------
  // 3. DOM Helpers & Formatting Utilities
  // --------------------------------------------------------------------------

  const $ = (id) => document.getElementById(id);

  function fmtNum(v, digits = 3) {
    if (v === null || v === undefined || Number.isNaN(v)) return "—";
    return Number(v).toFixed(digits);
  }

  function fmtSigned(v, digits = 3) {
    if (v === null || v === undefined || Number.isNaN(v)) return "—";
    const n = Number(v);
    return (n >= 0 ? "+" : "") + n.toFixed(digits);
  }

  function fmtCharge(q) {
    if (q === null || q === undefined || Number.isNaN(q)) return "—";
    return `${Math.round(q).toLocaleString()} e⁻`;
  }

  function fmtChargeShort(q) {
    if (q === null || q === undefined || Number.isNaN(q)) return "—";
    if (q >= 1000) {
      const k = q / 1000;
      return Number.isInteger(k) ? `${k}k` : `${k.toFixed(1)}k`;
    }
    return `${Math.round(q)}`;
  }

  function clamp(v, lo, hi) {
    return Math.max(lo, Math.min(hi, v));
  }

  function nearestChargeIndex(targetQ) {
    if (!STATE.charges.length) return 0;
    let bestIdx = 0;
    let bestDiff = Infinity;
    for (let i = 0; i < STATE.charges.length; i++) {
      const d = Math.abs(STATE.charges[i] - targetQ);
      if (d < bestDiff) {
        bestDiff = d;
        bestIdx = i;
      }
    }
    return bestIdx;
  }

  function getThemeColors() {
    const cs = getComputedStyle(document.documentElement);
    return {
      bgCanvas: cs.getPropertyValue("--bg-canvas").trim() || "#080d17",
      bgCard: cs.getPropertyValue("--bg-card").trim() || "#152137",
      border: cs.getPropertyValue("--border").trim() || "#223250",
      textPrimary: cs.getPropertyValue("--text-primary").trim() || "#eef4ff",
      textSecondary: cs.getPropertyValue("--text-secondary").trim() || "#a5b8d6",
      textMuted: cs.getPropertyValue("--text-muted").trim() || "#6e83a8",
      accent: cs.getPropertyValue("--accent").trim() || "#2d8cff",
      accent2: cs.getPropertyValue("--accent-2").trim() || "#38bdf8",
      danger: cs.getPropertyValue("--danger").trim() || "#ef4444",
      emerald: cs.getPropertyValue("--emerald").trim() || "#10b981",
      amber: cs.getPropertyValue("--amber").trim() || "#f59e0b",
      isLight: document.documentElement.getAttribute("data-theme") === "light",
    };
  }

  function hexToRgba(hex, alpha) {
    const clean = (hex || "#38bdf8").replace("#", "");
    const num = parseInt(clean.length === 3
      ? clean.split("").map((c) => c + c).join("")
      : clean, 16);
    const r = (num >> 16) & 255;
    const g = (num >> 8) & 255;
    const b = num & 255;
    return `rgba(${r},${g},${b},${alpha})`;
  }

  function setLoading(on) {
    const bar = $("loadingBar");
    if (!bar) return;
    if (on) {
      bar.classList.remove("done");
      bar.classList.add("active");
    } else {
      bar.classList.remove("active");
      bar.classList.add("done");
      setTimeout(() => bar.classList.remove("done"), 300);
    }
  }

  function showToast(msg, kind = "info") {
    const container = $("toastContainer");
    const el = document.createElement("div");
    el.className = `toast ${kind === "error" ? "toast-error" : kind === "success" ? "toast-success" : ""}`;
    el.textContent = msg;
    container.appendChild(el);
    setTimeout(() => {
      el.style.opacity = "0";
      el.style.transition = "opacity 0.25s ease";
      setTimeout(() => el.remove(), 260);
    }, 3400);
  }

  // --------------------------------------------------------------------------
  // 4. API Client & Defensive Response Normalizers
  // --------------------------------------------------------------------------

  async function apiJson(url, options = {}) {
    const resp = await fetch(url, options);
    const data = await resp.json().catch(() => ({}));
    if (!resp.ok) {
      throw new Error(data.error || `HTTP ${resp.status} for ${url}`);
    }
    return data;
  }

  async function apiBinary(url) {
    const resp = await fetch(url);
    if (!resp.ok) {
      let errText = `HTTP ${resp.status}`;
      try {
        const j = await resp.json();
        if (j.error) errText = j.error;
      } catch (_) {}
      throw new Error(errText);
    }
    const buf = await resp.arrayBuffer();
    return { buf, headers: resp.headers };
  }

  function normalizeStepStats(st, fallbackTotal = TOTAL_PIXELS) {
    if (!st) {
      return {
        mean: null, std: null, median: null,
        active_count: 0, zero_count: 0, missing_count: 0,
        hit_eff_pct: 0,
      };
    }
    const mean = st.mean ?? null;
    const std = st.std ?? st.std_dev ?? null;
    const median = st.median ?? null;
    const active = st.active_count ?? st.active_pixels ?? st.n_active ?? 0;
    const eff = st.hit_eff_pct ?? st.hit_efficiency_pct ?? (fallbackTotal > 0 ? (100 * active) / fallbackTotal : 0);
    return {
      mean,
      std,
      median,
      active_count: active,
      zero_count: st.zero_count ?? 0,
      missing_count: st.missing_count ?? 0,
      hit_eff_pct: eff,
    };
  }

  function normalizeChipSummary(raw) {
    const base = raw.summary ? raw.summary : raw;
    const st = normalizeStepStats(base, TOTAL_PIXELS);
    return {
      ...st,
      dead_count: raw.dead_count ?? raw.total_dead_pixels ?? raw.n_dead_all_pulses ?? STATE.deadPixels.length,
      row_means: raw.row_means || raw.row_profile || [],
      col_means: raw.col_means || raw.col_profile || [],
      hist_counts: raw.hist_counts || raw.histogram_counts || [],
      hist_density: raw.hist_density || raw.histogram_density || [],
      full_curve: Array.isArray(raw.full_curve) ? raw.full_curve : [],
      compute_time_ms: raw.cpp_timing_ms ?? raw.timing_ms ?? raw.compute_time_ms ?? raw.elapsed_ms ?? null,
    };
  }

  function normalizeRegionCompare(raw, requestedRegions) {
    const rawRegions = raw.regions || [];
    const normalizedRegions = rawRegions.map((rr, idx) => {
      const req = requestedRegions[idx] || {};
      const colMin = rr.col_min ?? req.col_min ?? 0;
      const colMax = rr.col_max ?? req.col_max ?? 399;
      const rowMin = rr.row_min ?? req.row_min ?? 0;
      const rowMax = rr.row_max ?? req.row_max ?? 383;
      const totalPixels = rr.n_pixels ?? rr.total_pixels ?? (colMax - colMin + 1) * (rowMax - rowMin + 1);
      const deadPixels = rr.n_dead_all_pulses ?? rr.dead_pixels ?? rr.n_dead ?? 0;

      // Full curve across all charges
      let fullCurve = [];
      if (Array.isArray(rr.full_curve)) {
        fullCurve = rr.full_curve.map((s) => normalizeStepStats(s, totalPixels));
      } else if (Array.isArray(rr.mean_vs_charge)) {
        const means = rr.mean_vs_charge;
        const stds = rr.std_vs_charge || [];
        const meds = rr.median_vs_charge || [];
        const acts = rr.active_vs_charge || rr.active_counts || [];
        fullCurve = means.map((m, i) =>
          normalizeStepStats({ mean: m, std: stds[i] ?? null, median: meds[i] ?? null, active_count: acts[i] ?? 0 }, totalPixels)
        );
      }

      // Specific charges detail map: qIdx -> { summary, hist_counts, hist_density, row_means, col_means }
      const atCharges = {};
      if (Array.isArray(rr.at_charges)) {
        for (const item of rr.at_charges) {
          const qi = Number(item.charge_idx);
          atCharges[qi] = {
            charge_idx: qi,
            charge: item.charge ?? STATE.charges[qi],
            ...normalizeStepStats(item.summary || item, totalPixels),
            hist_counts: item.hist_counts || [],
            hist_density: item.hist_density || [],
            row_means: item.row_means || [],
            col_means: item.col_means || [],
          };
        }
      } else if (rr.at_charges && typeof rr.at_charges === "object") {
        for (const [k, item] of Object.entries(rr.at_charges)) {
          const qi = Number(k);
          atCharges[qi] = {
            charge_idx: qi,
            charge: item.charge ?? STATE.charges[qi],
            ...normalizeStepStats(item.summary || item, totalPixels),
            hist_counts: item.hist_counts || [],
            hist_density: item.hist_density || [],
            row_means: item.row_means || [],
            col_means: item.col_means || [],
          };
        }
      } else if (rr.selected_charges && typeof rr.selected_charges === "object") {
        for (const [k, item] of Object.entries(rr.selected_charges)) {
          const qi = Number(k);
          atCharges[qi] = {
            charge_idx: qi,
            charge: item.charge ?? STATE.charges[qi],
            ...normalizeStepStats(item.summary || item, totalPixels),
            hist_counts: item.hist_counts || [],
            hist_density: item.hist_density || [],
            row_means: item.row_means || [],
            col_means: item.col_means || [],
          };
        }
      }

      return {
        id: req.id ?? rr.id ?? idx,
        name: req.name || rr.name || `Region ${idx + 1}`,
        color: req.color || rr.color || PALETTE_ACCENTS[idx % PALETTE_ACCENTS.length],
        col_min: colMin,
        col_max: colMax,
        row_min: rowMin,
        row_max: rowMax,
        total_pixels: totalPixels,
        dead_pixels: deadPixels,
        full_curve: fullCurve,
        at_charges: atCharges,
      };
    });

    return {
      regions: normalizedRegions,
      compute_time_ms: raw.cpp_timing_ms ?? raw.timing_ms ?? raw.compute_time_ms ?? raw.elapsed_ms ?? null,
    };
  }

  function normalizePixelInspect(raw, requestedPixels) {
    const rawPixels = raw.pixels || [];
    const chipFull = STATE.chipSummary?.full_curve || [];
    const chipMeans = raw.chip_mean_vs_charge || (chipFull.length ? chipFull.map((s) => s.mean ?? null) : []);
    const chipStds = raw.chip_std_vs_charge || (chipFull.length ? chipFull.map((s) => s.std ?? null) : []);

    const normPixels = rawPixels.map((rp, idx) => {
      const req = requestedPixels[idx] || {};
      const pidVal = rp.pixID ?? rp.pix_id;
      const col = rp.col ?? req.col ?? Math.floor((pidVal ?? 0) / N_ROWS);
      const row = rp.row ?? req.row ?? ((pidVal ?? 0) % N_ROWS);
      const pixId = pidVal ?? col * N_ROWS + row;
      return {
        col,
        row,
        pix_id: pixId,
        color: req.color || PALETTE_ACCENTS[(idx + 4) % PALETTE_ACCENTS.length],
        is_dead: Boolean(rp.is_dead_all_pulses ?? rp.is_dead),
        least_charge: rp.least_charge ?? rp.turn_on_charge ?? null,
        zoh_trace: rp.full_curve_zoh || rp.tot_zoh || rp.zoh_trace || rp.tot_vs_charge || [],
        raw_trace: rp.full_curve_raw || rp.tot_raw || rp.raw_trace || [],
        at_charges: rp.at_charges || [],
        region_comparisons: rp.region_comparisons || rp.vs_regions || null,
      };
    });

    return {
      pixels: normPixels,
      chip_mean_vs_charge: chipMeans,
      chip_std_vs_charge: chipStds,
    };
  }

  // --------------------------------------------------------------------------
  // 5. Data Loading & Dataset Lifecycle
  // --------------------------------------------------------------------------

  async function refreshFileList() {
    try {
      const data = await apiJson("/api/discover");
      const files = data.files || [];
      const sel = $("fileSelect");
      sel.innerHTML = "";
      if (!files.length) {
        const opt = document.createElement("option");
        opt.value = "";
        opt.textContent = "No .root files found — click Open .root File…";
        sel.appendChild(opt);
        return;
      }
      for (const f of files) {
        const opt = document.createElement("option");
        opt.value = f.path;
        opt.textContent = `${f.name} (${f.size_mb.toFixed(1)} MB)`;
        if (f.is_active) opt.selected = true;
        sel.appendChild(opt);
      }
    } catch (err) {
      console.warn("Discover failed:", err);
    }
  }

  async function loadRootFile(path, forceRebuild = false) {
    if (!path) return;
    stopAutoPlay();
    setLoading(true);
    try {
      const info = await apiJson("/api/load", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ path, force_rebuild: forceRebuild }),
      });
      await onDatasetLoaded(info);
      showToast(`Loaded ${info.filename || path} (${info.load_time_ms} ms)`, "success");
    } catch (err) {
      showToast(`Load failed: ${err.message}`, "error");
    } finally {
      setLoading(false);
    }
  }

  async function uploadRootFile(file) {
    if (!file) return;
    stopAutoPlay();
    setLoading(true);
    showToast(`Uploading ${file.name}…`);
    try {
      const resp = await fetch("/api/upload", {
        method: "POST",
        headers: {
          "Content-Type": "application/octet-stream",
          "X-Filename": encodeURIComponent(file.name),
        },
        body: file,
      });
      const info = await resp.json();
      if (!resp.ok) throw new Error(info.error || "Upload failed");
      await onDatasetLoaded(info);
      showToast(`Uploaded & loaded ${info.filename || file.name}`, "success");
    } catch (err) {
      showToast(`Upload failed: ${err.message}`, "error");
    } finally {
      setLoading(false);
    }
  }

  async function onDatasetLoaded(info) {
    STATE.info = info;
    STATE.charges = (info.charges || []).map(Number);
    STATE.mapCache.clear();
    STATE.currentTotBuf = null;
    STATE.leastChargeBuf = null;
    STATE.deadMaskBuf = null;
    STATE.deadPixels = [];

    // Update header badge
    const engineLabel = info.engine || info.backend || (info.cpp_kernel ? "C++ -O3" : "NumPy");
    const lt = info.load_time_ms != null ? `${Math.round(info.load_time_ms)} ms` : "";
    $("engineBadge").textContent = lt ? `${engineLabel} · ${lt}` : engineLabel;
    $("mapEmptyState").classList.add("hidden");

    // Configure charge slider
    const slider = $("chargeSlider");
    slider.min = "0";
    slider.max = String(Math.max(0, STATE.charges.length - 1));
    STATE.chargeIdx = nearestChargeIndex(6000);
    slider.value = String(STATE.chargeIdx);
    updateChargeDisplay();

    // Default specific charges to compare
    const defaultTargets = [1500, 3000, 6000, 9000, 15000, 30000];
    const uniq = [];
    for (const tq of defaultTargets) {
      const idx = nearestChargeIndex(tq);
      if (!uniq.includes(idx)) uniq.push(idx);
    }
    STATE.selectedCharges = uniq.sort((a, b) => a - b);
    renderSelectedChargeChips();

    // Seed smart default regions if none exist yet
    if (STATE.regions.length === 0) {
      applyPresetCol250(false);
    }

    // Fetch static chip masks (least charge + dead mask + dead pixels) in parallel
    await Promise.all([
      refreshFileList(),
      fetchStaticLayers(),
      fetchCurrentChipMap(),
    ]);

    await refreshAllAnalytics();
    if (STATE.activeTab === "export") {
      refreshRootMacro();
    }
  }

  async function fetchStaticLayers() {
    try {
      const [lc, dm, dp] = await Promise.all([
        apiBinary("/api/least_charge"),
        apiBinary("/api/dead_mask"),
        apiJson("/api/dead_pixels"),
      ]);
      STATE.leastChargeBuf = new Float32Array(lc.buf);
      STATE.deadMaskBuf = new Uint8Array(dm.buf);
      STATE.deadPixels = dp.dead_pixels || [];
      renderDeadPixelsTable();
      mapImageDirty = true;
      renderChipMap();
    } catch (err) {
      console.error("Failed loading static layers:", err);
    }
  }

  async function fetchCurrentChipMap() {
    if (!STATE.info) return;
    const key = `${STATE.mode}:${STATE.chargeIdx}`;
    if (STATE.mapCache.has(key)) {
      STATE.currentTotBuf = STATE.mapCache.get(key);
      mapImageDirty = true;
      renderChipMap();
      updateHoverReadout();
      return;
    }

    const mySeq = ++mapSeq;
    try {
      const { buf } = await apiBinary(
        `/api/chip_map?charge_idx=${STATE.chargeIdx}&mode=${STATE.mode}`
      );
      if (mySeq !== mapSeq) return;
      const arr = new Float32Array(buf);
      // Keep cache bounded to ~120 slices (~72 MB)
      if (STATE.mapCache.size > 120) {
        const firstKey = STATE.mapCache.keys().next().value;
        STATE.mapCache.delete(firstKey);
      }
      STATE.mapCache.set(key, arr);
      STATE.currentTotBuf = arr;
      mapImageDirty = true;
      renderChipMap();
      updateHoverReadout();
    } catch (err) {
      console.error("Chip map fetch failed:", err);
    }
  }

  async function refreshAllAnalytics() {
    if (!STATE.info) return;
    await Promise.all([
      refreshChipSummary(),
      refreshRegionComparison(),
      refreshPixelInspection(),
    ]);
  }

  async function refreshChipSummary() {
    if (!STATE.info) return;
    const mySeq = ++summarySeq;
    try {
      const raw = await apiJson(
        `/api/chip_summary?charge_idx=${STATE.chargeIdx}&mode=${STATE.mode}&include_zero=${STATE.includeZero ? 1 : 0}`
      );
      if (mySeq !== summarySeq) return;
      STATE.chipSummary = normalizeChipSummary(raw);
      if (STATE.pixelInspect && STATE.chipSummary.full_curve.length) {
        STATE.pixelInspect.chip_mean_vs_charge = STATE.chipSummary.full_curve.map((s) => s.mean ?? null);
        STATE.pixelInspect.chip_std_vs_charge = STATE.chipSummary.full_curve.map((s) => s.std ?? null);
      }
      renderKpiStrip();
      renderProfileCharts();
      renderMultiChargeHistChart();
      if (STATE.pinnedPixels.length) {
        renderPixelCards();
        renderPixelTraceChart();
        renderPixelMultiChargeTable();
      }
    } catch (err) {
      console.error("Chip summary failed:", err);
    }
  }

  async function refreshRegionComparison() {
    if (!STATE.info) return;
    const visibleRegions = STATE.regions.filter((r) => r.visible);
    renderRegionList();
    updateMultiChargeScopeOptions();

    if (!visibleRegions.length) {
      STATE.regionCompare = { regions: [], compute_time_ms: 0 };
      renderRegionTables();
      renderRegionCharts();
      renderPixelCards();
      return;
    }

    // Always include current charge index in requested charge_indices so histograms & profiles are ready
    const reqCharges = Array.from(
      new Set([...STATE.selectedCharges, STATE.chargeIdx])
    ).sort((a, b) => a - b);

    const payload = {
      regions: visibleRegions.map((r) => ({
        name: r.name,
        col_min: r.col_min,
        col_max: r.col_max,
        row_min: r.row_min,
        row_max: r.row_max,
      })),
      charge_indices: reqCharges,
      mode: STATE.mode,
      include_zero: STATE.includeZero,
    };

    const mySeq = ++regionSeq;
    try {
      const raw = await apiJson("/api/compare_regions", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(payload),
      });
      if (mySeq !== regionSeq) return;
      STATE.regionCompare = normalizeRegionCompare(raw, visibleRegions);
      if (STATE.regionCompare.compute_time_ms != null) {
        $("kpiTime").textContent = `${STATE.regionCompare.compute_time_ms.toFixed(1)} ms`;
      }
      updateDeltaSelectors();
      renderRegionTables();
      renderRegionCharts();
      renderMultiChargeHistChart();
      renderPixelCards();
      renderPixelTraceChart();
      renderPixelMultiChargeTable();
    } catch (err) {
      console.error("Compare regions failed:", err);
    }
  }

  async function refreshPixelInspection() {
    $("tabCountPixels").textContent = String(STATE.pinnedPixels.length);
    if (!STATE.info || !STATE.pinnedPixels.length) {
      STATE.pixelInspect = { pixels: [], chip_mean_vs_charge: [], chip_std_vs_charge: [] };
      renderPixelCards();
      renderPixelTraceChart();
      renderPixelMultiChargeTable();
      return;
    }

    const visibleRegions = STATE.regions.filter((r) => r.visible);
    const reqCharges = Array.from(
      new Set([...STATE.selectedCharges, STATE.chargeIdx])
    ).sort((a, b) => a - b);

    const mySeq = ++pixelSeq;
    try {
      const raw = await apiJson("/api/inspect_pixels", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          pixels: STATE.pinnedPixels.map((p) => ({ col: p.col, row: p.row, pix_id: p.pix_id })),
          charge_indices: reqCharges,
          regions: visibleRegions.map((r) => ({
            name: r.name,
            col_min: r.col_min,
            col_max: r.col_max,
            row_min: r.row_min,
            row_max: r.row_max,
          })),
          mode: STATE.mode,
          include_zero: STATE.includeZero,
        }),
      });
      if (mySeq !== pixelSeq) return;
      STATE.pixelInspect = normalizePixelInspect(raw, STATE.pinnedPixels);
      renderPixelCards();
      renderPixelTraceChart();
      renderPixelMultiChargeTable();
    } catch (err) {
      console.error("Inspect pixels failed:", err);
    }
  }

  // --------------------------------------------------------------------------
  // 6. 60 FPS Whole-Chip 2D Master Map Renderer (HTML5 Canvas)
  // --------------------------------------------------------------------------

  function getMapAxesDims() {
    // Default swapAxes=false => X=Row [0..383] (384), Y=Col [0..399] (400) matching 8th Analysis
    return STATE.swapAxes
      ? { xMax: N_COLS, yMax: N_ROWS, xLabel: "Column [0–399]", yLabel: "Row [0–383]" }
      : { xMax: N_ROWS, yMax: N_COLS, xLabel: "Row [0–383]", yLabel: "Column [0–399]" };
  }

  function rebuildOffscreenChipImage() {
    const { xMax, yMax } = getMapAxesDims();
    offscreenMap.width = xMax;
    offscreenMap.height = yMax;
    const imgData = offscreenCtx.createImageData(xMax, yMax);
    const rgba = imgData.data;

    const lut = COLORMAPS[STATE.colormap] || COLORMAPS.viridis;
    const theme = getThemeColors();
    const bgR = theme.isLight ? 241 : 12;
    const bgG = theme.isLight ? 245 : 19;
    const bgB = theme.isLight ? 249 : 34;

    if (STATE.layer === "dead") {
      const dm = STATE.deadMaskBuf;
      mapBoundsCache = { vmin: 0, vmax: 1 };
      if (dm) {
        for (let c = 0; c < N_COLS; c++) {
          for (let r = 0; r < N_ROWS; r++) {
            const dead = dm[c * N_ROWS + r];
            const px = STATE.swapAxes ? c : r;
            const py = STATE.swapAxes ? (N_ROWS - 1 - r) : (N_COLS - 1 - c);
            const off = (py * xMax + px) * 4;
            if (dead) {
              rgba[off] = 239;
              rgba[off + 1] = 68;
              rgba[off + 2] = 68;
              rgba[off + 3] = 255;
            } else {
              rgba[off] = theme.isLight ? 226 : 22;
              rgba[off + 1] = theme.isLight ? 232 : 34;
              rgba[off + 2] = theme.isLight ? 240 : 54;
              rgba[off + 3] = 255;
            }
          }
        }
      }
      offscreenCtx.putImageData(imgData, 0, 0);
      mapImageDirty = false;
      return;
    }

    const buf = STATE.layer === "least_charge" ? STATE.leastChargeBuf : STATE.currentTotBuf;
    if (!buf) {
      offscreenCtx.clearRect(0, 0, xMax, yMax);
      mapImageDirty = false;
      return;
    }

    let vmin = 0;
    let vmax = 15;
    if (STATE.layer === "least_charge" || !STATE.fixedScale) {
      vmin = Infinity;
      vmax = -Infinity;
      for (let i = 0; i < buf.length; i++) {
        const v = buf[i];
        if (!Number.isNaN(v)) {
          if (v < vmin) vmin = v;
          if (v > vmax) vmax = v;
        }
      }
      if (!Number.isFinite(vmin) || !Number.isFinite(vmax)) {
        vmin = 0;
        vmax = STATE.layer === "least_charge" ? 5000 : 15;
      } else if (vmax <= vmin) {
        vmax = vmin + 1;
      }
    }
    mapBoundsCache = { vmin, vmax };
    const invSpan = 255.0 / Math.max(1e-9, vmax - vmin);

    for (let c = 0; c < N_COLS; c++) {
      const cOff = c * N_ROWS;
      for (let r = 0; r < N_ROWS; r++) {
        const v = buf[cOff + r];
        const px = STATE.swapAxes ? c : r;
        const py = STATE.swapAxes ? (N_ROWS - 1 - r) : (N_COLS - 1 - c);
        const off = (py * xMax + px) * 4;
        if (Number.isNaN(v)) {
          rgba[off] = bgR;
          rgba[off + 1] = bgG;
          rgba[off + 2] = bgB;
          rgba[off + 3] = 255;
        } else {
          const ci = clamp(Math.round((v - vmin) * invSpan), 0, 255) * 3;
          rgba[off] = lut[ci];
          rgba[off + 1] = lut[ci + 1];
          rgba[off + 2] = lut[ci + 2];
          rgba[off + 3] = 255;
        }
      }
    }

    offscreenCtx.putImageData(imgData, 0, 0);
    mapImageDirty = false;
  }

  function dataToScreen(col, row, plotRect) {
    const { xMax, yMax } = getMapAxesDims();
    const dx = STATE.swapAxes ? col : row;
    const dy = STATE.swapAxes ? row : col;
    const { scale, panX, panY } = STATE.zoom;
    const visW = xMax / scale;
    const visH = yMax / scale;
    const u = (dx - panX) / visW;
    const v = 1 - (dy - panY) / visH;
    return {
      sx: plotRect.x + u * plotRect.w,
      sy: plotRect.y + v * plotRect.h,
    };
  }

  function screenToData(sx, sy, plotRect) {
    const { xMax, yMax } = getMapAxesDims();
    const { scale, panX, panY } = STATE.zoom;
    const visW = xMax / scale;
    const visH = yMax / scale;
    const u = (sx - plotRect.x) / plotRect.w;
    const v = (sy - plotRect.y) / plotRect.h;
    const dx = panX + u * visW;
    const dy = panY + (1 - v) * visH;
    const col = STATE.swapAxes ? Math.floor(dx) : Math.floor(dy);
    const row = STATE.swapAxes ? Math.floor(dy) : Math.floor(dx);
    return { col, row, dx, dy, inside: u >= 0 && u <= 1 && v >= 0 && v <= 1 };
  }

  function clampZoomPan() {
    const { xMax, yMax } = getMapAxesDims();
    const visW = xMax / STATE.zoom.scale;
    const visH = yMax / STATE.zoom.scale;
    STATE.zoom.panX = clamp(STATE.zoom.panX, 0, Math.max(0, xMax - visW));
    STATE.zoom.panY = clamp(STATE.zoom.panY, 0, Math.max(0, yMax - visH));
  }

  function renderChipMap(targetCanvas = null, exportDpr = null) {
    const canvas = targetCanvas || $("chipMapCanvas");
    if (!canvas) return;
    const ctx = canvas.getContext("2d");
    const theme = getThemeColors();

    const dpr = exportDpr || window.devicePixelRatio || 1;
    const cssW = targetCanvas ? targetCanvas.width / dpr : canvas.clientWidth;
    const cssH = targetCanvas ? targetCanvas.height / dpr : canvas.clientHeight;
    if (cssW <= 0 || cssH <= 0) return;

    if (!targetCanvas) {
      const bw = Math.round(cssW * dpr);
      const bh = Math.round(cssH * dpr);
      if (canvas.width !== bw || canvas.height !== bh) {
        canvas.width = bw;
        canvas.height = bh;
      }
    }

    ctx.save();
    ctx.scale(dpr, dpr);
    ctx.fillStyle = theme.bgCanvas;
    ctx.fillRect(0, 0, cssW, cssH);

    if (!STATE.info) {
      ctx.restore();
      return;
    }

    if (mapImageDirty) rebuildOffscreenChipImage();

    const { xMax, yMax, xLabel, yLabel } = getMapAxesDims();
    const padL = 56;
    const padR = 76;
    const padT = 28;
    const padB = 42;

    const availW = Math.max(60, cssW - padL - padR);
    const availH = Math.max(60, cssH - padT - padB);
    const aspect = xMax / yMax;
    let plotW = availW;
    let plotH = availW / aspect;
    if (plotH > availH) {
      plotH = availH;
      plotW = availH * aspect;
    }
    const plotX = padL + (availW - plotW) / 2;
    const plotY = padT + (availH - plotH) / 2;
    const pr = { x: plotX, y: plotY, w: plotW, h: plotH };
    if (!targetCanvas) mapPlotRect = pr;

    // Title
    const qVal = STATE.charges[STATE.chargeIdx];
    let title = "";
    if (STATE.layer === "tot") {
      title = `ITkPixV2 ToT Map @ ${fmtCharge(qVal)} (${STATE.mode.toUpperCase()})`;
    } else if (STATE.layer === "least_charge") {
      title = "Least Charge with ToT > 0 (Pixel Turn-On Map)";
    } else {
      title = `Permanently Dead Pixels (ToT = 0 ∀Q · ${STATE.deadPixels.length.toLocaleString()} dead)`;
    }
    ctx.fillStyle = theme.textPrimary;
    ctx.font = "600 12px " + getComputedStyle(document.body).fontFamily;
    ctx.textAlign = "center";
    ctx.textBaseline = "middle";
    ctx.fillText(title, plotX + plotW / 2, padT / 2 + 1);

    // Draw zoomed slice of offscreen heatmap
    clampZoomPan();
    const { scale, panX, panY } = STATE.zoom;
    const visW = xMax / scale;
    const visH = yMax / scale;
    // Offscreen Y is inverted (top = yMax-1, bottom = 0)
    const srcX = panX;
    const srcY = yMax - (panY + visH);

    ctx.save();
    ctx.beginPath();
    ctx.rect(plotX, plotY, plotW, plotH);
    ctx.clip();

    ctx.imageSmoothingEnabled = scale < 1.8 && STATE.layer !== "dead";
    ctx.drawImage(offscreenMap, srcX, srcY, visW, visH, plotX, plotY, plotW, plotH);

    // On Dead layer, draw crisp enlarged crimson rings around dead pixels when zoomed out so even 1 pixel is unmistakable!
    if (STATE.layer === "dead" && STATE.deadPixels.length > 0 && STATE.deadPixels.length <= 4000) {
      const rPx = Math.max(2.5, Math.min(8, (plotW / visW) * 0.7));
      ctx.strokeStyle = "#ff4d5e";
      ctx.lineWidth = 1.4;
      for (const dp of STATE.deadPixels) {
        const pt = dataToScreen(dp.col + 0.5, dp.row + 0.5, pr);
        if (pt.sx >= plotX - 6 && pt.sx <= plotX + plotW + 6 && pt.sy >= plotY - 6 && pt.sy <= plotY + plotH + 6) {
          ctx.beginPath();
          ctx.arc(pt.sx, pt.sy, rPx, 0, Math.PI * 2);
          ctx.stroke();
        }
      }
    }

    // Draw visible region overlays
    for (const reg of STATE.regions) {
      if (!reg.visible) continue;
      const p1 = dataToScreen(reg.col_min, reg.row_min, pr);
      const p2 = dataToScreen(reg.col_max + 1, reg.row_max + 1, pr);
      const rx = Math.min(p1.sx, p2.sx);
      const ry = Math.min(p1.sy, p2.sy);
      const rw = Math.abs(p2.sx - p1.sx);
      const rh = Math.abs(p2.sy - p1.sy);

      const isHl = reg.id === STATE.highlightedRegionId;
      ctx.fillStyle = hexToRgba(reg.color, isHl ? 0.24 : 0.11);
      ctx.fillRect(rx, ry, rw, rh);

      ctx.strokeStyle = reg.color;
      ctx.lineWidth = isHl ? 2.5 : 1.7;
      ctx.strokeRect(rx + 0.5, ry + 0.5, Math.max(1, rw - 1), Math.max(1, rh - 1));

      // Region name tag inside top-left corner
      if (rw > 26 && rh > 16) {
        const label = reg.name;
        ctx.font = "600 10.5px " + getComputedStyle(document.body).fontFamily;
        const tw = ctx.measureText(label).width;
        const lx = clamp(rx + 4, plotX + 3, plotX + plotW - tw - 12);
        const ly = clamp(ry + 4, plotY + 3, plotY + plotH - 19);
        ctx.fillStyle = theme.isLight ? "rgba(255,255,255,0.88)" : "rgba(10,16,30,0.84)";
        ctx.fillRect(lx, ly, tw + 10, 16);
        ctx.strokeStyle = reg.color;
        ctx.lineWidth = 1;
        ctx.strokeRect(lx, ly, tw + 10, 16);
        ctx.fillStyle = theme.textPrimary;
        ctx.textAlign = "left";
        ctx.textBaseline = "middle";
        ctx.fillText(label, lx + 5, ly + 8.5);
      }
    }

    // Draw live drag rubber-band rectangle
    if (STATE.dragRect) {
      const c0 = Math.min(STATE.dragRect.c0, STATE.dragRect.c1);
      const c1 = Math.max(STATE.dragRect.c0, STATE.dragRect.c1);
      const r0 = Math.min(STATE.dragRect.r0, STATE.dragRect.r1);
      const r1 = Math.max(STATE.dragRect.r0, STATE.dragRect.r1);
      const p1 = dataToScreen(c0, r0, pr);
      const p2 = dataToScreen(c1 + 1, r1 + 1, pr);
      const rx = Math.min(p1.sx, p2.sx);
      const ry = Math.min(p1.sy, p2.sy);
      const rw = Math.abs(p2.sx - p1.sx);
      const rh = Math.abs(p2.sy - p1.sy);

      ctx.fillStyle = "rgba(56, 189, 248, 0.22)";
      ctx.fillRect(rx, ry, rw, rh);
      ctx.setLineDash([5, 3]);
      ctx.strokeStyle = "#38bdf8";
      ctx.lineWidth = 2;
      ctx.strokeRect(rx, ry, rw, rh);
      ctx.setLineDash([]);

      const tag = `C:${c0}–${c1} · R:${r0}–${r1}`;
      ctx.font = "600 11px monospace";
      const tw = ctx.measureText(tag).width + 10;
      const lx = clamp(rx + 4, plotX + 4, plotX + plotW - tw - 4);
      const ly = clamp(ry - 20, plotY + 4, plotY + plotH - 22);
      ctx.fillStyle = "rgba(10,16,30,0.92)";
      ctx.fillRect(lx, ly, tw, 18);
      ctx.fillStyle = "#38bdf8";
      ctx.textAlign = "left";
      ctx.textBaseline = "middle";
      ctx.fillText(tag, lx + 5, ly + 9.5);
    }

    // Draw pinned pixel crosshairs
    for (const px of STATE.pinnedPixels) {
      const pt = dataToScreen(px.col + 0.5, px.row + 0.5, pr);
      if (pt.sx < plotX - 10 || pt.sx > plotX + plotW + 10 || pt.sy < plotY - 10 || pt.sy > plotY + plotH + 10) {
        continue;
      }
      ctx.strokeStyle = "#000000";
      ctx.lineWidth = 3.2;
      ctx.beginPath();
      ctx.moveTo(pt.sx - 8, pt.sy); ctx.lineTo(pt.sx + 8, pt.sy);
      ctx.moveTo(pt.sx, pt.sy - 8); ctx.lineTo(pt.sx, pt.sy + 8);
      ctx.stroke();

      ctx.strokeStyle = px.color;
      ctx.lineWidth = 1.8;
      ctx.beginPath();
      ctx.moveTo(pt.sx - 8, pt.sy); ctx.lineTo(pt.sx + 8, pt.sy);
      ctx.moveTo(pt.sx, pt.sy - 8); ctx.lineTo(pt.sx, pt.sy + 8);
      ctx.stroke();
      ctx.beginPath();
      ctx.arc(pt.sx, pt.sy, 4.5, 0, Math.PI * 2);
      ctx.stroke();

      const lbl = `(${px.col},${px.row})`;
      ctx.font = "600 10px monospace";
      const tw = ctx.measureText(lbl).width + 8;
      const lx = clamp(pt.sx + 8, plotX + 2, plotX + plotW - tw - 2);
      const ly = clamp(pt.sy - 16, plotY + 2, plotY + plotH - 16);
      ctx.fillStyle = theme.isLight ? "rgba(255,255,255,0.9)" : "rgba(9,14,25,0.88)";
      ctx.fillRect(lx, ly, tw, 14);
      ctx.strokeStyle = px.color;
      ctx.lineWidth = 1;
      ctx.strokeRect(lx, ly, tw, 14);
      ctx.fillStyle = theme.textPrimary;
      ctx.textAlign = "left";
      ctx.textBaseline = "middle";
      ctx.fillText(lbl, lx + 4, ly + 7.5);
    }

    // Hover pixel subtle box when zoomed in
    if (!targetCanvas && STATE.hoverPix && STATE.zoom.scale >= 3) {
      const p1 = dataToScreen(STATE.hoverPix.col, STATE.hoverPix.row, pr);
      const p2 = dataToScreen(STATE.hoverPix.col + 1, STATE.hoverPix.row + 1, pr);
      ctx.strokeStyle = "#ffffff";
      ctx.lineWidth = 1.2;
      ctx.strokeRect(Math.min(p1.sx, p2.sx), Math.min(p1.sy, p2.sy), Math.abs(p2.sx - p1.sx), Math.abs(p2.sy - p1.sy));
    }

    ctx.restore(); // end clip

    // Plot frame border
    ctx.strokeStyle = theme.border;
    ctx.lineWidth = 1;
    ctx.strokeRect(plotX - 0.5, plotY - 0.5, plotW + 1, plotH + 1);

    // Axis ticks & labels
    drawMapAxes(ctx, pr, panX, panX + visW, panY, panY + visH, xLabel, yLabel, theme);

    // Colorbar
    drawMapColorbar(ctx, pr, theme);

    if (!targetCanvas) {
      $("mapZoomBadge").textContent = `${STATE.zoom.scale.toFixed(1)}×`;
    }
    ctx.restore();
  }

  function niceTicks(vmin, vmax, approxCount = 6) {
    const span = vmax - vmin;
    if (span <= 0) return [vmin];
    const rough = span / approxCount;
    const pow10 = Math.pow(10, Math.floor(Math.log10(rough)));
    const mult = rough / pow10;
    let step = pow10;
    if (mult >= 5) step = 5 * pow10;
    else if (mult >= 2) step = 2 * pow10;
    const start = Math.ceil(vmin / step) * step;
    const ticks = [];
    for (let v = start; v <= vmax + step * 1e-6; v += step) {
      ticks.push(Math.abs(v) < 1e-10 ? 0 : v);
    }
    return ticks;
  }

  function drawMapAxes(ctx, pr, x0, x1, y0, y1, xLabel, yLabel, theme) {
    ctx.fillStyle = theme.textSecondary;
    ctx.strokeStyle = theme.border;
    ctx.lineWidth = 1;
    ctx.font = "500 10.5px monospace";

    // X ticks
    const xTicks = niceTicks(x0, x1, 6);
    ctx.textAlign = "center";
    ctx.textBaseline = "top";
    for (const tx of xTicks) {
      const sx = pr.x + ((tx - x0) / (x1 - x0)) * pr.w;
      if (sx < pr.x - 1 || sx > pr.x + pr.w + 1) continue;
      ctx.beginPath();
      ctx.moveTo(sx, pr.y + pr.h);
      ctx.lineTo(sx, pr.y + pr.h + 4);
      ctx.stroke();
      ctx.fillText(String(Math.round(tx)), sx, pr.y + pr.h + 6);
    }

    // Y ticks
    const yTicks = niceTicks(y0, y1, 6);
    ctx.textAlign = "right";
    ctx.textBaseline = "middle";
    for (const ty of yTicks) {
      const sy = pr.y + (1 - (ty - y0) / (y1 - y0)) * pr.h;
      if (sy < pr.y - 1 || sy > pr.y + pr.h + 1) continue;
      ctx.beginPath();
      ctx.moveTo(pr.x - 4, sy);
      ctx.lineTo(pr.x, sy);
      ctx.stroke();
      ctx.fillText(String(Math.round(ty)), pr.x - 7, sy);
    }

    // Axis Titles
    ctx.fillStyle = theme.textPrimary;
    ctx.font = "600 11px " + getComputedStyle(document.body).fontFamily;
    ctx.textAlign = "center";
    ctx.textBaseline = "bottom";
    ctx.fillText(xLabel, pr.x + pr.w / 2, pr.y + pr.h + 36);

    ctx.save();
    ctx.translate(14, pr.y + pr.h / 2);
    ctx.rotate(-Math.PI / 2);
    ctx.textAlign = "center";
    ctx.textBaseline = "top";
    ctx.fillText(yLabel, 0, 0);
    ctx.restore();
  }

  function drawMapColorbar(ctx, pr, theme) {
    const barX = pr.x + pr.w + 14;
    const barW = 14;
    const barY = pr.y;
    const barH = pr.h;

    if (STATE.layer === "dead") {
      // Categorical Legend
      ctx.fillStyle = "#ef4444";
      ctx.fillRect(barX, barY, barW, 14);
      ctx.fillStyle = theme.textPrimary;
      ctx.font = "600 10.5px sans-serif";
      ctx.textAlign = "left";
      ctx.textBaseline = "middle";
      ctx.fillText("Dead", barX + barW + 5, barY + 7);

      ctx.fillStyle = theme.isLight ? "#e2e8f0" : "#162236";
      ctx.fillRect(barX, barY + 22, barW, 14);
      ctx.strokeStyle = theme.border;
      ctx.strokeRect(barX, barY + 22, barW, 14);
      ctx.fillStyle = theme.textSecondary;
      ctx.fillText("Alive", barX + barW + 5, barY + 29);
      return;
    }

    const lut = COLORMAPS[STATE.colormap] || COLORMAPS.viridis;
    const grad = ctx.createLinearGradient(0, barY + barH, 0, barY);
    for (let s = 0; s <= 16; s++) {
      const t = s / 16;
      const idx = Math.round(t * 255) * 3;
      grad.addColorStop(t, `rgb(${lut[idx]},${lut[idx + 1]},${lut[idx + 2]})`);
    }
    ctx.fillStyle = grad;
    ctx.fillRect(barX, barY, barW, barH);
    ctx.strokeStyle = theme.border;
    ctx.strokeRect(barX, barY, barW, barH);

    const { vmin, vmax } = mapBoundsCache;
    const ticks = niceTicks(vmin, vmax, 5);
    ctx.fillStyle = theme.textSecondary;
    ctx.font = "500 10px monospace";
    ctx.textAlign = "left";
    ctx.textBaseline = "middle";
    for (const tv of ticks) {
      const frac = (tv - vmin) / Math.max(1e-9, vmax - vmin);
      const sy = barY + (1 - frac) * barH;
      if (sy < barY - 2 || sy > barY + barH + 2) continue;
      ctx.fillText(STATE.layer === "least_charge" ? fmtChargeShort(tv) : tv.toFixed(1), barX + barW + 5, sy);
    }

    // Unit caption
    ctx.save();
    ctx.translate(barX + barW + 46, barY + barH / 2);
    ctx.rotate(-Math.PI / 2);
    ctx.fillStyle = theme.textMuted;
    ctx.font = "600 10.5px sans-serif";
    ctx.textAlign = "center";
    ctx.textBaseline = "bottom";
    ctx.fillText(STATE.layer === "least_charge" ? "Turn-on Q [e⁻]" : "ToT [BC]", 0, 0);
    ctx.restore();
  }

  function updateHoverReadout() {
    const hp = STATE.hoverPix;
    if (!hp || !STATE.info || hp.col < 0 || hp.col >= N_COLS || hp.row < 0 || hp.row >= N_ROWS) {
      $("hvCol").textContent = "—";
      $("hvRow").textContent = "—";
      $("hvPixId").textContent = "—";
      $("hvTot").textContent = "—";
      $("hvTurnOn").textContent = "—";
      const sp = $("hvStatus");
      sp.textContent = "Hover chip";
      sp.className = "status-pill status-idle";
      return;
    }

    const idx = hp.col * N_ROWS + hp.row;
    $("hvCol").textContent = String(hp.col);
    $("hvRow").textContent = String(hp.row);
    $("hvPixId").textContent = String(idx);

    const tot = STATE.currentTotBuf ? STATE.currentTotBuf[idx] : NaN;
    const turnOn = STATE.leastChargeBuf ? STATE.leastChargeBuf[idx] : NaN;
    const isDead = STATE.deadMaskBuf ? STATE.deadMaskBuf[idx] === 1 : false;

    $("hvTot").textContent = Number.isNaN(tot) ? "NaN (omitted)" : `${tot.toFixed(3)} BC`;
    $("hvTurnOn").textContent = Number.isNaN(turnOn) ? "Never" : fmtCharge(turnOn);

    const sp = $("hvStatus");
    if (isDead) {
      sp.textContent = "Dead (ToT=0 ∀Q)";
      sp.className = "status-pill status-dead";
    } else if (Number.isNaN(tot)) {
      sp.textContent = "Omitted (Raw)";
      sp.className = "status-pill status-omitted";
    } else if (tot > 0) {
      sp.textContent = "Active";
      sp.className = "status-pill status-active";
    } else {
      sp.textContent = "Unhit (ToT=0)";
      sp.className = "status-pill status-unhit";
    }
  }

  // --------------------------------------------------------------------------
  // 7. Generic High-DPI Empirical Charting Engine (NO FIT FUNCTIONS!)
  // --------------------------------------------------------------------------

  function prepChartCanvas(canvas, exportDpr = null) {
    const dpr = exportDpr || window.devicePixelRatio || 1;
    const cssW = exportDpr ? canvas.width / dpr : canvas.clientWidth;
    const cssH = exportDpr ? canvas.height / dpr : canvas.clientHeight;
    if (cssW <= 0 || cssH <= 0) return null;
    if (!exportDpr) {
      const bw = Math.round(cssW * dpr);
      const bh = Math.round(cssH * dpr);
      if (canvas.width !== bw || canvas.height !== bh) {
        canvas.width = bw;
        canvas.height = bh;
      }
    }
    const ctx = canvas.getContext("2d");
    ctx.save();
    ctx.scale(dpr, dpr);
    return { ctx, cssW, cssH };
  }

  function drawXYChart(canvas, config, exportDpr = null) {
    const prep = prepChartCanvas(canvas, exportDpr);
    if (!prep) return;
    const { ctx, cssW, cssH } = prep;
    const theme = getThemeColors();

    ctx.fillStyle = theme.bgCanvas;
    ctx.fillRect(0, 0, cssW, cssH);

    const padL = config.padL ?? 52;
    const padR = config.padR ?? 18;
    const padT = config.padT ?? (config.title ? 26 : 16);
    const padB = config.padB ?? 38;
    const pw = Math.max(40, cssW - padL - padR);
    const ph = Math.max(40, cssH - padT - padB);

    const series = config.series || [];

    // Compute bounds
    let xmin = config.xmin ?? Infinity;
    let xmax = config.xmax ?? -Infinity;
    let ymin = config.ymin ?? Infinity;
    let ymax = config.ymax ?? -Infinity;

    if (config.xmin == null || config.xmax == null || config.ymin == null || config.ymax == null) {
      for (const s of series) {
        const xs = s.xs || [];
        const ys = s.ys || [];
        const sig = s.sigma || null;
        for (let i = 0; i < xs.length; i++) {
          const x = xs[i];
          const y = ys[i];
          if (x == null || y == null || Number.isNaN(x) || Number.isNaN(y)) continue;
          if (config.xmin == null) xmin = Math.min(xmin, x);
          if (config.xmax == null) xmax = Math.max(xmax, x);
          const sd = sig && sig[i] != null && !Number.isNaN(sig[i]) ? sig[i] : 0;
          if (config.ymin == null) ymin = Math.min(ymin, y - sd);
          if (config.ymax == null) ymax = Math.max(ymax, y + sd);
        }
      }
    }

    if (!Number.isFinite(xmin) || !Number.isFinite(xmax) || !Number.isFinite(ymin) || !Number.isFinite(ymax)) {
      ctx.fillStyle = theme.textMuted;
      ctx.font = "500 12px sans-serif";
      ctx.textAlign = "center";
      ctx.textBaseline = "middle";
      ctx.fillText(config.emptyText || "No empirical data available for current selection.", cssW / 2, cssH / 2);
      ctx.restore();
      return;
    }

    if (xmax <= xmin) xmax = xmin + 1;
    if (ymax <= ymin) {
      ymin -= 0.5;
      ymax += 0.5;
    } else if (config.ymin == null || config.ymax == null) {
      const yPad = (ymax - ymin) * 0.09;
      if (config.ymin == null) ymin -= yPad;
      if (config.ymax == null) ymax += yPad;
    }

    const toX = (x) => padL + ((x - xmin) / (xmax - xmin)) * pw;
    const toY = (y) => padT + (1 - (y - ymin) / (ymax - ymin)) * ph;

    // Store geometry for interactive hover tooltip
    if (!exportDpr && canvas.id) {
      STATE.chartMeta.set(canvas.id, { config, padL, padT, pw, ph, xmin, xmax, ymin, ymax });
    }

    // Optional chart title (for exported PNG or titled charts)
    if (config.title) {
      ctx.fillStyle = theme.textPrimary;
      ctx.font = "600 12px sans-serif";
      ctx.textAlign = "center";
      ctx.textBaseline = "middle";
      ctx.fillText(config.title, padL + pw / 2, padT / 2);
    }

    // Gridlines & ticks
    const xTicks = niceTicks(xmin, xmax, 6);
    const yTicks = niceTicks(ymin, ymax, 5);
    ctx.strokeStyle = theme.isLight ? "rgba(15,23,42,0.08)" : "rgba(148,163,184,0.12)";
    ctx.lineWidth = 1;
    for (const tx of xTicks) {
      const sx = toX(tx);
      if (sx < padL || sx > padL + pw) continue;
      ctx.beginPath(); ctx.moveTo(sx, padT); ctx.lineTo(sx, padT + ph); ctx.stroke();
    }
    for (const ty of yTicks) {
      const sy = toY(ty);
      if (sy < padT || sy > padT + ph) continue;
      ctx.beginPath(); ctx.moveTo(padL, sy); ctx.lineTo(padL + pw, sy); ctx.stroke();
    }

    // Optional shaded X bands (e.g., region row bounds on Row Profile)
    ctx.save();
    ctx.beginPath();
    ctx.rect(padL, padT, pw, ph);
    ctx.clip();

    if (config.xBands) {
      for (const b of config.xBands) {
        const bx0 = toX(b.x0);
        const bx1 = toX(b.x1);
        ctx.fillStyle = hexToRgba(b.color, 0.11);
        ctx.fillRect(Math.min(bx0, bx1), padT, Math.abs(bx1 - bx0), ph);
        ctx.strokeStyle = hexToRgba(b.color, 0.5);
        ctx.setLineDash([3, 3]);
        ctx.beginPath();
        ctx.moveTo(bx0, padT); ctx.lineTo(bx0, padT + ph);
        ctx.moveTo(bx1, padT); ctx.lineTo(bx1, padT + ph);
        ctx.stroke();
        ctx.setLineDash([]);
      }
    }

    // Optional horizontal zero guide line
    if (config.zeroLine && ymin < 0 && ymax > 0) {
      const zy = toY(0);
      ctx.strokeStyle = theme.textMuted;
      ctx.setLineDash([4, 4]);
      ctx.lineWidth = 1.2;
      ctx.beginPath(); ctx.moveTo(padL, zy); ctx.lineTo(padL + pw, zy); ctx.stroke();
      ctx.setLineDash([]);
    }

    // Optional vertical reference lines (e.g., current charge or Col 250)
    if (config.vLines) {
      for (const vl of config.vLines) {
        if (vl.x < xmin || vl.x > xmax) continue;
        const vx = toX(vl.x);
        ctx.strokeStyle = vl.color || theme.accent2;
        ctx.setLineDash(vl.dash || [4, 4]);
        ctx.lineWidth = vl.width || 1.3;
        ctx.beginPath(); ctx.moveTo(vx, padT); ctx.lineTo(vx, padT + ph); ctx.stroke();
        ctx.setLineDash([]);
        if (vl.label) {
          ctx.fillStyle = vl.color || theme.accent2;
          ctx.font = "600 10px monospace";
          ctx.textAlign = vx > padL + pw - 60 ? "right" : "left";
          ctx.textBaseline = "top";
          ctx.fillText(vl.label, vx + (vx > padL + pw - 60 ? -4 : 4), padT + 4);
        }
      }
    }

    // Draw ±1σ bands first
    for (const s of series) {
      if (!s.sigma) continue;
      const xs = s.xs;
      const ys = s.ys;
      const sig = s.sigma;
      ctx.fillStyle = hexToRgba(s.color, 0.16);
      // Segment by contiguous non-null runs
      let run = [];
      const flush = () => {
        if (run.length < 2) { run = []; return; }
        ctx.beginPath();
        for (let i = 0; i < run.length; i++) {
          const p = run[i];
          const sx = toX(p.x);
          const sy = toY(p.y + p.sd);
          if (i === 0) ctx.moveTo(sx, sy);
          else ctx.lineTo(sx, sy);
        }
        for (let i = run.length - 1; i >= 0; i--) {
          const p = run[i];
          ctx.lineTo(toX(p.x), toY(p.y - p.sd));
        }
        ctx.closePath();
        ctx.fill();
        run = [];
      };
      for (let i = 0; i < xs.length; i++) {
        if (ys[i] != null && !Number.isNaN(ys[i]) && sig[i] != null && !Number.isNaN(sig[i])) {
          run.push({ x: xs[i], y: ys[i], sd: sig[i] });
        } else {
          flush();
        }
      }
      flush();
    }

    // Draw empirical series lines & discrete points (or step histograms)
    for (const s of series) {
      const xs = s.xs || [];
      const ys = s.ys || [];
      ctx.strokeStyle = s.color;
      ctx.lineWidth = s.width ?? 1.8;
      ctx.setLineDash(s.dash || []);

      if (s.type === "step") {
        // Empirical histogram step outline
        const binW = s.binWidth ?? HIST_BIN_W;
        ctx.beginPath();
        let started = false;
        for (let i = 0; i < xs.length; i++) {
          const y = ys[i] ?? 0;
          const x0 = toX(xs[i]);
          const x1 = toX(xs[i] + binW);
          const sy = toY(y);
          if (!started) {
            ctx.moveTo(x0, toY(0));
            ctx.lineTo(x0, sy);
            started = true;
          } else {
            ctx.lineTo(x0, sy);
          }
          ctx.lineTo(x1, sy);
        }
        if (started) {
          ctx.lineTo(toX(xs[xs.length - 1] + binW), toY(0));
        }
        ctx.stroke();
        if (s.fill) {
          ctx.fillStyle = hexToRgba(s.color, 0.12);
          ctx.fill();
        }
      } else {
        // Empirical connected discrete points (NO FIT!)
        ctx.beginPath();
        let penDown = false;
        for (let i = 0; i < xs.length; i++) {
          const y = ys[i];
          if (y == null || Number.isNaN(y)) {
            penDown = false;
            continue;
          }
          const sx = toX(xs[i]);
          const sy = toY(y);
          if (!penDown) {
            ctx.moveTo(sx, sy);
            penDown = true;
          } else {
            ctx.lineTo(sx, sy);
          }
        }
        ctx.stroke();
        ctx.setLineDash([]);

        if (s.points !== false) {
          const rad = s.pointRadius ?? 2.7;
          const rawFlags = s.rawMeasured || null;
          for (let i = 0; i < xs.length; i++) {
            const y = ys[i];
            if (y == null || Number.isNaN(y)) continue;
            const sx = toX(xs[i]);
            const sy = toY(y);
            ctx.beginPath();
            ctx.arc(sx, sy, rad, 0, Math.PI * 2);
            if (rawFlags && rawFlags[i] === false) {
              // ZOH plateau-held point: crisp hollow ring
              ctx.fillStyle = theme.bgCanvas;
              ctx.fill();
              ctx.strokeStyle = s.color;
              ctx.lineWidth = 1.5;
              ctx.stroke();
            } else {
              ctx.fillStyle = s.color;
              ctx.fill();
            }
          }
        }
      }
      ctx.setLineDash([]);
    }

    // Hover crosshair overlay if active
    if (!exportDpr && config._hoverX != null) {
      const hx = toX(config._hoverX);
      if (hx >= padL && hx <= padL + pw) {
        ctx.strokeStyle = theme.textMuted;
        ctx.setLineDash([3, 3]);
        ctx.lineWidth = 1;
        ctx.beginPath(); ctx.moveTo(hx, padT); ctx.lineTo(hx, padT + ph); ctx.stroke();
        ctx.setLineDash([]);
      }
    }

    ctx.restore(); // end clip

    // Frame border
    ctx.strokeStyle = theme.border;
    ctx.lineWidth = 1;
    ctx.strokeRect(padL, padT, pw, ph);

    // Axis tick labels
    ctx.fillStyle = theme.textSecondary;
    ctx.font = "500 10px monospace";
    ctx.textAlign = "center";
    ctx.textBaseline = "top";
    for (const tx of xTicks) {
      const sx = toX(tx);
      if (sx < padL - 2 || sx > padL + pw + 2) continue;
      const lbl = config.xFormat ? config.xFormat(tx) : String(Math.round(tx * 100) / 100);
      ctx.fillText(lbl, sx, padT + ph + 5);
    }

    ctx.textAlign = "right";
    ctx.textBaseline = "middle";
    for (const ty of yTicks) {
      const sy = toY(ty);
      if (sy < padT - 2 || sy > padT + ph + 2) continue;
      const lbl = config.yFormat ? config.yFormat(ty) : (Math.abs(ty) >= 100 ? String(Math.round(ty)) : ty.toFixed(2));
      ctx.fillText(lbl, padL - 6, sy);
    }

    // Axis titles
    ctx.fillStyle = theme.textPrimary;
    ctx.font = "600 10.5px sans-serif";
    if (config.xLabel) {
      ctx.textAlign = "center";
      ctx.textBaseline = "bottom";
      ctx.fillText(config.xLabel, padL + pw / 2, cssH - 4);
    }
    if (config.yLabel) {
      ctx.save();
      ctx.translate(12, padT + ph / 2);
      ctx.rotate(-Math.PI / 2);
      ctx.textAlign = "center";
      ctx.textBaseline = "top";
      ctx.fillText(config.yLabel, 0, 0);
      ctx.restore();
    }

    // Compact legend (top-left or top-right)
    const legendItems = series.filter((s) => s.label);
    if (legendItems.length > 0 && config.showLegend !== false) {
      ctx.font = "600 10px sans-serif";
      const maxW = Math.min(220, Math.max(...legendItems.map((s) => ctx.measureText(s.label).width)) + 24);
      const boxH = legendItems.length * 14 + 8;
      const alignRight = config.legendPos !== "left";
      const lx = alignRight ? padL + pw - maxW - 6 : padL + 6;
      const ly = padT + 6;

      ctx.fillStyle = theme.isLight ? "rgba(255,255,255,0.88)" : "rgba(11,17,30,0.84)";
      ctx.fillRect(lx, ly, maxW, boxH);
      ctx.strokeStyle = theme.border;
      ctx.lineWidth = 1;
      ctx.strokeRect(lx, ly, maxW, boxH);

      legendItems.forEach((s, idx) => {
        const iy = ly + 11 + idx * 14;
        ctx.strokeStyle = s.color;
        ctx.lineWidth = 2.2;
        ctx.setLineDash(s.dash || []);
        ctx.beginPath();
        ctx.moveTo(lx + 6, iy);
        ctx.lineTo(lx + 18, iy);
        ctx.stroke();
        ctx.setLineDash([]);
        ctx.fillStyle = theme.textPrimary;
        ctx.textAlign = "left";
        ctx.textBaseline = "middle";
        ctx.fillText(s.label, lx + 22, iy, maxW - 26);
      });
    }

    // Hover floating tooltip box
    if (!exportDpr && config._hoverTooltip && config._hoverTooltip.lines.length) {
      const tt = config._hoverTooltip;
      ctx.font = "600 10.5px monospace";
      const tw = Math.max(...tt.lines.map((l) => ctx.measureText(l.text).width)) + 16;
      const th = tt.lines.length * 14 + 10;
      const tx = tt.sx + 12 + tw > padL + pw ? tt.sx - tw - 12 : tt.sx + 12;
      const ty = clamp(tt.sy - th / 2, padT + 4, padT + ph - th - 4);
      ctx.fillStyle = theme.isLight ? "rgba(255,255,255,0.95)" : "rgba(9,14,25,0.94)";
      ctx.fillRect(tx, ty, tw, th);
      ctx.strokeStyle = theme.accent2;
      ctx.lineWidth = 1;
      ctx.strokeRect(tx, ty, tw, th);
      tt.lines.forEach((ln, idx) => {
        ctx.fillStyle = ln.color || theme.textPrimary;
        ctx.textAlign = "left";
        ctx.textBaseline = "middle";
        ctx.fillText(ln.text, tx + 8, ty + 11 + idx * 14);
      });
    }

    ctx.restore();
  }

  function attachChartHover(canvasId) {
    const canvas = $(canvasId);
    if (!canvas) return;
    canvas.addEventListener("mousemove", (e) => {
      const meta = STATE.chartMeta.get(canvasId);
      if (!meta) return;
      const rect = canvas.getBoundingClientRect();
      const sx = e.clientX - rect.left;
      const sy = e.clientY - rect.top;
      if (sx < meta.padL || sx > meta.padL + meta.pw || sy < meta.padT || sy > meta.padT + meta.ph) {
        if (meta.config._hoverX != null) {
          meta.config._hoverX = null;
          meta.config._hoverTooltip = null;
          drawXYChart(canvas, meta.config);
        }
        return;
      }

      const xVal = meta.xmin + ((sx - meta.padL) / meta.pw) * (meta.xmax - meta.xmin);
      const lines = [];
      let snapX = xVal;

      const firstSeries = (meta.config.series || [])[0];
      if (firstSeries && firstSeries.xs && firstSeries.xs.length) {
        // Find nearest index in first series
        let bi = 0;
        let bd = Infinity;
        for (let i = 0; i < firstSeries.xs.length; i++) {
          const d = Math.abs(firstSeries.xs[i] - xVal);
          if (d < bd) { bd = d; bi = i; }
        }
        snapX = firstSeries.xs[bi];
        const xTitle = meta.config.xTooltipFormat ? meta.config.xTooltipFormat(snapX) : `${meta.config.xLabel || "X"}: ${snapX.toFixed(1)}`;
        lines.push({ text: xTitle, color: getThemeColors().accent2 });

        for (const s of meta.config.series) {
          if (!s.xs || !s.ys) continue;
          let si = bi;
          if (s.xs.length !== firstSeries.xs.length) {
            let sbd = Infinity;
            for (let i = 0; i < s.xs.length; i++) {
              const d = Math.abs(s.xs[i] - snapX);
              if (d < sbd) { sbd = d; si = i; }
            }
          }
          const yv = s.ys[si];
          const valStr = yv == null || Number.isNaN(yv) ? "—" : Number(yv).toFixed(3);
          const lbl = s.shortLabel || s.label || "Series";
          lines.push({ text: `${lbl}: ${valStr}`, color: s.color });
        }
      }

      meta.config._hoverX = snapX;
      meta.config._hoverTooltip = { sx, sy, lines: lines.slice(0, 8) };
      drawXYChart(canvas, meta.config);
    });

    canvas.addEventListener("mouseleave", () => {
      const meta = STATE.chartMeta.get(canvasId);
      if (meta && meta.config._hoverX != null) {
        meta.config._hoverX = null;
        meta.config._hoverTooltip = null;
        drawXYChart(canvas, meta.config);
      }
    });
  }

  // --------------------------------------------------------------------------
  // 8. UI Rendering: KPIs, Regions, Tables, Pixels, Profiles, Export
  // --------------------------------------------------------------------------

  function updateChargeDisplay() {
    const q = STATE.charges[STATE.chargeIdx];
    $("chargeReadout").textContent = fmtCharge(q);
    $("chargeStepBadge").textContent = STATE.charges.length
      ? `Step ${STATE.chargeIdx + 1} / ${STATE.charges.length}`
      : "Step — / —";

    // Highlight closest quick-jump pill
    document.querySelectorAll("#quickJumpPills .pill-btn").forEach((btn) => {
      const tq = Number(btn.dataset.targetQ);
      const isMatch = q != null && Math.abs(q - tq) < 150;
      btn.classList.toggle("active", isMatch);
    });

    renderSelectedChargeChips();
  }

  function renderKpiStrip() {
    const cs = STATE.chipSummary;
    if (!cs) return;
    $("kpiMean").textContent = cs.mean != null ? `${cs.mean.toFixed(3)} BC` : "—";
    $("kpiStd").textContent = cs.std != null ? `${cs.std.toFixed(3)} BC` : "—";
    $("kpiMedian").textContent = cs.median != null ? `${cs.median.toFixed(2)} BC` : "—";
    $("kpiActive").textContent = `${cs.active_count.toLocaleString()} (${cs.hit_eff_pct.toFixed(1)}%)`;
    $("kpiDead").textContent = `${cs.dead_count.toLocaleString()}`;
    if (cs.compute_time_ms != null) {
      $("kpiTime").textContent = `${cs.compute_time_ms.toFixed(1)} ms`;
    }
  }

  // ---- Tab 1: Regions ----

  function addRegion(name, colMin, colMax, rowMin, rowMax, color = null) {
    const c0 = clamp(Math.min(colMin, colMax), 0, N_COLS - 1);
    const c1 = clamp(Math.max(colMin, colMax), 0, N_COLS - 1);
    const r0 = clamp(Math.min(rowMin, rowMax), 0, N_ROWS - 1);
    const r1 = clamp(Math.max(rowMin, rowMax), 0, N_ROWS - 1);
    const id = STATE.nextRegionId++;
    const col = color || PALETTE_ACCENTS[(id - 1) % PALETTE_ACCENTS.length];
    STATE.regions.push({
      id,
      name: (name || `Region ${id}`).trim(),
      col_min: c0,
      col_max: c1,
      row_min: r0,
      row_max: r1,
      color: col,
      visible: true,
    });
    renderChipMap();
    refreshRegionComparison();
  }

  function applyPresetWholeChip() {
    addRegion("Whole Chip", 0, 399, 0, 383, "#38bdf8");
  }

  function applyPresetCol250(triggerRefresh = true) {
    STATE.regions = [];
    STATE.nextRegionId = 1;
    STATE.regions.push(
      { id: STATE.nextRegionId++, name: "Cols 0–249", col_min: 0, col_max: 249, row_min: 0, row_max: 383, color: "#38bdf8", visible: true },
      { id: STATE.nextRegionId++, name: "Cols 250–399", col_min: 250, col_max: 399, row_min: 0, row_max: 383, color: "#f59e0b", visible: true }
    );
    if (triggerRefresh) {
      renderChipMap();
      refreshRegionComparison();
    }
  }

  function applyPresetRowZones() {
    STATE.regions = [];
    STATE.nextRegionId = 1;
    const zones = [
      ["Zone 1 (R 0–129)", 0, 129, "#38bdf8"],
      ["Zone 2 (R 130–179)", 130, 179, "#10b981"],
      ["Zone 3 (R 180–330)", 180, 330, "#f59e0b"],
      ["Zone 4 (R 331–383)", 331, 383, "#a855f7"],
    ];
    for (const [name, r0, r1, color] of zones) {
      STATE.regions.push({
        id: STATE.nextRegionId++,
        name,
        col_min: 0,
        col_max: 399,
        row_min: r0,
        row_max: r1,
        color,
        visible: true,
      });
    }
    renderChipMap();
    refreshRegionComparison();
  }

  function renderRegionList() {
    $("tabCountRegions").textContent = String(STATE.regions.length);
    const box = $("regionList");
    box.innerHTML = "";
    if (!STATE.regions.length) {
      box.innerHTML = `<div class="muted-text" style="padding:4px 2px;">No regions defined. Drag a box on the 2D chip map or click a preset above.</div>`;
      return;
    }

    for (const reg of STATE.regions) {
      const nPix = (reg.col_max - reg.col_min + 1) * (reg.row_max - reg.row_min + 1);
      const row = document.createElement("div");
      row.className = `region-item${reg.id === STATE.highlightedRegionId ? " highlighted" : ""}`;
      row.innerHTML = `
        <div class="region-item-left">
          <input type="checkbox" ${reg.visible ? "checked" : ""} title="Toggle region visibility" />
          <span class="color-dot" style="background:${reg.color}"></span>
          <span class="region-name"></span>
          <span class="region-coords">C:${reg.col_min}–${reg.col_max} · R:${reg.row_min}–${reg.row_max} (${nPix.toLocaleString()})</span>
        </div>
        <div class="region-item-actions">
          <button class="btn btn-ghost btn-xs" data-act="focus" title="Highlight & zoom to region">Focus</button>
          <button class="btn btn-ghost btn-xs" data-act="edit" title="Edit bounds">Edit</button>
          <button class="btn btn-ghost btn-xs" data-act="del" title="Delete region">×</button>
        </div>
      `;
      row.querySelector(".region-name").textContent = reg.name;

      row.addEventListener("mouseenter", () => {
        STATE.highlightedRegionId = reg.id;
        renderChipMap();
      });
      row.addEventListener("mouseleave", () => {
        if (STATE.highlightedRegionId === reg.id) {
          STATE.highlightedRegionId = null;
          renderChipMap();
        }
      });

      row.querySelector('input[type="checkbox"]').addEventListener("change", (e) => {
        reg.visible = e.target.checked;
        renderChipMap();
        refreshRegionComparison();
      });

      row.querySelector('[data-act="focus"]').addEventListener("click", () => {
        focusBoxOnMap(reg.col_min, reg.col_max, reg.row_min, reg.row_max);
        STATE.highlightedRegionId = reg.id;
        renderChipMap();
      });

      row.querySelector('[data-act="edit"]').addEventListener("click", () => {
        $("regEditId").value = String(reg.id);
        $("regName").value = reg.name;
        $("regColMin").value = String(reg.col_min);
        $("regColMax").value = String(reg.col_max);
        $("regRowMin").value = String(reg.row_min);
        $("regRowMax").value = String(reg.row_max);
        $("regColor").value = reg.color;
        $("btnSaveRegion").textContent = "Update";
        $("btnCancelEditRegion").classList.remove("hidden");
      });

      row.querySelector('[data-act="del"]').addEventListener("click", () => {
        STATE.regions = STATE.regions.filter((r) => r.id !== reg.id);
        renderChipMap();
        refreshRegionComparison();
      });

      box.appendChild(row);
    }
  }

  function renderSelectedChargeChips() {
    const bar = $("selectedChargesBar");
    bar.innerHTML = "";
    for (const qi of STATE.selectedCharges) {
      const qVal = STATE.charges[qi];
      if (qVal == null) continue;
      const chip = document.createElement("span");
      chip.className = `charge-chip${qi === STATE.chargeIdx ? " current-q" : ""}`;
      chip.title = "Click to jump global charge slider to this charge";
      chip.innerHTML = `<span>${fmtCharge(qVal)}</span><button class="chip-x" title="Remove charge">×</button>`;
      chip.addEventListener("click", (e) => {
        if (e.target.classList.contains("chip-x")) {
          if (STATE.selectedCharges.length <= 1) {
            showToast("Keep at least one comparison charge.", "info");
            return;
          }
          STATE.selectedCharges = STATE.selectedCharges.filter((x) => x !== qi);
          renderSelectedChargeChips();
          refreshRegionComparison();
          refreshPixelInspection();
          return;
        }
        setChargeIndex(qi);
      });
      bar.appendChild(chip);
    }
  }

  function updateDeltaSelectors() {
    const regs = STATE.regionCompare?.regions || [];
    const card = $("deltaChartCard");
    if (regs.length < 2) {
      card.classList.add("hidden");
      return;
    }
    card.classList.remove("hidden");
    const selA = $("deltaRegionA");
    const selB = $("deltaRegionB");
    STATE.deltaIdxA = clamp(STATE.deltaIdxA, 0, regs.length - 1);
    STATE.deltaIdxB = clamp(STATE.deltaIdxB, 0, regs.length - 1);
    if (STATE.deltaIdxA === STATE.deltaIdxB) {
      STATE.deltaIdxB = (STATE.deltaIdxA + 1) % regs.length;
    }
    selA.innerHTML = "";
    selB.innerHTML = "";
    regs.forEach((r, idx) => {
      const oa = document.createElement("option");
      oa.value = String(idx);
      oa.textContent = r.name;
      if (idx === STATE.deltaIdxA) oa.selected = true;
      selA.appendChild(oa);

      const ob = document.createElement("option");
      ob.value = String(idx);
      ob.textContent = r.name;
      if (idx === STATE.deltaIdxB) ob.selected = true;
      selB.appendChild(ob);
    });
  }

  function renderRegionTables() {
    const tbody = $("regionStatsTable").querySelector("tbody");
    const pbody = $("pairwiseTable").querySelector("tbody");
    tbody.innerHTML = "";
    pbody.innerHTML = "";

    const regs = STATE.regionCompare?.regions || [];
    if (!regs.length) {
      tbody.innerHTML = `<tr><td colspan="8" class="muted-text">Add or enable at least one region to compare.</td></tr>`;
      $("pairwiseCard").classList.add("hidden");
      return;
    }

    const qList = STATE.selectedCharges.length ? STATE.selectedCharges : [STATE.chargeIdx];
    for (const qi of qList) {
      const qVal = STATE.charges[qi];
      for (const r of regs) {
        const st = r.at_charges[qi] || r.full_curve[qi] || {};
        const tr = document.createElement("tr");
        tr.innerHTML = `
          <td class="num">${fmtChargeShort(qVal)} e⁻</td>
          <td><span class="color-dot" style="display:inline-block;vertical-align:middle;margin-right:6px;background:${r.color}"></span></td>
          <td class="num">${fmtNum(st.mean, 3)}</td>
          <td class="num">${fmtNum(st.std, 3)}</td>
          <td class="num">${fmtNum(st.median, 2)}</td>
          <td class="num">${(st.active_count ?? 0).toLocaleString()} / ${r.total_pixels.toLocaleString()}</td>
          <td class="num">${st.hit_eff_pct != null ? st.hit_eff_pct.toFixed(2) + "%" : "—"}</td>
          <td class="num">${r.dead_pixels.toLocaleString()}</td>
        `;
        tr.children[1].appendChild(document.createTextNode(r.name));
        tbody.appendChild(tr);
      }
    }

    if (regs.length < 2) {
      $("pairwiseCard").classList.add("hidden");
      return;
    }
    $("pairwiseCard").classList.remove("hidden");

    for (const qi of qList) {
      const qVal = STATE.charges[qi];
      for (let i = 0; i < regs.length; i++) {
        for (let j = i + 1; j < regs.length; j++) {
          const ra = regs[i];
          const rb = regs[j];
          const ma = (ra.at_charges[qi] || ra.full_curve[qi] || {}).mean;
          const mb = (rb.at_charges[qi] || rb.full_curve[qi] || {}).mean;
          const delta = ma != null && mb != null ? mb - ma : null;
          const ratio = ma != null && mb != null && Math.abs(ma) > 1e-9 ? mb / ma : null;
          const pct = ma != null && mb != null && Math.abs(ma) > 1e-9 ? (100 * (mb - ma)) / ma : null;
          const cls = delta == null ? "" : delta >= 0 ? "delta-pos" : "delta-neg";

          const tr = document.createElement("tr");
          tr.innerHTML = `
            <td class="num">${fmtChargeShort(qVal)} e⁻</td>
            <td></td>
            <td class="num ${cls}">${fmtSigned(delta, 4)}</td>
            <td class="num">${fmtNum(ratio, 4)}</td>
            <td class="num ${cls}">${pct != null ? fmtSigned(pct, 2) + "%" : "—"}</td>
          `;
          tr.children[1].textContent = `${ra.name} → ${rb.name}`;
          pbody.appendChild(tr);
        }
      }
    }
  }

  function renderRegionCharts() {
    const regs = STATE.regionCompare?.regions || [];
    const curQ = STATE.charges[STATE.chargeIdx];
    const showSigma = $("chkShowSigmaBand").checked;

    // 1. Mean ToT vs Charge (Empirical — ZERO FITS)
    drawXYChart($("chartRegionCurves"), {
      xLabel: "Injected Charge [e⁻]",
      yLabel: "Mean ToT [BC]",
      xFormat: (v) => fmtChargeShort(v),
      xTooltipFormat: (v) => `Q = ${fmtCharge(v)}`,
      legendPos: "left",
      vLines: curQ != null ? [{ x: curQ, label: fmtChargeShort(curQ), color: getThemeColors().accent2 }] : [],
      series: regs.map((r) => ({
        label: r.name,
        color: r.color,
        xs: STATE.charges,
        ys: r.full_curve.map((s) => s.mean),
        sigma: showSigma ? r.full_curve.map((s) => s.std) : null,
        pointRadius: 2.4,
      })),
      emptyText: "Add regions to compare Mean ToT vs Charge curves.",
    });

    // 2. ToT Distribution (0.1 BC Bins) at Selected Charge
    $("titleRegionHist").textContent = `ToT Distribution @ ${fmtCharge(curQ)} (0.1 BC Bins)`;
    const binEdges = Array.from({ length: HIST_BINS }, (_, i) => HIST_MIN + i * HIST_BIN_W);
    const isDens = STATE.histNorm === "density";

    drawXYChart($("chartRegionHist"), {
      xLabel: "ToT [BC]",
      yLabel: isDens ? "Probability Density" : "Pixel Counts",
      xmin: 0,
      xmax: 16,
      ymin: 0,
      xTooltipFormat: (v) => `ToT Bin [${v.toFixed(1)}, ${(v + 0.1).toFixed(1)}) BC`,
      series: regs.map((r) => {
        const at = r.at_charges[STATE.chargeIdx] || {};
        const arr = isDens ? (at.hist_density || []) : (at.hist_counts || []);
        return {
          type: "step",
          fill: true,
          label: `${r.name} (μ=${fmtNum(at.mean, 2)})`,
          shortLabel: r.name,
          color: r.color,
          xs: binEdges,
          ys: arr,
          binWidth: HIST_BIN_W,
        };
      }),
      emptyText: "Select regions to view 0.1-BC ToT distributions.",
    });

    // 3. Delta <ToT> Difference Curve (Region B − Region A) — strictly NO FIT!
    if (regs.length >= 2) {
      const ra = regs[STATE.deltaIdxA] || regs[0];
      const rb = regs[STATE.deltaIdxB] || regs[1];
      const deltas = STATE.charges.map((_, i) => {
        const ma = ra.full_curve[i]?.mean;
        const mb = rb.full_curve[i]?.mean;
        return ma != null && mb != null ? mb - ma : null;
      });
      drawXYChart($("chartRegionDelta"), {
        xLabel: "Injected Charge [e⁻]",
        yLabel: "Δ<ToT> (B − A) [BC]",
        xFormat: (v) => fmtChargeShort(v),
        xTooltipFormat: (v) => `Q = ${fmtCharge(v)}`,
        zeroLine: true,
        vLines: curQ != null ? [{ x: curQ, label: fmtChargeShort(curQ), color: getThemeColors().accent2 }] : [],
        series: [
          {
            label: `${rb.name} − ${ra.name}`,
            color: rb.color,
            xs: STATE.charges,
            ys: deltas,
            pointRadius: 2.8,
          },
        ],
      });
    }
  }

  // ---- Tab 2: Specific Pixel Inspector ----

  function pinPixel(col, row) {
    col = clamp(Math.round(col), 0, N_COLS - 1);
    row = clamp(Math.round(row), 0, N_ROWS - 1);
    const pixId = col * N_ROWS + row;
    if (STATE.pinnedPixels.some((p) => p.pix_id === pixId)) {
      showToast(`Pixel (${col}, ${row}) is already pinned.`);
      return;
    }
    const color = PALETTE_ACCENTS[(STATE.pinnedPixels.length + 4) % PALETTE_ACCENTS.length];
    STATE.pinnedPixels.push({ col, row, pix_id: pixId, color });
    renderChipMap();
    refreshPixelInspection();
  }

  function renderPixelCards() {
    const container = $("pixelCardsContainer");
    container.innerHTML = "";
    const pixels = STATE.pixelInspect?.pixels || [];
    if (!pixels.length) {
      container.innerHTML = `<div class="card"><div class="muted-text">No pixels pinned yet. Enter (Col, Row) or pixID above, or switch the 2D Map tool to <strong>Pick Pixel</strong> and click any pixel.</div></div>`;
      return;
    }

    const qi = STATE.chargeIdx;
    const chipMean = STATE.pixelInspect?.chip_mean_vs_charge?.[qi] ?? STATE.chipSummary?.mean ?? null;
    const chipStd = STATE.pixelInspect?.chip_std_vs_charge?.[qi] ?? STATE.chipSummary?.std ?? null;
    const regs = STATE.regionCompare?.regions || [];

    for (const px of pixels) {
      const trace = STATE.mode === "zoh" ? px.zoh_trace : px.raw_trace;
      const totVal = trace[qi] ?? null;
      const statusText = px.is_dead
        ? "Dead (ToT=0 ∀Q)"
        : totVal == null
          ? "Omitted (Raw)"
          : totVal > 0
            ? "Active"
            : "Unhit (ToT=0)";
      const statusCls = px.is_dead
        ? "status-dead"
        : totVal == null
          ? "status-omitted"
          : totVal > 0
            ? "status-active"
            : "status-unhit";

      const dChip = totVal != null && chipMean != null ? totVal - chipMean : null;
      const zChip = dChip != null && chipStd != null && chipStd > 1e-9 ? dChip / chipStd : null;

      const card = document.createElement("div");
      card.className = "pixel-card";
      card.style.borderLeftColor = px.color;

      let regCmpHtml = `
        <span class="px-cmp-pill">
          <strong>Whole Chip:</strong>
          <span class="${dChip == null ? "" : dChip >= 0 ? "delta-pos" : "delta-neg"}">Δ=${fmtSigned(dChip, 3)}</span>
          <span class="muted-text">(Z=${fmtSigned(zChip, 2)})</span>
        </span>
      `;

      for (const r of regs) {
        const st = r.at_charges[qi] || r.full_curve[qi] || {};
        const dr = totVal != null && st.mean != null ? totVal - st.mean : null;
        const zr = dr != null && st.std != null && st.std > 1e-9 ? dr / st.std : null;
        regCmpHtml += `
          <span class="px-cmp-pill">
            <span class="color-dot" style="background:${r.color};width:8px;height:8px;"></span>
            <span>${escapeHtml(r.name)}:</span>
            <span class="${dr == null ? "" : dr >= 0 ? "delta-pos" : "delta-neg"}">Δ=${fmtSigned(dr, 3)}</span>
            <span class="muted-text">(Z=${fmtSigned(zr, 2)})</span>
          </span>
        `;
      }

      card.innerHTML = `
        <div class="pixel-card-head">
          <div class="pixel-title">
            <span class="color-dot" style="background:${px.color}"></span>
            <span>Pixel (${px.col}, ${px.row})</span>
            <span class="muted-text">pixID ${px.pix_id}</span>
            <span class="status-pill ${statusCls}">${statusText}</span>
          </div>
          <div class="region-item-actions">
            <button class="btn btn-ghost btn-xs" data-act="focus">Locate</button>
            <button class="btn btn-ghost btn-xs" data-act="remove">×</button>
          </div>
        </div>
        <div class="pixel-metrics">
          <div class="px-metric"><div class="mk">ToT @ ${fmtChargeShort(STATE.charges[qi])}</div><div class="mv">${totVal != null ? totVal.toFixed(3) + " BC" : "NaN"}</div></div>
          <div class="px-metric"><div class="mk">Turn-on Q</div><div class="mv">${px.least_charge != null ? fmtCharge(px.least_charge) : "Never"}</div></div>
          <div class="px-metric"><div class="mk">Δ vs Chip</div><div class="mv ${dChip == null ? "" : dChip >= 0 ? "delta-pos" : "delta-neg"}">${fmtSigned(dChip, 3)} BC</div></div>
          <div class="px-metric"><div class="mk">Z-Score (Chip)</div><div class="mv">${fmtSigned(zChip, 2)} σ</div></div>
        </div>
        <div class="px-compare-list">${regCmpHtml}</div>
      `;

      card.querySelector('[data-act="focus"]').addEventListener("click", () => {
        focusPixelOnMap(px.col, px.row);
      });
      card.querySelector('[data-act="remove"]').addEventListener("click", () => {
        STATE.pinnedPixels = STATE.pinnedPixels.filter((p) => p.pix_id !== px.pix_id);
        renderChipMap();
        refreshPixelInspection();
      });

      container.appendChild(card);
    }
  }

  function renderPixelTraceChart() {
    const pixels = STATE.pixelInspect?.pixels || [];
    const curQ = STATE.charges[STATE.chargeIdx];
    const showRawMarkers = $("chkPixelRawMarkers").checked;
    const showRegions = $("chkPixelShowRegions").checked;
    const theme = getThemeColors();
    const series = [];

    // Whole chip mean reference
    const chipMeans = STATE.pixelInspect?.chip_mean_vs_charge || [];
    if (chipMeans.length) {
      series.push({
        label: "Whole Chip Mean",
        color: theme.textSecondary,
        dash: [5, 4],
        width: 1.6,
        points: false,
        xs: STATE.charges,
        ys: chipMeans,
      });
    }

    // Selected region mean curves
    if (showRegions) {
      for (const r of (STATE.regionCompare?.regions || [])) {
        series.push({
          label: `Region: ${r.name}`,
          shortLabel: r.name,
          color: hexToRgba(r.color, 0.8),
          dash: [3, 3],
          width: 1.5,
          points: false,
          xs: STATE.charges,
          ys: r.full_curve.map((s) => s.mean),
        });
      }
    }

    // Individual pinned pixel empirical traces
    for (const px of pixels) {
      const ys = STATE.mode === "zoh" ? px.zoh_trace : px.raw_trace;
      const rawFlags = showRawMarkers && STATE.mode === "zoh"
        ? px.raw_trace.map((rv) => rv != null && !Number.isNaN(rv))
        : null;
      series.push({
        label: `Pix (${px.col},${px.row})`,
        color: px.color,
        width: 2.2,
        pointRadius: 3.1,
        rawMeasured: rawFlags,
        xs: STATE.charges,
        ys,
      });
    }

    drawXYChart($("chartPixelTraces"), {
      xLabel: "Injected Charge [e⁻]",
      yLabel: "ToT [BC]",
      xFormat: (v) => fmtChargeShort(v),
      xTooltipFormat: (v) => `Q = ${fmtCharge(v)}`,
      legendPos: "left",
      vLines: curQ != null ? [{ x: curQ, label: fmtChargeShort(curQ), color: theme.accent2 }] : [],
      series,
      emptyText: "Pin one or more pixels to compare their empirical ToT traces against Regions & Whole Chip.",
    });
  }

  function renderPixelMultiChargeTable() {
    const tbody = $("pixelMultiChargeTable").querySelector("tbody");
    tbody.innerHTML = "";
    const pixels = STATE.pixelInspect?.pixels || [];
    if (!pixels.length) {
      tbody.innerHTML = `<tr><td colspan="7" class="muted-text">Pin pixels to view multi-charge comparisons.</td></tr>`;
      return;
    }

    const qList = STATE.selectedCharges.length ? STATE.selectedCharges : [STATE.chargeIdx];
    const chipMeans = STATE.pixelInspect?.chip_mean_vs_charge || [];
    const chipStds = STATE.pixelInspect?.chip_std_vs_charge || [];
    const regs = STATE.regionCompare?.regions || [];

    for (const qi of qList) {
      const qVal = STATE.charges[qi];
      const cm = chipMeans[qi] ?? null;
      const cs = chipStds[qi] ?? null;
      for (const px of pixels) {
        const trace = STATE.mode === "zoh" ? px.zoh_trace : px.raw_trace;
        const tv = trace[qi] ?? null;
        const dc = tv != null && cm != null ? tv - cm : null;
        const zc = dc != null && cs != null && cs > 1e-9 ? dc / cs : null;

        // Find containing region (or first region)
        const hostReg = regs.find(
          (r) => px.col >= r.col_min && px.col <= r.col_max && px.row >= r.row_min && px.row <= r.row_max
        ) || regs[0];
        let regDeltaStr = "—";
        if (hostReg) {
          const rm = (hostReg.at_charges[qi] || hostReg.full_curve[qi] || {}).mean;
          const dr = tv != null && rm != null ? tv - rm : null;
          regDeltaStr = dr != null ? `${fmtSigned(dr, 3)} (${hostReg.name})` : "—";
        }

        const tr = document.createElement("tr");
        tr.innerHTML = `
          <td class="num">${fmtChargeShort(qVal)} e⁻</td>
          <td><span class="color-dot" style="display:inline-block;vertical-align:middle;margin-right:6px;background:${px.color}"></span>(${px.col}, ${px.row})</td>
          <td class="num">${tv != null ? tv.toFixed(3) : "NaN"}</td>
          <td class="num">${fmtNum(cm, 3)}</td>
          <td class="num ${dc == null ? "" : dc >= 0 ? "delta-pos" : "delta-neg"}">${fmtSigned(dc, 3)}</td>
          <td class="num">${fmtSigned(zc, 2)} σ</td>
          <td class="num"></td>
        `;
        tr.children[6].textContent = regDeltaStr;
        tbody.appendChild(tr);
      }
    }
  }

  // ---- Tab 3: Profiles & 7th/8th Diagnostics ----

  function updateMultiChargeScopeOptions() {
    const sel = $("multiChargeScope");
    const prev = STATE.multiChargeScope;
    sel.innerHTML = `<option value="chip">Whole Chip</option>`;
    for (const r of STATE.regions) {
      if (!r.visible) continue;
      const opt = document.createElement("option");
      opt.value = `reg:${r.id}`;
      opt.textContent = r.name;
      sel.appendChild(opt);
    }
    if (Array.from(sel.options).some((o) => o.value === prev)) {
      sel.value = prev;
    } else {
      STATE.multiChargeScope = "chip";
      sel.value = "chip";
    }
  }

  function renderProfileCharts() {
    const cs = STATE.chipSummary;
    const curQ = STATE.charges[STATE.chargeIdx];
    const theme = getThemeColors();

    $("titleRowProfile").textContent = `Row Average Profile (384 Rows) @ ${fmtCharge(curQ)}`;
    $("titleColProfile").textContent = `Column Average Profile (400 Columns) @ ${fmtCharge(curQ)}`;

    const rowXs = Array.from({ length: N_ROWS }, (_, i) => i);
    const colXs = Array.from({ length: N_COLS }, (_, i) => i);

    const rowBands = $("chkRowRegionBounds").checked
      ? STATE.regions.filter((r) => r.visible && (r.row_min > 0 || r.row_max < N_ROWS - 1)).map((r) => ({
          x0: r.row_min, x1: r.row_max, color: r.color,
        }))
      : [];

    drawXYChart($("chartRowProfile"), {
      xLabel: "Row Index [0–383]",
      yLabel: "Row Mean ToT [BC]",
      xmin: 0,
      xmax: N_ROWS - 1,
      xTooltipFormat: (v) => `Row ${Math.round(v)}`,
      xBands: rowBands,
      series: cs && cs.row_means.length
        ? [{ label: "Whole Chip Row Mean", shortLabel: "Row Mean", color: theme.accent2, width: 1.5, points: false, xs: rowXs, ys: cs.row_means }]
        : [],
    });

    const colGuides = $("chkCol250Guide").checked
      ? [{ x: 250, label: "Col 250", color: theme.amber, dash: [5, 4], width: 1.5 }]
      : [];

    drawXYChart($("chartColProfile"), {
      xLabel: "Column Index [0–399]",
      yLabel: "Column Mean ToT [BC]",
      xmin: 0,
      xmax: N_COLS - 1,
      xTooltipFormat: (v) => `Column ${Math.round(v)}`,
      vLines: colGuides,
      series: cs && cs.col_means.length
        ? [{ label: "Whole Chip Col Mean", shortLabel: "Col Mean", color: theme.emerald, width: 1.5, points: false, xs: colXs, ys: cs.col_means }]
        : [],
    });
  }

  function renderMultiChargeHistChart() {
    const scope = STATE.multiChargeScope;
    const isDens = STATE.mcHistNorm === "density";
    const binEdges = Array.from({ length: HIST_BINS }, (_, i) => HIST_MIN + i * HIST_BIN_W);
    const qList = STATE.selectedCharges.length ? STATE.selectedCharges : [STATE.chargeIdx];

    let series = [];
    if (scope.startsWith("reg:")) {
      const rid = Number(scope.slice(4));
      const reg = (STATE.regionCompare?.regions || []).find((r) => r.id === rid);
      if (reg) {
        series = qList.map((qi, idx) => {
          const at = reg.at_charges[qi] || {};
          const arr = isDens ? (at.hist_density || []) : (at.hist_counts || []);
          return {
            type: "step",
            fill: false,
            width: 1.8,
            label: `${fmtChargeShort(STATE.charges[qi])} e⁻ (μ=${fmtNum(at.mean, 2)})`,
            shortLabel: `${fmtChargeShort(STATE.charges[qi])} e⁻`,
            color: PALETTE_ACCENTS[idx % PALETTE_ACCENTS.length],
            xs: binEdges,
            ys: arr,
            binWidth: HIST_BIN_W,
          };
        });
      }
    } else {
      // Whole-chip multi-charge distributions: check if Whole Chip is in regionCompare, else request or fallback to current charge
      const wcReg = (STATE.regionCompare?.regions || []).find(
        (r) => r.col_min === 0 && r.col_max === N_COLS - 1 && r.row_min === 0 && r.row_max === N_ROWS - 1
      );
      if (wcReg) {
        series = qList.map((qi, idx) => {
          const at = wcReg.at_charges[qi] || {};
          const arr = isDens ? (at.hist_density || []) : (at.hist_counts || []);
          return {
            type: "step",
            fill: false,
            width: 1.8,
            label: `${fmtChargeShort(STATE.charges[qi])} e⁻ (μ=${fmtNum(at.mean, 2)})`,
            shortLabel: `${fmtChargeShort(STATE.charges[qi])} e⁻`,
            color: PALETTE_ACCENTS[idx % PALETTE_ACCENTS.length],
            xs: binEdges,
            ys: arr,
            binWidth: HIST_BIN_W,
          };
        });
      } else if (STATE.info) {
        // Compute directly on demand for Whole Chip via compare_regions cached lightly
        fetchWholeChipMultiChargeHist(qList, isDens, binEdges);
        return;
      }
    }

    drawXYChart($("chartMultiChargeHist"), {
      xLabel: "ToT [BC]",
      yLabel: isDens ? "Probability Density" : "Pixel Counts",
      xmin: 0,
      xmax: 16,
      ymin: 0,
      xTooltipFormat: (v) => `ToT Bin [${v.toFixed(1)}, ${(v + 0.1).toFixed(1)}) BC`,
      series,
      emptyText: "Select specific charges to overlay multi-charge ToT distributions.",
    });
  }

  let wcHistKey = "";
  let wcHistCache = null;
  async function fetchWholeChipMultiChargeHist(qList, isDens, binEdges) {
    const key = `${STATE.info?.path}:${STATE.mode}:${STATE.includeZero}:${qList.join(",")}`;
    if (wcHistKey !== key) {
      try {
        const raw = await apiJson("/api/compare_regions", {
          method: "POST",
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify({
            regions: [{ name: "Whole Chip", col_min: 0, col_max: 399, row_min: 0, row_max: 383 }],
            charge_indices: qList,
            mode: STATE.mode,
            include_zero: STATE.includeZero,
          }),
        });
        wcHistCache = normalizeRegionCompare(raw, [{ name: "Whole Chip" }]).regions[0];
        wcHistKey = key;
      } catch (err) {
        return;
      }
    }
    if (!wcHistCache || STATE.multiChargeScope !== "chip") return;
    const series = qList.map((qi, idx) => {
      const at = wcHistCache.at_charges[qi] || {};
      const arr = isDens ? (at.hist_density || []) : (at.hist_counts || []);
      return {
        type: "step",
        fill: false,
        width: 1.8,
        label: `${fmtChargeShort(STATE.charges[qi])} e⁻ (μ=${fmtNum(at.mean, 2)})`,
        shortLabel: `${fmtChargeShort(STATE.charges[qi])} e⁻`,
        color: PALETTE_ACCENTS[idx % PALETTE_ACCENTS.length],
        xs: binEdges,
        ys: arr,
        binWidth: HIST_BIN_W,
      };
    });
    drawXYChart($("chartMultiChargeHist"), {
      xLabel: "ToT [BC]",
      yLabel: isDens ? "Probability Density" : "Pixel Counts",
      xmin: 0,
      xmax: 16,
      ymin: 0,
      xTooltipFormat: (v) => `ToT Bin [${v.toFixed(1)}, ${(v + 0.1).toFixed(1)}) BC`,
      series,
    });
  }

  function renderDeadPixelsTable() {
    const q = ($("deadSearchInput").value || "").trim().toLowerCase();
    const tbody = $("deadPixelsTable").querySelector("tbody");
    tbody.innerHTML = "";

    const filtered = q
      ? STATE.deadPixels.filter(
          (d) =>
            String(d.pix_id).includes(q) ||
            String(d.col).includes(q) ||
            String(d.row).includes(q)
        )
      : STATE.deadPixels;

    $("deadTableCount").textContent = String(STATE.deadPixels.length);
    if (!filtered.length) {
      tbody.innerHTML = `<tr><td colspan="5" class="muted-text">${STATE.deadPixels.length ? "No dead pixels match filter." : "Zero permanently dead pixels in this chip!"}</td></tr>`;
      return;
    }

    const limit = Math.min(filtered.length, 400);
    const frag = document.createDocumentFragment();
    for (let i = 0; i < limit; i++) {
      const d = filtered[i];
      const tr = document.createElement("tr");
      tr.innerHTML = `
        <td class="num">${i + 1}</td>
        <td class="num">${d.pix_id}</td>
        <td class="num">${d.col}</td>
        <td class="num">${d.row}</td>
        <td><span style="color:var(--accent-2);font-weight:600;">Locate &amp; Pin →</span></td>
      `;
      tr.addEventListener("click", () => {
        focusPixelOnMap(d.col, d.row);
        pinPixel(d.col, d.row);
        showToast(`Centered & pinned dead pixel (${d.col}, ${d.row}) [pixID ${d.pix_id}]`);
      });
      frag.appendChild(tr);
    }
    tbody.appendChild(frag);
    if (filtered.length > limit) {
      const tr = document.createElement("tr");
      tr.innerHTML = `<td colspan="5" class="muted-text">Showing first ${limit} of ${filtered.length} dead pixels — type a Col, Row, or pixID to filter.</td>`;
      tbody.appendChild(tr);
    }
  }

  // ---- Tab 4: Export & CERN ROOT ----

  async function refreshRootMacro() {
    if (!STATE.info) return;
    try {
      const visibleRegions = STATE.regions.filter((r) => r.visible);
      const data = await apiJson("/api/export_root_macro", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          charge_indices: Array.from(new Set([STATE.chargeIdx, ...STATE.selectedCharges])),
          regions: visibleRegions.map((r) => ({
            name: r.name, col_min: r.col_min, col_max: r.col_max, row_min: r.row_min, row_max: r.row_max,
          })),
          pixels: STATE.pinnedPixels.map((p) => ({ col: p.col, row: p.row, pix_id: p.pix_id })),
          mode: STATE.mode,
          include_zero: STATE.includeZero,
        }),
      });
      STATE.macroFilename = data.filename || "itk_masterboard.C";
      STATE.macroCode = data.code || "";
      $("macroFilename").textContent = STATE.macroFilename;
      $("rootMacroCode").textContent = STATE.macroCode;
    } catch (err) {
      showToast(`Macro export failed: ${err.message}`, "error");
    }
  }

  async function downloadCsvExport() {
    if (!STATE.info) {
      showToast("Load a .root file first.", "error");
      return;
    }
    try {
      const visibleRegions = STATE.regions.filter((r) => r.visible);
      const resp = await fetch("/api/export_csv", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          regions: visibleRegions.map((r) => ({
            name: r.name, col_min: r.col_min, col_max: r.col_max, row_min: r.row_min, row_max: r.row_max,
          })),
          pixels: STATE.pinnedPixels.map((p) => ({ col: p.col, row: p.row, pix_id: p.pix_id })),
          charge_indices: STATE.selectedCharges.length ? STATE.selectedCharges : [STATE.chargeIdx],
          mode: STATE.mode,
          include_zero: STATE.includeZero,
        }),
      });
      if (!resp.ok) throw new Error("CSV export failed");
      const blob = await resp.blob();
      const disp = resp.headers.get("Content-Disposition") || "";
      const m = disp.match(/filename="([^"]+)"/);
      const fname = m ? m[1] : "itk_comparison.csv";
      triggerDownloadBlob(blob, fname);
      showToast(`Exported ${fname}`, "success");
    } catch (err) {
      showToast(`CSV export error: ${err.message}`, "error");
    }
  }

  function exportCanvasHighResPng(canvasId) {
    const src = $(canvasId);
    if (!src) return;
    const out = document.createElement("canvas");
    const scale = 2;
    const w = Math.max(src.clientWidth || 800, 680);
    const h = Math.max(src.clientHeight || 520, 420);
    out.width = w * scale;
    out.height = h * scale;

    if (canvasId === "chipMapCanvas") {
      renderChipMap(out, scale);
    } else {
      const meta = STATE.chartMeta.get(canvasId);
      if (meta) {
        const cfg = { ...meta.config, _hoverX: null, _hoverTooltip: null };
        drawXYChart(out, cfg, scale);
      } else {
        const octx = out.getContext("2d");
        octx.drawImage(src, 0, 0, out.width, out.height);
      }
    }

    const qTag = STATE.charges[STATE.chargeIdx] != null ? `${Math.round(STATE.charges[STATE.chargeIdx])}e` : "map";
    const fname = `itk_${canvasId}_${STATE.mode}_${qTag}.png`;
    out.toBlob((blob) => {
      if (blob) {
        triggerDownloadBlob(blob, fname);
        showToast(`Saved ${fname}`, "success");
      }
    }, "image/png");
  }

  function triggerDownloadBlob(blob, filename) {
    const url = URL.createObjectURL(blob);
    const a = document.createElement("a");
    a.href = url;
    a.download = filename;
    document.body.appendChild(a);
    a.click();
    a.remove();
    setTimeout(() => URL.revokeObjectURL(url), 1000);
  }

  function escapeHtml(s) {
    return String(s).replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
  }

  // --------------------------------------------------------------------------
  // 9. Map Zoom, Focus, & Pointer Interactions
  // --------------------------------------------------------------------------

  function focusPixelOnMap(col, row) {
    const { xMax, yMax } = getMapAxesDims();
    const dx = STATE.swapAxes ? col : row;
    const dy = STATE.swapAxes ? row : col;
    STATE.zoom.scale = 10;
    STATE.zoom.panX = dx - xMax / (2 * STATE.zoom.scale);
    STATE.zoom.panY = dy - yMax / (2 * STATE.zoom.scale);
    clampZoomPan();
    renderChipMap();
  }

  function focusBoxOnMap(c0, c1, r0, r1) {
    const { xMax, yMax } = getMapAxesDims();
    const x0 = STATE.swapAxes ? c0 : r0;
    const x1 = STATE.swapAxes ? c1 + 1 : r1 + 1;
    const y0 = STATE.swapAxes ? r0 : c0;
    const y1 = STATE.swapAxes ? r1 + 1 : c1 + 1;
    const bw = Math.max(10, (x1 - x0) * 1.25);
    const bh = Math.max(10, (y1 - y0) * 1.25);
    STATE.zoom.scale = clamp(Math.min(xMax / bw, yMax / bh), 1, 20);
    STATE.zoom.panX = (x0 + x1) / 2 - xMax / (2 * STATE.zoom.scale);
    STATE.zoom.panY = (y0 + y1) / 2 - yMax / (2 * STATE.zoom.scale);
    clampZoomPan();
    renderChipMap();
  }

  function resetMapZoom() {
    STATE.zoom = { scale: 1, panX: 0, panY: 0 };
    renderChipMap();
  }

  function initMapInteractions() {
    const canvas = $("chipMapCanvas");
    const viewport = $("mapViewport");
    let isPointerDown = false;
    let pointerMode = null; // "pan" | "region"
    let panStart = null;

    canvas.addEventListener("mousedown", (e) => {
      if (!STATE.info) return;
      const rect = canvas.getBoundingClientRect();
      const sx = e.clientX - rect.left;
      const sy = e.clientY - rect.top;
      const hit = screenToData(sx, sy, mapPlotRect);
      if (!hit.inside) return;

      isPointerDown = true;
      if (e.button === 1 || STATE.tool === "pan") {
        pointerMode = "pan";
        viewport.classList.add("dragging");
        panStart = { sx, sy, panX: STATE.zoom.panX, panY: STATE.zoom.panY };
      } else if (STATE.tool === "region") {
        pointerMode = "region";
        const c = clamp(hit.col, 0, N_COLS - 1);
        const r = clamp(hit.row, 0, N_ROWS - 1);
        STATE.dragRect = { c0: c, r0: r, c1: c, r1: r };
        renderChipMap();
      } else if (STATE.tool === "pixel") {
        const c = clamp(hit.col, 0, N_COLS - 1);
        const r = clamp(hit.row, 0, N_ROWS - 1);
        pinPixel(c, r);
        showToast(`Pinned Pixel (${c}, ${r}) [pixID ${c * N_ROWS + r}]`);
      }
    });

    window.addEventListener("mousemove", (e) => {
      if (!STATE.info) return;
      const rect = canvas.getBoundingClientRect();
      const sx = e.clientX - rect.left;
      const sy = e.clientY - rect.top;
      const hit = screenToData(sx, sy, mapPlotRect);

      if (hit.inside) {
        STATE.hoverPix = {
          col: clamp(hit.col, 0, N_COLS - 1),
          row: clamp(hit.row, 0, N_ROWS - 1),
        };
        updateHoverReadout();
        if (STATE.zoom.scale >= 3 && !isPointerDown) {
          renderChipMap();
        }
      } else if (!isPointerDown && STATE.hoverPix) {
        STATE.hoverPix = null;
        updateHoverReadout();
      }

      if (!isPointerDown) return;

      if (pointerMode === "pan" && panStart) {
        const { xMax, yMax } = getMapAxesDims();
        const visW = xMax / STATE.zoom.scale;
        const visH = yMax / STATE.zoom.scale;
        const dxPx = sx - panStart.sx;
        const dyPx = sy - panStart.sy;
        STATE.zoom.panX = panStart.panX - (dxPx / mapPlotRect.w) * visW;
        STATE.zoom.panY = panStart.panY + (dyPx / mapPlotRect.h) * visH;
        clampZoomPan();
        renderChipMap();
      } else if (pointerMode === "region" && STATE.dragRect) {
        STATE.dragRect.c1 = clamp(hit.col, 0, N_COLS - 1);
        STATE.dragRect.r1 = clamp(hit.row, 0, N_ROWS - 1);
        renderChipMap();
      }
    });

    window.addEventListener("mouseup", () => {
      if (!isPointerDown) return;
      isPointerDown = false;
      viewport.classList.remove("dragging");

      if (pointerMode === "region" && STATE.dragRect) {
        const { c0, c1, r0, r1 } = STATE.dragRect;
        STATE.dragRect = null;
        const minC = Math.min(c0, c1), maxC = Math.max(c0, c1);
        const minR = Math.min(r0, r1), maxR = Math.max(r0, r1);
        if (maxC - minC >= 1 || maxR - minR >= 1) {
          const name = `Box C${minC}–${maxC} R${minR}–${maxR}`;
          addRegion(name, minC, maxC, minR, maxR);
          showToast(`Added region "${name}"`, "success");
        } else {
          renderChipMap();
        }
      }
      pointerMode = null;
      panStart = null;
    });

    canvas.addEventListener("wheel", (e) => {
      if (!STATE.info) return;
      e.preventDefault();
      const rect = canvas.getBoundingClientRect();
      const sx = e.clientX - rect.left;
      const sy = e.clientY - rect.top;
      const hit = screenToData(sx, sy, mapPlotRect);
      if (!hit.inside) return;

      const factor = e.deltaY < 0 ? 1.22 : 1 / 1.22;
      const oldScale = STATE.zoom.scale;
      const newScale = clamp(oldScale * factor, 1, 36);
      if (Math.abs(newScale - oldScale) < 1e-4) return;

      const { xMax, yMax } = getMapAxesDims();
      const u = (sx - mapPlotRect.x) / mapPlotRect.w;
      const v = 1 - (sy - mapPlotRect.y) / mapPlotRect.h;

      STATE.zoom.scale = newScale;
      STATE.zoom.panX = hit.dx - u * (xMax / newScale);
      STATE.zoom.panY = hit.dy - v * (yMax / newScale);
      clampZoomPan();
      renderChipMap();
    }, { passive: false });

    canvas.addEventListener("dblclick", resetMapZoom);
  }

  // --------------------------------------------------------------------------
  // 10. Global Charge Scrubber & Controls Wiring
  // --------------------------------------------------------------------------

  function setChargeIndex(newIdx) {
    if (!STATE.charges.length) return;
    const clamped = clamp(newIdx, 0, STATE.charges.length - 1);
    if (clamped === STATE.chargeIdx && STATE.currentTotBuf) return;
    STATE.chargeIdx = clamped;
    $("chargeSlider").value = String(clamped);
    updateChargeDisplay();

    // Instant 60 FPS map update
    fetchCurrentChipMap();

    // Debounce heavier summary / table / histogram updates slightly while rapidly dragging
    clearTimeout(scrubDebounce);
    scrubDebounce = setTimeout(() => {
      refreshChipSummary();
      refreshRegionComparison();
      renderPixelCards();
      renderPixelTraceChart();
    }, 35);
  }

  function stopAutoPlay() {
    if (STATE.playTimer) {
      clearInterval(STATE.playTimer);
      STATE.playTimer = null;
    }
    STATE.playing = false;
    $("iconPlay").classList.remove("hidden");
    $("iconPause").classList.add("hidden");
  }

  function toggleAutoPlay() {
    if (!STATE.charges.length) return;
    if (STATE.playing) {
      stopAutoPlay();
      return;
    }
    STATE.playing = true;
    $("iconPlay").classList.add("hidden");
    $("iconPause").classList.remove("hidden");
    STATE.playTimer = setInterval(() => {
      const next = (STATE.chargeIdx + 1) % STATE.charges.length;
      setChargeIndex(next);
    }, 220);
  }

  function redrawAllVisibleCharts() {
    renderChipMap();
    renderRegionCharts();
    renderPixelTraceChart();
    renderProfileCharts();
    renderMultiChargeHistChart();
  }

  function initControls() {
    // File select dropdown
    $("fileSelect").addEventListener("change", (e) => {
      if (e.target.value) loadRootFile(e.target.value, false);
    });

    // Native OS File Picker button
    $("btnBrowse").addEventListener("click", async () => {
      try {
        const res = await apiJson("/api/browse", { method: "POST", body: "{}" });
        if (!res.cancelled && res.path) {
          await loadRootFile(res.path, false);
        }
      } catch (err) {
        showToast(`File dialog error: ${err.message}`, "error");
      }
    });

    // Force rebuild cache
    $("btnRebuild").addEventListener("click", () => {
      if (STATE.info?.path) loadRootFile(STATE.info.path, true);
    });

    // Mode toggle: ZOH vs Raw
    [$("btnModeZoh"), $("btnModeRaw")].forEach((btn) => {
      btn.addEventListener("click", () => {
        const m = btn.dataset.mode;
        if (m === STATE.mode) return;
        STATE.mode = m;
        $("btnModeZoh").classList.toggle("active", m === "zoh");
        $("btnModeRaw").classList.toggle("active", m === "raw");
        wcHistKey = "";
        fetchCurrentChipMap();
        refreshAllAnalytics();
      });
    });

    // Active Only vs Include ToT=0
    [$("btnActiveOnly"), $("btnIncludeZero")].forEach((btn) => {
      btn.addEventListener("click", () => {
        const inc = btn.dataset.inczero === "1";
        if (inc === STATE.includeZero) return;
        STATE.includeZero = inc;
        $("btnActiveOnly").classList.toggle("active", !inc);
        $("btnIncludeZero").classList.toggle("active", inc);
        wcHistKey = "";
        refreshAllAnalytics();
      });
    });

    // Theme toggle: Dark Masterboard vs CERN Light Paper
    $("btnTheme").addEventListener("click", () => {
      STATE.theme = STATE.theme === "dark" ? "light" : "dark";
      document.documentElement.setAttribute("data-theme", STATE.theme);
      $("iconSun").classList.toggle("hidden", STATE.theme === "light");
      $("iconMoon").classList.toggle("hidden", STATE.theme === "dark");
      mapImageDirty = true;
      redrawAllVisibleCharts();
    });

    // Charge Scrubber
    $("chargeSlider").addEventListener("input", (e) => {
      stopAutoPlay();
      setChargeIndex(Number(e.target.value));
    });
    $("btnPrevQ").addEventListener("click", () => { stopAutoPlay(); setChargeIndex(STATE.chargeIdx - 1); });
    $("btnNextQ").addEventListener("click", () => { stopAutoPlay(); setChargeIndex(STATE.chargeIdx + 1); });
    $("btnPlay").addEventListener("click", toggleAutoPlay);

    document.querySelectorAll("#quickJumpPills .pill-btn").forEach((btn) => {
      btn.addEventListener("click", () => {
        stopAutoPlay();
        setChargeIndex(nearestChargeIndex(Number(btn.dataset.targetQ)));
      });
    });

    // Keyboard arrow shortcuts for charge scrubbing
    window.addEventListener("keydown", (e) => {
      if (["INPUT", "SELECT", "TEXTAREA"].includes(document.activeElement?.tagName)) return;
      if (e.key === "ArrowLeft") { stopAutoPlay(); setChargeIndex(STATE.chargeIdx - 1); }
      else if (e.key === "ArrowRight") { stopAutoPlay(); setChargeIndex(STATE.chargeIdx + 1); }
    });

    // Map Layer Tabs
    document.querySelectorAll(".layer-tab").forEach((btn) => {
      btn.addEventListener("click", () => {
        STATE.layer = btn.dataset.layer;
        document.querySelectorAll(".layer-tab").forEach((b) => {
          b.classList.toggle("active", b === btn);
          b.setAttribute("aria-selected", String(b === btn));
        });
        mapImageDirty = true;
        renderChipMap();
      });
    });

    // Map Tool Mode
    document.querySelectorAll("[data-tool]").forEach((btn) => {
      btn.addEventListener("click", () => {
        STATE.tool = btn.dataset.tool;
        document.querySelectorAll("[data-tool]").forEach((b) => b.classList.toggle("active", b === btn));
        $("mapViewport").classList.toggle("tool-pan", STATE.tool === "pan");
      });
    });

    // Map Colormap / Axes / Scale / Reset / PNG
    $("colormapSelect").addEventListener("change", (e) => {
      STATE.colormap = e.target.value;
      mapImageDirty = true;
      renderChipMap();
    });

    $("btnSwapAxes").addEventListener("click", () => {
      STATE.swapAxes = !STATE.swapAxes;
      $("btnSwapAxes").textContent = STATE.swapAxes ? "X:Col · Y:Row" : "X:Row · Y:Col";
      STATE.zoom = { scale: 1, panX: 0, panY: 0 };
      mapImageDirty = true;
      renderChipMap();
    });

    $("btnScaleMode").addEventListener("click", () => {
      STATE.fixedScale = !STATE.fixedScale;
      $("btnScaleMode").textContent = STATE.fixedScale ? "Scale: Fixed 0–15" : "Scale: Auto";
      mapImageDirty = true;
      renderChipMap();
    });

    $("btnResetZoom").addEventListener("click", resetMapZoom);
    $("btnSaveMapPng").addEventListener("click", () => exportCanvasHighResPng("chipMapCanvas"));

    // Right Workbench Tabs
    document.querySelectorAll(".tab-btn").forEach((btn) => {
      btn.addEventListener("click", () => {
        const tab = btn.dataset.tab;
        STATE.activeTab = tab;
        document.querySelectorAll(".tab-btn").forEach((b) => {
          b.classList.toggle("active", b === btn);
          b.setAttribute("aria-selected", String(b === btn));
        });
        document.querySelectorAll(".tab-pane").forEach((p) => {
          p.classList.toggle("active", p.id === `tab-${tab}`);
        });
        requestAnimationFrame(() => {
          redrawAllVisibleCharts();
          if (tab === "export") refreshRootMacro();
        });
      });
    });

    // Region Presets & Manual Form
    $("btnPresetWhole").addEventListener("click", applyPresetWholeChip);
    $("btnPresetCol250").addEventListener("click", () => applyPresetCol250(true));
    $("btnPresetRowZones").addEventListener("click", applyPresetRowZones);
    $("btnClearRegions").addEventListener("click", () => {
      STATE.regions = [];
      renderChipMap();
      refreshRegionComparison();
    });

    $("regionForm").addEventListener("submit", (e) => {
      e.preventDefault();
      const editId = $("regEditId").value;
      const name = $("regName").value.trim();
      const c0 = Number($("regColMin").value);
      const c1 = Number($("regColMax").value);
      const r0 = Number($("regRowMin").value);
      const r1 = Number($("regRowMax").value);
      const color = $("regColor").value;

      if (editId) {
        const reg = STATE.regions.find((r) => r.id === Number(editId));
        if (reg) {
          reg.name = name || reg.name;
          reg.col_min = clamp(Math.min(c0, c1), 0, N_COLS - 1);
          reg.col_max = clamp(Math.max(c0, c1), 0, N_COLS - 1);
          reg.row_min = clamp(Math.min(r0, r1), 0, N_ROWS - 1);
          reg.row_max = clamp(Math.max(r0, r1), 0, N_ROWS - 1);
          reg.color = color;
        }
        cancelRegionEdit();
        renderChipMap();
        refreshRegionComparison();
      } else {
        addRegion(name || `Region ${STATE.nextRegionId}`, c0, c1, r0, r1, color);
        $("regName").value = "";
        $("regColor").value = PALETTE_ACCENTS[STATE.nextRegionId % PALETTE_ACCENTS.length];
      }
    });

    $("btnCancelEditRegion").addEventListener("click", cancelRegionEdit);

    // Specific Charges Add Current
    $("btnAddCurrentCharge").addEventListener("click", () => {
      if (!STATE.selectedCharges.includes(STATE.chargeIdx)) {
        STATE.selectedCharges.push(STATE.chargeIdx);
        STATE.selectedCharges.sort((a, b) => a - b);
        renderSelectedChargeChips();
        refreshRegionComparison();
        refreshPixelInspection();
      } else {
        showToast("Current charge is already in the comparison set.");
      }
    });

    // Region Chart Controls
    $("chkShowSigmaBand").addEventListener("change", renderRegionCharts);
    document.querySelectorAll("[data-hist-norm]").forEach((btn) => {
      btn.addEventListener("click", () => {
        STATE.histNorm = btn.dataset.histNorm;
        document.querySelectorAll("[data-hist-norm]").forEach((b) => b.classList.toggle("active", b === btn));
        renderRegionCharts();
      });
    });
    $("deltaRegionA").addEventListener("change", (e) => {
      STATE.deltaIdxA = Number(e.target.value);
      renderRegionCharts();
    });
    $("deltaRegionB").addEventListener("change", (e) => {
      STATE.deltaIdxB = Number(e.target.value);
      renderRegionCharts();
    });

    // Pixel Inspector Form
    $("pixelForm").addEventListener("submit", (e) => {
      e.preventDefault();
      const pidRaw = $("pixIdInput").value.trim();
      const colRaw = $("pixColInput").value.trim();
      const rowRaw = $("pixRowInput").value.trim();
      if (pidRaw !== "") {
        const pid = clamp(Number(pidRaw), 0, TOTAL_PIXELS - 1);
        pinPixel(Math.floor(pid / N_ROWS), pid % N_ROWS);
        $("pixIdInput").value = "";
      } else if (colRaw !== "" && rowRaw !== "") {
        pinPixel(Number(colRaw), Number(rowRaw));
      } else {
        showToast("Enter both Col & Row, or enter a pixID.", "error");
      }
    });
    $("btnClearPixels").addEventListener("click", () => {
      STATE.pinnedPixels = [];
      renderChipMap();
      refreshPixelInspection();
    });
    $("chkPixelRawMarkers").addEventListener("change", renderPixelTraceChart);
    $("chkPixelShowRegions").addEventListener("change", renderPixelTraceChart);

    // Profiles Controls
    $("chkRowRegionBounds").addEventListener("change", renderProfileCharts);
    $("chkCol250Guide").addEventListener("change", renderProfileCharts);
    $("multiChargeScope").addEventListener("change", (e) => {
      STATE.multiChargeScope = e.target.value;
      renderMultiChargeHistChart();
    });
    document.querySelectorAll("[data-mchist-norm]").forEach((btn) => {
      btn.addEventListener("click", () => {
        STATE.mcHistNorm = btn.dataset.mchistNorm;
        document.querySelectorAll("[data-mchist-norm]").forEach((b) => b.classList.toggle("active", b === btn));
        renderMultiChargeHistChart();
      });
    });
    $("deadSearchInput").addEventListener("input", renderDeadPixelsTable);

    // Export Controls
    $("btnExportCsv").addEventListener("click", downloadCsvExport);
    $("btnRefreshMacro").addEventListener("click", refreshRootMacro);
    $("btnCopyMacro").addEventListener("click", async () => {
      if (!STATE.macroCode) await refreshRootMacro();
      try {
        await navigator.clipboard.writeText(STATE.macroCode);
        showToast("CERN ROOT macro copied to clipboard!", "success");
      } catch (_) {
        showToast("Clipboard permission denied — use Download .C.", "error");
      }
    });
    $("btnDownloadMacro").addEventListener("click", async () => {
      if (!STATE.macroCode) await refreshRootMacro();
      const blob = new Blob([STATE.macroCode], { type: "text/plain;charset=utf-8" });
      triggerDownloadBlob(blob, STATE.macroFilename || "itk_masterboard.C");
      showToast(`Downloaded ${STATE.macroFilename}`, "success");
    });

    // PNG Save Buttons (on cards & Export gallery)
    document.querySelectorAll("[data-save-chart]").forEach((btn) => {
      btn.addEventListener("click", () => exportCanvasHighResPng(btn.dataset.saveChart));
    });

    // Attach interactive hover to every chart canvas
    [
      "chartRegionCurves",
      "chartRegionHist",
      "chartRegionDelta",
      "chartPixelTraces",
      "chartRowProfile",
      "chartColProfile",
      "chartMultiChargeHist",
    ].forEach(attachChartHover);

    // Drag-and-drop .root file anywhere on window
    let dragCounter = 0;
    window.addEventListener("dragenter", (e) => {
      e.preventDefault();
      dragCounter++;
      $("dropOverlay").classList.remove("hidden");
    });
    window.addEventListener("dragover", (e) => {
      e.preventDefault();
    });
    window.addEventListener("dragleave", () => {
      dragCounter = Math.max(0, dragCounter - 1);
      if (dragCounter === 0) $("dropOverlay").classList.add("hidden");
    });
    window.addEventListener("drop", (e) => {
      e.preventDefault();
      dragCounter = 0;
      $("dropOverlay").classList.add("hidden");
      const file = e.dataTransfer?.files?.[0];
      if (file) {
        if (!file.name.toLowerCase().endsWith(".root")) {
          showToast("Please drop a CERN .root calibration file.", "error");
          return;
        }
        uploadRootFile(file);
      }
    });

    // Responsive canvas resize observer
    const ro = new ResizeObserver(() => {
      requestAnimationFrame(redrawAllVisibleCharts);
    });
    ro.observe($("mapViewport"));
    ro.observe(document.querySelector(".tab-body"));
  }

  function cancelRegionEdit() {
    $("regEditId").value = "";
    $("regName").value = "";
    $("btnSaveRegion").textContent = "+ Add";
    $("btnCancelEditRegion").classList.add("hidden");
  }

  // --------------------------------------------------------------------------
  // 11. Bootstrap
  // --------------------------------------------------------------------------

  async function bootstrap() {
    initControls();
    initMapInteractions();
    await refreshFileList();

    // Poll /api/info briefly in case app.py is still finishing startup preload
    for (let attempt = 0; attempt < 15; attempt++) {
      try {
        const info = await apiJson("/api/info");
        if (info && info.loaded) {
          await onDatasetLoaded(info);
          return;
        }
      } catch (_) {}
      await new Promise((r) => setTimeout(r, 300));
    }
  }

  document.addEventListener("DOMContentLoaded", bootstrap);
})();
