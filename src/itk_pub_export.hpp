#pragma once

#include "itk_core.hpp"
#include "itk_colormaps.hpp"

#include <string>
#include <vector>

namespace itk {

enum class PubDiagramId : int {
    ChipToTMap = 0,
    LeastChargeMap = 1,
    AlwaysDeadMap = 2,
    MeanToTvsCharge = 3,
    DeltaToTvsCharge = 4,
    RegionToTDist = 5,
    MultiChargeToTDist = 6,
    PixelVsRegionTraces = 7,
    RowAverageProfile = 8,
    ColAverageProfile = 9,
    DeadSpatialProfiles = 10,
    COUNT = 11
};

struct PubDiagramMeta {
    PubDiagramId id;
    const char* short_name;
    const char* file_slug;
    const char* category;
    const char* description;
};

inline const PubDiagramMeta& get_pub_diagram_meta(PubDiagramId id) {
    static const PubDiagramMeta kMeta[static_cast<int>(PubDiagramId::COUNT)] = {
        {PubDiagramId::ChipToTMap,          "2D Whole-Chip ToT Map @ Selected Q",     "01_chip_tot_map",          "2D Maps",     "400x384 spatial ToT heatmap at the selected injected charge with colorbar and optional overlays."},
        {PubDiagramId::LeastChargeMap,      "2D Turn-on Q (ToT > 0) Map",             "02_least_charge_map",      "2D Maps",     "Lowest calibration charge step yielding ToT > 0 across all pixels (not S-curve 50% threshold)."},
        {PubDiagramId::AlwaysDeadMap,       "2D Always-Dead Pixels Map (ToT = 0)",    "03_always_dead_map",       "2D Maps",     "Locations of permanently dead pixels (ToT = 0 across all pulses) with coordinate labels when N <= 40."},
        {PubDiagramId::MeanToTvsCharge,     "Mean ToT vs Injected Charge (Regions)",  "04_mean_tot_vs_charge",    "Regions",     "Empirical Mean ToT across all charges for visible regions with +/-1 sigma (RMS) spread bars."},
        {PubDiagramId::DeltaToTvsCharge,    "Delta <ToT> Difference (Region B - A)",  "05_delta_tot_vs_charge",   "Regions",     "Empirical region difference Delta<ToT> = Mean(B) - Mean(A) vs charge with propagated statistical SE."},
        {PubDiagramId::RegionToTDist,       "ToT Distributions (0.1 BC) - Regions",   "06_region_tot_dist",       "Histograms",  "Overlaid 0.1-BC step histograms comparing visible regions at the selected charge."},
        {PubDiagramId::MultiChargeToTDist,  "Multi-Charge ToT Distributions (0.1 BC)","07_multicharge_tot_dist",  "Histograms",  "Small-multiple 0.1-BC ToT distributions across selected charges with shared X/Y axes (or overlaid)."},
        {PubDiagramId::PixelVsRegionTraces, "Specific Pixel(s) vs Region Traces",     "08_pixel_vs_region",       "Pixels",      "Pinned pixel empirical ToT vs charge traces overlaid on visible region and chip averages."},
        {PubDiagramId::RowAverageProfile,   "1D Row Average Profile (384 Rows)",      "09_row_average_profile",   "Profiles",    "Row-averaged ToT across all 384 rows at the selected charge."},
        {PubDiagramId::ColAverageProfile,   "1D Column Average Profile (400 Cols)",   "10_col_average_profile",   "Profiles",    "Column-averaged ToT across all 400 columns at the selected charge."},
        {PubDiagramId::DeadSpatialProfiles, "Always-Dead Pixels per Column & Row",    "11_dead_spatial_profiles", "Dead Pixels", "Two-panel spatial distribution of permanently dead pixels projected onto Columns and Rows."}
    };
    int idx = static_cast<int>(id);
    if (idx < 0 || idx >= static_cast<int>(PubDiagramId::COUNT)) idx = 0;
    return kMeta[idx];
}

struct PubExportConfig {
    // Which specific diagrams to export (core 4 checked by default)
    bool selected[static_cast<int>(PubDiagramId::COUNT)] = {
        true, false, false, true, true, true, false, false, false, false, false
    };

    // Output formats
    bool export_png = true;         // Native antialiased GDI+ PNG (Win32)
    bool export_svg = true;         // Pure C++17 vector SVG (cross-platform)
    bool export_root_macro = false; // Standalone empirical CERN ROOT .C macro

    // Empirical Figure Export Settings
    int width_px = 1800;            // 1200x800 (Slide), 1800x1200 (Pub), 2400x1600 (300 DPI Print)
    int height_px = 1200;
    bool show_atlas_header = true;
    std::string experiment_tag = "ITkPixV2";         // Bold italic stamp (empty = omit)
    std::string status_tag = "Work in Progress";     // Status label (Work in Progress / Internal / Preliminary / etc.)
    std::string subtitle = "";                       // Optional custom line; auto-populated from dataset if empty
    bool stats_outside = true;                       // Place empirical summary box cleanly outside plot frame
    bool overlay_regions_on_maps = true;             // Draw visible ROI boxes on 2D maps
    bool overlay_pixels_on_maps = true;              // Draw pinned pixel crosshairs on 2D maps
    bool overlay_dead_on_tot = false;                // Overlay always-dead markers on 2D ToT map
    bool show_dead_labels = true;                    // Draw (col,row) labels on Always-Dead map when N <= 40
    bool show_sigma_bars = true;                     // Show +/-1 sigma (RMS) spread bars on Mean ToT vs Charge
    bool show_delta_se_bars = true;                  // Show +/-1 Stat. SE error bars on Delta <ToT> vs Charge
    bool overlay_regions_profiles = true;            // Overlay visible ROIs on 1D Row/Column profiles
    bool show_raw_markers = true;                    // Overlay stored raw TTree markers on Pixel traces
    bool hist_as_density = true;                     // Probability density vs raw counts on histograms
    bool multicharge_split_panels = true;            // Split Multi-Charge ToT into stacked mini-panels with identical X/Y axes
    bool show_col250_guide = false;                  // Dashed vertical reference column guide on 1D Column profile (default OFF)
    int  ref_col = 200;                              // Reference column index when guide is enabled
};

struct PubExportContext {
    int charge_idx = 16;
    std::vector<int> selected_charges;
    DataMode data_mode = DataMode::ZOH;
    bool include_zero = false;
    ColormapId colormap = ColormapId::Viridis;
    bool axes_row_x = false;        // false => X=Col[0..399], Y=Row[0..383]; true => X=Row[0..383], Y=Col[0..399]
    bool fixed_scale = true;
    std::vector<RegionDef> visible_regions;
    std::vector<PixelPin> pinned_pixels;
    int diff_reg_a = 0;
    int diff_reg_b = 1;
    int multi_q_target_region = -1; // -1 = Whole Chip, else index into visible_regions
};

struct PubExportResult {
    bool ok = false;
    int files_written = 0;
    std::vector<std::string> written_paths;
    std::vector<std::string> warnings;
    std::string error_msg;
    double elapsed_ms = 0.0;
};

// Export all checked diagrams into `output_dir` using full CERN/ATLAS publication styling.
// Strictly empirical — ZERO fit functions anywhere.
PubExportResult export_publication_diagrams(
    const ITKDataset& dataset,
    const PubExportConfig& cfg,
    const PubExportContext& ctx,
    const std::string& output_dir);

// Preview the exact list of filenames that will be generated for the current selection.
std::vector<std::string> preview_publication_filenames(
    const ITKDataset& dataset,
    const PubExportConfig& cfg,
    const PubExportContext& ctx);

} // namespace itk
