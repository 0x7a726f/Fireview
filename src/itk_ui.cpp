#include "itk_ui.hpp"
#include "implot.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>

namespace itk {

namespace {

// High-contrast, colorblind-friendly palette for regions and pinned pixels
const float kRegionPalette[][4] = {
    {0.22f, 0.74f, 0.97f, 1.0f}, // Sky Cyan
    {0.98f, 0.57f, 0.24f, 1.0f}, // Warm Orange
    {0.29f, 0.87f, 0.50f, 1.0f}, // Emerald Green
    {0.96f, 0.45f, 0.71f, 1.0f}, // Rose Pink
    {0.75f, 0.52f, 0.99f, 1.0f}, // Soft Violet
    {0.98f, 0.80f, 0.08f, 1.0f}, // Amber Gold
    {0.18f, 0.83f, 0.75f, 1.0f}, // Teal
    {0.97f, 0.44f, 0.44f, 1.0f}, // Coral Red
};
constexpr int kRegionPaletteCount = static_cast<int>(sizeof(kRegionPalette) / sizeof(kRegionPalette[0]));

const float kPixelPalette[][4] = {
    {1.00f, 0.30f, 0.30f, 1.0f},
    {1.00f, 0.85f, 0.15f, 1.0f},
    {0.20f, 1.00f, 0.60f, 1.0f},
    {0.95f, 0.40f, 1.00f, 1.0f},
    {0.30f, 0.90f, 1.00f, 1.0f},
    {1.00f, 0.60f, 0.20f, 1.0f},
};
constexpr int kPixelPaletteCount = static_cast<int>(sizeof(kPixelPalette) / sizeof(kPixelPalette[0]));

inline ImVec4 to_imvec4(const float c[4], float alpha_override = -1.0f) {
    return ImVec4(c[0], c[1], c[2], alpha_override >= 0.0f ? alpha_override : c[3]);
}

inline ImU32 to_imu32(const float c[4], float alpha_override = -1.0f) {
    return ImGui::ColorConvertFloat4ToU32(to_imvec4(c, alpha_override));
}

std::string format_charge(double q) {
    char buf[64];
    if (std::fabs(q - std::round(q)) < 1e-3) {
        long long qi = static_cast<long long>(std::llround(q));
        std::string s = std::to_string(qi);
        std::string out;
        int n = static_cast<int>(s.size());
        for (int i = 0; i < n; ++i) {
            if (i > 0 && (n - i) % 3 == 0 && s[i - 1] != '-') {
                out.push_back(',');
            }
            out.push_back(s[i]);
        }
        return out + " e-";
    }
    std::snprintf(buf, sizeof(buf), "%.1f e-", q);
    return std::string(buf);
}

std::string format_charge_short(double q) {
    char buf[32];
    if (q >= 1000.0) {
        double k = q / 1000.0;
        if (std::fabs(k - std::round(k)) < 0.05) {
            std::snprintf(buf, sizeof(buf), "%.0fk", std::round(k));
        } else {
            std::snprintf(buf, sizeof(buf), "%.1fk", k);
        }
        return std::string(buf);
    }
    std::snprintf(buf, sizeof(buf), "%.0f", q);
    return std::string(buf);
}

std::string basename_only(const std::string& p) {
    try {
        return std::filesystem::path(p).filename().string();
    } catch (...) {
        return p;
    }
}

std::string to_lower_copy(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool is_finite_f(float v) { return std::isfinite(v); }
bool is_finite_d(double v) { return std::isfinite(v); }

// Histogram X-axis bin edges/centers (0.0, 0.1, ..., 15.9 BC)
const std::vector<double>& hist_bin_edges() {
    static std::vector<double> xs = []() {
        std::vector<double> v(HIST_BINS);
        for (int i = 0; i < HIST_BINS; ++i) {
            v[i] = HIST_MIN + i * HIST_WIDTH;
        }
        return v;
    }();
    return xs;
}

void draw_help_tooltip(const char* desc) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
        ImGui::TextUnformatted(desc);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

} // namespace

MasterboardApp::MasterboardApp() {
    std::memcpy(new_reg_color_, kRegionPalette[0], sizeof(new_reg_color_));
}

MasterboardApp::~MasterboardApp() {
    dataset_.close();
}

void MasterboardApp::init(const std::string& app_dir,
                          const PlatformHooks& hooks,
                          const std::string& initial_file) {
    app_dir_ = app_dir;
    hooks_ = hooks;
    apply_theme(true);

    discovered_files_ = ITKDataset::discover_root_files(app_dir_);

    // Choose initial file: CLI arg > Scc7 default > first discovered file
    std::string to_load = initial_file;
    if (to_load.empty() && !discovered_files_.empty()) {
        for (const auto& f : discovered_files_) {
            std::string low = to_lower_copy(basename_only(f));
            if (low.find("scc7") != std::string::npos && low.rfind(".root") != std::string::npos) {
                to_load = f;
                break;
            }
        }
        if (to_load.empty()) {
            for (const auto& f : discovered_files_) {
                std::string low = to_lower_copy(basename_only(f));
                if (low.find("scc7") != std::string::npos) {
                    to_load = f;
                    break;
                }
            }
        }
        if (to_load.empty()) {
            to_load = discovered_files_.front();
        }
    }

    if (!to_load.empty()) {
        load_file(to_load, false);
    } else {
        set_status("No .root / .itkbin files discovered. Click 'Open .root File...' or drag-and-drop a file.", false);
    }
}

void MasterboardApp::apply_theme(bool dark) {
    dark_mode_ = dark;
    ImGuiStyle& st = ImGui::GetStyle();
    if (dark) {
        ImGui::StyleColorsDark(&st);
    } else {
        ImGui::StyleColorsLight(&st);
    }

    st.WindowRounding = 0.0f;
    st.ChildRounding = 6.0f;
    st.FrameRounding = 4.0f;
    st.PopupRounding = 5.0f;
    st.ScrollbarRounding = 6.0f;
    st.GrabRounding = 4.0f;
    st.TabRounding = 5.0f;
    st.WindowBorderSize = 0.0f;
    st.ChildBorderSize = 1.0f;
    st.FrameBorderSize = 1.0f;
    st.WindowPadding = ImVec2(8.0f, 8.0f);
    st.FramePadding = ImVec2(7.0f, 4.0f);
    st.ItemSpacing = ImVec2(7.0f, 5.0f);
    st.ScrollbarSize = 12.0f;

    ImVec4* c = st.Colors;
    if (dark) {
        // Dark Slate + CERN Blue
        c[ImGuiCol_Text]                 = ImVec4(0.93f, 0.95f, 0.98f, 1.00f);
        c[ImGuiCol_TextDisabled]         = ImVec4(0.55f, 0.62f, 0.72f, 1.00f);
        c[ImGuiCol_WindowBg]             = ImVec4(0.06f, 0.09f, 0.14f, 1.00f);
        c[ImGuiCol_ChildBg]              = ImVec4(0.09f, 0.13f, 0.20f, 1.00f);
        c[ImGuiCol_PopupBg]              = ImVec4(0.10f, 0.14f, 0.22f, 0.98f);
        c[ImGuiCol_Border]               = ImVec4(0.20f, 0.27f, 0.38f, 0.85f);
        c[ImGuiCol_FrameBg]              = ImVec4(0.13f, 0.18f, 0.27f, 1.00f);
        c[ImGuiCol_FrameBgHovered]       = ImVec4(0.17f, 0.25f, 0.37f, 1.00f);
        c[ImGuiCol_FrameBgActive]        = ImVec4(0.11f, 0.36f, 0.62f, 1.00f);
        c[ImGuiCol_TitleBg]              = ImVec4(0.07f, 0.10f, 0.16f, 1.00f);
        c[ImGuiCol_TitleBgActive]        = ImVec4(0.00f, 0.33f, 0.63f, 1.00f);
        c[ImGuiCol_Button]               = ImVec4(0.15f, 0.22f, 0.33f, 1.00f);
        c[ImGuiCol_ButtonHovered]        = ImVec4(0.06f, 0.42f, 0.75f, 1.00f);
        c[ImGuiCol_ButtonActive]         = ImVec4(0.00f, 0.33f, 0.63f, 1.00f);
        c[ImGuiCol_Header]               = ImVec4(0.08f, 0.35f, 0.62f, 0.65f);
        c[ImGuiCol_HeaderHovered]        = ImVec4(0.11f, 0.45f, 0.78f, 0.85f);
        c[ImGuiCol_HeaderActive]         = ImVec4(0.00f, 0.33f, 0.63f, 1.00f);
        c[ImGuiCol_Separator]            = ImVec4(0.20f, 0.27f, 0.38f, 0.85f);
        c[ImGuiCol_SliderGrab]           = ImVec4(0.22f, 0.68f, 0.98f, 1.00f);
        c[ImGuiCol_SliderGrabActive]     = ImVec4(0.38f, 0.78f, 1.00f, 1.00f);
        c[ImGuiCol_CheckMark]            = ImVec4(0.22f, 0.74f, 0.98f, 1.00f);
        c[ImGuiCol_Tab]                  = ImVec4(0.12f, 0.17f, 0.26f, 1.00f);
        c[ImGuiCol_TabHovered]           = ImVec4(0.08f, 0.42f, 0.76f, 1.00f);
        c[ImGuiCol_TabSelected]          = ImVec4(0.00f, 0.36f, 0.68f, 1.00f);
        c[ImGuiCol_TableHeaderBg]        = ImVec4(0.12f, 0.18f, 0.28f, 1.00f);
        c[ImGuiCol_TableBorderStrong]    = ImVec4(0.22f, 0.30f, 0.42f, 1.00f);
        c[ImGuiCol_TableBorderLight]     = ImVec4(0.16f, 0.22f, 0.32f, 0.80f);
        c[ImGuiCol_TableRowBg]           = ImVec4(0.09f, 0.13f, 0.20f, 0.40f);
        c[ImGuiCol_TableRowBgAlt]        = ImVec4(0.12f, 0.17f, 0.25f, 0.55f);

        ImPlot::StyleColorsDark();
        ImPlotStyle& ps = ImPlot::GetStyle();
        ps.Colors[ImPlotCol_FrameBg]    = ImVec4(0.09f, 0.13f, 0.20f, 1.00f);
        ps.Colors[ImPlotCol_PlotBg]     = ImVec4(0.06f, 0.09f, 0.14f, 1.00f);
        ps.Colors[ImPlotCol_PlotBorder] = ImVec4(0.22f, 0.30f, 0.42f, 1.00f);
        ps.Colors[ImPlotCol_AxisGrid]   = ImVec4(0.40f, 0.50f, 0.65f, 0.22f);
        ps.PlotPadding = ImVec2(8.0f, 8.0f);
    } else {
        // CERN Light Mode
        c[ImGuiCol_Text]                 = ImVec4(0.09f, 0.13f, 0.20f, 1.00f);
        c[ImGuiCol_TextDisabled]         = ImVec4(0.45f, 0.52f, 0.62f, 1.00f);
        c[ImGuiCol_WindowBg]             = ImVec4(0.93f, 0.95f, 0.97f, 1.00f);
        c[ImGuiCol_ChildBg]              = ImVec4(0.99f, 0.99f, 1.00f, 1.00f);
        c[ImGuiCol_PopupBg]              = ImVec4(1.00f, 1.00f, 1.00f, 0.98f);
        c[ImGuiCol_Border]               = ImVec4(0.78f, 0.83f, 0.89f, 1.00f);
        c[ImGuiCol_FrameBg]              = ImVec4(0.94f, 0.96f, 0.98f, 1.00f);
        c[ImGuiCol_FrameBgHovered]       = ImVec4(0.86f, 0.91f, 0.97f, 1.00f);
        c[ImGuiCol_FrameBgActive]        = ImVec4(0.78f, 0.87f, 0.96f, 1.00f);
        c[ImGuiCol_Button]               = ImVec4(0.88f, 0.92f, 0.97f, 1.00f);
        c[ImGuiCol_ButtonHovered]        = ImVec4(0.00f, 0.42f, 0.78f, 0.22f);
        c[ImGuiCol_ButtonActive]         = ImVec4(0.00f, 0.33f, 0.63f, 0.35f);
        c[ImGuiCol_Header]               = ImVec4(0.00f, 0.33f, 0.63f, 0.18f);
        c[ImGuiCol_HeaderHovered]        = ImVec4(0.00f, 0.33f, 0.63f, 0.28f);
        c[ImGuiCol_HeaderActive]         = ImVec4(0.00f, 0.33f, 0.63f, 0.40f);
        c[ImGuiCol_SliderGrab]           = ImVec4(0.00f, 0.36f, 0.68f, 1.00f);
        c[ImGuiCol_SliderGrabActive]     = ImVec4(0.00f, 0.26f, 0.54f, 1.00f);
        c[ImGuiCol_CheckMark]            = ImVec4(0.00f, 0.36f, 0.68f, 1.00f);
        c[ImGuiCol_Tab]                  = ImVec4(0.88f, 0.92f, 0.96f, 1.00f);
        c[ImGuiCol_TabHovered]           = ImVec4(0.76f, 0.86f, 0.96f, 1.00f);
        c[ImGuiCol_TabSelected]          = ImVec4(0.00f, 0.36f, 0.68f, 1.00f);
        c[ImGuiCol_TableHeaderBg]        = ImVec4(0.90f, 0.93f, 0.97f, 1.00f);
        c[ImGuiCol_TableBorderStrong]    = ImVec4(0.76f, 0.81f, 0.88f, 1.00f);
        c[ImGuiCol_TableBorderLight]     = ImVec4(0.85f, 0.89f, 0.93f, 1.00f);
        c[ImGuiCol_TableRowBg]           = ImVec4(1.00f, 1.00f, 1.00f, 1.00f);
        c[ImGuiCol_TableRowBgAlt]        = ImVec4(0.96f, 0.97f, 0.99f, 1.00f);

        ImPlot::StyleColorsLight();
        ImPlotStyle& ps = ImPlot::GetStyle();
        ps.Colors[ImPlotCol_FrameBg]    = ImVec4(0.99f, 0.99f, 1.00f, 1.00f);
        ps.Colors[ImPlotCol_PlotBg]     = ImVec4(0.97f, 0.98f, 0.99f, 1.00f);
        ps.Colors[ImPlotCol_PlotBorder] = ImVec4(0.74f, 0.80f, 0.88f, 1.00f);
        ps.Colors[ImPlotCol_AxisGrid]   = ImVec4(0.30f, 0.40f, 0.55f, 0.20f);
        ps.PlotPadding = ImVec2(8.0f, 8.0f);
    }
}

void MasterboardApp::set_status(const std::string& msg, bool is_error) {
    status_msg_ = msg;
    status_is_error_ = is_error;
    status_timer_ = 8.0;
}

void MasterboardApp::mark_all_dirty() {
    dirty_texture_ = true;
    dirty_chip_stats_ = true;
    dirty_whole_chip_ = true;
    dirty_regions_ = true;
    dirty_pixels_ = true;
    dirty_dead_filter_ = true;
    dirty_macro_ = true;
}

void MasterboardApp::mark_charge_dirty() {
    dirty_texture_ = true;
    dirty_chip_stats_ = true;
    dirty_whole_chip_ = true;
    dirty_regions_ = true;
    dirty_pixels_ = true;
    dirty_macro_ = true;
}

void MasterboardApp::mark_regions_dirty() {
    dirty_regions_ = true;
    dirty_pixels_ = true;
    dirty_macro_ = true;
}

void MasterboardApp::mark_pixels_dirty() {
    dirty_pixels_ = true;
    dirty_macro_ = true;
}

int MasterboardApp::find_nearest_charge_idx(double target_charge) const {
    if (!dataset_.is_loaded() || dataset_.info().n_charges <= 0) return 0;
    const auto& qs = dataset_.info().charges;
    int best = 0;
    double best_diff = std::fabs(qs[0] - target_charge);
    for (int i = 1; i < static_cast<int>(qs.size()); ++i) {
        double d = std::fabs(qs[i] - target_charge);
        if (d < best_diff) {
            best_diff = d;
            best = i;
        }
    }
    return best;
}

void MasterboardApp::reset_map_view() {
    int n_cols = dataset_.is_loaded() ? dataset_.info().n_cols : 400;
    int n_rows = dataset_.is_loaded() ? dataset_.info().n_rows : 384;
    if (!swap_axes_) {
        view_x0_ = 0.0; view_x1_ = static_cast<double>(n_rows);
        view_y0_ = 0.0; view_y1_ = static_cast<double>(n_cols);
    } else {
        view_x0_ = 0.0; view_x1_ = static_cast<double>(n_cols);
        view_y0_ = 0.0; view_y1_ = static_cast<double>(n_rows);
    }
}

void MasterboardApp::init_default_charges_and_regions() {
    if (!dataset_.is_loaded()) return;

    // Default to 6000 e- (MIP reference)
    charge_idx_ = find_nearest_charge_idx(6000.0);

    // Default specific charges for multi-charge comparison tables & plots
    selected_charges_.clear();
    const double defaults[] = {1500.0, 3000.0, 6000.0, 9000.0, 15000.0};
    for (double q : defaults) {
        int idx = find_nearest_charge_idx(q);
        if (std::find(selected_charges_.begin(), selected_charges_.end(), idx) == selected_charges_.end()) {
            selected_charges_.push_back(idx);
        }
    }
    std::sort(selected_charges_.begin(), selected_charges_.end());

    // Initialize default classic 2-region comparison if user hasn't created any yet
    if (regions_.empty()) {
        apply_preset_split_cols();
    }

    // Pin 1 representative pixel if none pinned
    if (pinned_pixels_.empty()) {
        pin_pixel(100, 192);
        pin_pixel(320, 192);
    }

    reset_map_view();
    mark_all_dirty();
}

bool MasterboardApp::load_file(const std::string& path, bool force_rebuild) {
    std::string err;
    if (!dataset_.load(path, force_rebuild, err)) {
        set_status("Failed to load '" + basename_only(path) + "': " + err, true);
        return false;
    }

    // Add to discovered list if not already present
    selected_file_idx_ = -1;
    for (int i = 0; i < static_cast<int>(discovered_files_.size()); ++i) {
        if (discovered_files_[i] == path) {
            selected_file_idx_ = i;
            break;
        }
    }
    if (selected_file_idx_ < 0) {
        discovered_files_.insert(discovered_files_.begin(), path);
        selected_file_idx_ = 0;
    }

    const auto& info = dataset_.info();
    if (hooks_.set_window_title) {
        hooks_.set_window_title("ATLAS ITkPixV2 Masterboard — " + info.filename +
                                " [" + info.engine_used + "]");
    }

    init_default_charges_and_regions();

    char buf[256];
    std::snprintf(buf, sizeof(buf), "Loaded %s (%d charges, %d dead px) via %s in %.2f ms",
                  info.filename.c_str(), info.n_charges, info.total_dead_pixels,
                  info.engine_used.c_str(), info.load_time_ms);
    set_status(buf, false);
    return true;
}

void MasterboardApp::on_file_dropped(const std::string& path) {
    load_file(path, false);
}

void MasterboardApp::add_region(const std::string& name, int c0, int c1, int r0, int r1, const float col[4]) {
    int max_c = dataset_.is_loaded() ? (dataset_.info().n_cols - 1) : 399;
    int max_r = dataset_.is_loaded() ? (dataset_.info().n_rows - 1) : 383;
    c0 = std::clamp(c0, 0, max_c);
    c1 = std::clamp(c1, 0, max_c);
    r0 = std::clamp(r0, 0, max_r);
    r1 = std::clamp(r1, 0, max_r);
    if (c0 > c1) std::swap(c0, c1);
    if (r0 > r1) std::swap(r0, r1);

    RegionDef reg;
    reg.id = next_region_id_++;
    reg.name = name.empty() ? ("Region " + std::to_string(reg.id)) : name;
    reg.col_min = c0;
    reg.col_max = c1;
    reg.row_min = r0;
    reg.row_max = r1;
    reg.visible = true;
    if (col) {
        std::memcpy(reg.color, col, sizeof(reg.color));
    } else {
        const float* p = kRegionPalette[(reg.id - 1) % kRegionPaletteCount];
        std::memcpy(reg.color, p, sizeof(reg.color));
    }
    regions_.push_back(reg);

    // Advance default color for next manual region
    const float* next_c = kRegionPalette[regions_.size() % kRegionPaletteCount];
    std::memcpy(new_reg_color_, next_c, sizeof(new_reg_color_));

    mark_regions_dirty();
}

void MasterboardApp::pin_pixel(int col, int row) {
    int n_cols = dataset_.is_loaded() ? dataset_.info().n_cols : 400;
    int n_rows = dataset_.is_loaded() ? dataset_.info().n_rows : 384;
    col = std::clamp(col, 0, n_cols - 1);
    row = std::clamp(row, 0, n_rows - 1);

    for (const auto& p : pinned_pixels_) {
        if (p.col == col && p.row == row) {
            return; // Already pinned
        }
    }

    PixelPin pin;
    pin.col = col;
    pin.row = row;
    pin.pix_id = col * n_rows + row;
    const float* c = kPixelPalette[pinned_pixels_.size() % kPixelPaletteCount];
    std::memcpy(pin.color, c, sizeof(pin.color));
    char buf[48];
    std::snprintf(buf, sizeof(buf), "Px(%d,%d)", col, row);
    pin.label = buf;
    pinned_pixels_.push_back(pin);
    mark_pixels_dirty();
}

void MasterboardApp::remove_pinned_pixel(int idx) {
    if (idx >= 0 && idx < static_cast<int>(pinned_pixels_.size())) {
        pinned_pixels_.erase(pinned_pixels_.begin() + idx);
        mark_pixels_dirty();
    }
}

void MasterboardApp::apply_preset_whole_chip() {
    int max_c = dataset_.is_loaded() ? (dataset_.info().n_cols - 1) : 399;
    int max_r = dataset_.is_loaded() ? (dataset_.info().n_rows - 1) : 383;
    add_region("Whole Chip", 0, max_c, 0, max_r, kRegionPalette[0]);
}

void MasterboardApp::apply_preset_split_cols() {
    regions_.clear();
    int max_c = dataset_.is_loaded() ? (dataset_.info().n_cols - 1) : 399;
    int max_r = dataset_.is_loaded() ? (dataset_.info().n_rows - 1) : 383;
    int split = (std::min)(249, max_c);
    add_region("Cols 0-249", 0, split, 0, max_r, kRegionPalette[0]);
    if (split + 1 <= max_c) {
        add_region("Cols 250-399", split + 1, max_c, 0, max_r, kRegionPalette[1]);
    }
    diff_reg_a_ = 0;
    diff_reg_b_ = 1;
}

void MasterboardApp::apply_preset_irrad_rows() {
    regions_.clear();
    int max_c = dataset_.is_loaded() ? (dataset_.info().n_cols - 1) : 399;
    int max_r = dataset_.is_loaded() ? (dataset_.info().n_rows - 1) : 383;
    add_region("Zone 1 (Rows 0-129)",   0, max_c, 0,   (std::min)(129, max_r), kRegionPalette[0]);
    add_region("Zone 2 (Rows 130-179)", 0, max_c, 130, (std::min)(179, max_r), kRegionPalette[1]);
    add_region("Zone 3 (Rows 180-330)", 0, max_c, 180, (std::min)(330, max_r), kRegionPalette[2]);
    add_region("Zone 4 (Rows 331-383)", 0, max_c, 331, max_r,                  kRegionPalette[3]);
    diff_reg_a_ = 0;
    diff_reg_b_ = 2;
}

std::vector<int> MasterboardApp::build_effective_charge_indices() const {
    std::vector<int> out = selected_charges_;
    if (dataset_.is_loaded() && dataset_.info().n_charges > 0) {
        int clamped = std::clamp(charge_idx_, 0, dataset_.info().n_charges - 1);
        out.push_back(clamped);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<RegionDef> MasterboardApp::visible_regions() const {
    std::vector<RegionDef> out;
    out.reserve(regions_.size());
    for (const auto& r : regions_) {
        if (r.visible) out.push_back(r);
    }
    return out;
}

void MasterboardApp::rebuild_chip_texture() {
    if (!dataset_.is_loaded()) return;
    const auto& info = dataset_.info();
    const int n_cols = info.n_cols;
    const int n_rows = info.n_rows;

    tex_w_ = swap_axes_ ? n_cols : n_rows;
    tex_h_ = swap_axes_ ? n_rows : n_cols;
    tex_rgba_.resize(static_cast<size_t>(tex_w_) * static_cast<size_t>(tex_h_));

    const ColormapLUT& lut = get_colormap_lut(colormap_);
    const uint32_t col_nan     = ColormapLUT::pack_rgba(24, 30, 42, 255);
    const uint32_t col_zero    = ColormapLUT::pack_rgba(14, 19, 28, 255);
    const uint32_t col_alive   = dark_mode_ ? ColormapLUT::pack_rgba(30, 44, 64, 255)
                                            : ColormapLUT::pack_rgba(218, 227, 238, 255);
    const uint32_t col_dead    = ColormapLUT::pack_rgba(244, 48, 86, 255);

    if (map_layer_ == MapLayer::ToT) {
        const float* ptr = dataset_.chip_map_ptr(charge_idx_, data_mode_);
        float vmin = 0.0f;
        float vmax = 15.0f;
        if (!fixed_scale_ && ptr) {
            float lo = std::numeric_limits<float>::infinity();
            float hi = -std::numeric_limits<float>::infinity();
            for (int i = 0; i < info.total_pixels; ++i) {
                float v = ptr[i];
                if (std::isfinite(v) && (include_zero_ || v > 0.0f)) {
                    if (v < lo) lo = v;
                    if (v > hi) hi = v;
                }
            }
            if (std::isfinite(lo) && std::isfinite(hi) && hi > lo + 1e-4f) {
                vmin = lo;
                vmax = hi;
            }
        }
        tex_vmin_ = vmin;
        tex_vmax_ = vmax;
        const float inv_span = (vmax > vmin + 1e-6f) ? (255.0f / (vmax - vmin)) : 0.0f;

        for (int ty = 0; ty < tex_h_; ++ty) {
            for (int tx = 0; tx < tex_w_; ++tx) {
                int col = swap_axes_ ? tx : (n_cols - 1 - ty);
                int row = swap_axes_ ? (n_rows - 1 - ty) : tx;
                float v = ptr ? ptr[col * n_rows + row] : std::numeric_limits<float>::quiet_NaN();
                uint32_t px = col_nan;
                if (std::isfinite(v)) {
                    if (!include_zero_ && v <= 0.0f) {
                        px = col_zero;
                    } else {
                        int idx = static_cast<int>((v - vmin) * inv_span + 0.5f);
                        idx = std::clamp(idx, 0, 255);
                        px = lut.rgba[idx];
                    }
                }
                tex_rgba_[static_cast<size_t>(ty) * tex_w_ + tx] = px;
            }
        }
    } else if (map_layer_ == MapLayer::LeastCharge) {
        const float* ptr = dataset_.least_charge_ptr();
        float vmin = 0.0f;
        float vmax = info.charges.empty() ? 30000.0f : static_cast<float>(info.charges.back());
        if (ptr) {
            float lo = std::numeric_limits<float>::infinity();
            float hi = -std::numeric_limits<float>::infinity();
            for (int i = 0; i < info.total_pixels; ++i) {
                float v = ptr[i];
                if (std::isfinite(v) && v > 0.0f) {
                    if (v < lo) lo = v;
                    if (v > hi) hi = v;
                }
            }
            if (std::isfinite(lo) && std::isfinite(hi) && hi > lo + 1e-3f) {
                vmin = lo;
                vmax = hi;
            }
        }
        tex_vmin_ = vmin;
        tex_vmax_ = vmax;
        const float inv_span = (vmax > vmin + 1e-6f) ? (255.0f / (vmax - vmin)) : 0.0f;

        for (int ty = 0; ty < tex_h_; ++ty) {
            for (int tx = 0; tx < tex_w_; ++tx) {
                int col = swap_axes_ ? tx : (n_cols - 1 - ty);
                int row = swap_axes_ ? (n_rows - 1 - ty) : tx;
                float v = ptr ? ptr[col * n_rows + row] : std::numeric_limits<float>::quiet_NaN();
                uint32_t px = col_dead; // Never turns on = dead pixel
                if (std::isfinite(v) && v > 0.0f) {
                    int idx = static_cast<int>((v - vmin) * inv_span + 0.5f);
                    idx = std::clamp(idx, 0, 255);
                    px = lut.rgba[idx];
                }
                tex_rgba_[static_cast<size_t>(ty) * tex_w_ + tx] = px;
            }
        }
    } else { // MapLayer::DeadPixels
        const uint8_t* mask = dataset_.dead_mask_ptr();
        tex_vmin_ = 0.0f;
        tex_vmax_ = 1.0f;
        for (int ty = 0; ty < tex_h_; ++ty) {
            for (int tx = 0; tx < tex_w_; ++tx) {
                int col = swap_axes_ ? tx : (n_cols - 1 - ty);
                int row = swap_axes_ ? (n_rows - 1 - ty) : tx;
                uint8_t is_dead = mask ? mask[col * n_rows + row] : 0;
                tex_rgba_[static_cast<size_t>(ty) * tex_w_ + tx] = is_dead ? col_dead : col_alive;
            }
        }
    }

    if (hooks_.upload_chip_texture) {
        chip_tex_id_ = hooks_.upload_chip_texture(tex_rgba_.data(), tex_w_, tex_h_);
    }
    dirty_texture_ = false;
}

void MasterboardApp::sync_state_if_needed() {
    if (!dataset_.is_loaded()) return;

    if (dirty_texture_) {
        rebuild_chip_texture();
    }

    if (dirty_chip_stats_) {
        cached_chip_summary_ = dataset_.compute_chip_summary(charge_idx_, data_mode_, include_zero_);
        dirty_chip_stats_ = false;
    }

    if (dirty_whole_chip_ || dirty_regions_ || dirty_pixels_) {
        cached_eff_charges_ = build_effective_charge_indices();
    }

    if (dirty_whole_chip_) {
        RegionDef wc;
        wc.id = 0;
        wc.name = "Whole Chip";
        wc.col_min = 0;
        wc.col_max = dataset_.info().n_cols - 1;
        wc.row_min = 0;
        wc.row_max = dataset_.info().n_rows - 1;
        wc.visible = true;
        auto bundle = dataset_.compare_regions({wc}, cached_eff_charges_, data_mode_, include_zero_);
        if (!bundle.regions.empty()) {
            cached_whole_chip_ = std::move(bundle.regions[0]);
        } else {
            cached_whole_chip_ = RegionResult{};
        }
        dirty_whole_chip_ = false;
    }

    if (dirty_regions_) {
        auto vis = visible_regions();
        cached_reg_bundle_ = dataset_.compare_regions(vis, cached_eff_charges_, data_mode_, include_zero_);
        int nr = static_cast<int>(cached_reg_bundle_.regions.size());
        if (diff_reg_a_ >= nr) diff_reg_a_ = 0;
        if (diff_reg_b_ >= nr) diff_reg_b_ = nr > 1 ? 1 : 0;
        dirty_regions_ = false;
    }

    if (dirty_pixels_) {
        auto vis = visible_regions();
        cached_pixel_reports_ = dataset_.inspect_pixels(
            pinned_pixels_, cached_eff_charges_, vis, data_mode_, include_zero_);
        dirty_pixels_ = false;
    }

    if (dirty_dead_filter_) {
        filtered_dead_indices_.clear();
        const auto& dead = dataset_.dead_pixels();
        std::string query = to_lower_copy(dead_filter_buf_);
        // Trim whitespace
        while (!query.empty() && std::isspace(static_cast<unsigned char>(query.front()))) query.erase(query.begin());
        while (!query.empty() && std::isspace(static_cast<unsigned char>(query.back()))) query.pop_back();

        filtered_dead_indices_.reserve(dead.size());
        char line_buf[64];
        for (int i = 0; i < static_cast<int>(dead.size()); ++i) {
            if (query.empty()) {
                filtered_dead_indices_.push_back(i);
            } else {
                std::snprintf(line_buf, sizeof(line_buf), "%d %d,%d c%d r%d",
                              dead[i].pix_id, dead[i].col, dead[i].row, dead[i].col, dead[i].row);
                if (std::string(line_buf).find(query) != std::string::npos) {
                    filtered_dead_indices_.push_back(i);
                }
            }
        }
        dirty_dead_filter_ = false;
    }
}

void MasterboardApp::render_frame(float dt_sec) {
    // Handle Auto-Sweep playback across charge indices
    if (auto_sweep_ && dataset_.is_loaded() && dataset_.info().n_charges > 1) {
        sweep_accum_ += dt_sec * sweep_fps_;
        if (sweep_accum_ >= 1.0f) {
            int steps = static_cast<int>(sweep_accum_);
            sweep_accum_ -= static_cast<float>(steps);
            charge_idx_ = (charge_idx_ + steps) % dataset_.info().n_charges;
            mark_charge_dirty();
        }
    }

    if (status_timer_ > 0.0) {
        status_timer_ -= static_cast<double>(dt_sec);
    }

    sync_state_if_needed();

    // Full-viewport host window (zero outer scrollbars, clean native desktop feel)
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);

    ImGuiWindowFlags root_flags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 6.0f));
    ImGui::Begin("##MasterboardRoot", nullptr, root_flags);
    ImGui::PopStyleVar();

    render_top_bar(dt_sec);

    ImGui::Spacing();

    ImVec2 avail = ImGui::GetContentRegionAvail();
    float left_w = std::floor(avail.x * 0.515f);
    float right_w = avail.x - left_w - ImGui::GetStyle().ItemSpacing.x;
    float panel_h = (std::max)(200.0f, avail.y);

    render_left_chip_panel(left_w, panel_h);
    ImGui::SameLine();
    render_right_workbench(right_w, panel_h);

    ImGui::End();
}

void MasterboardApp::render_top_bar(float /*dt_sec*/) {
    ImGui::BeginChild("##TopHeaderBar", ImVec2(0.0f, 82.0f), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    // ---- Row 1: Title, Engine Badge, File Selector, Open Button, Theme Toggle ----
    ImGui::AlignTextToFramePadding();
    ImVec4 accent = dark_mode_ ? ImVec4(0.32f, 0.78f, 1.0f, 1.0f) : ImVec4(0.00f, 0.33f, 0.65f, 1.0f);
    ImGui::TextColored(accent, "ATLAS ITkPixV2 Masterboard");
    ImGui::SameLine();

    if (dataset_.is_loaded()) {
        const auto& info = dataset_.info();
        char badge[160];
        std::snprintf(badge, sizeof(badge), "C++17/DX11 | %s %.1f ms | %d px",
                      info.engine_used.c_str(), info.load_time_ms, info.total_pixels);
        ImGui::PushStyleColor(ImGuiCol_Button, dark_mode_ ? ImVec4(0.07f, 0.25f, 0.42f, 1.0f)
                                                          : ImVec4(0.84f, 0.91f, 0.98f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, dark_mode_ ? ImVec4(0.07f, 0.25f, 0.42f, 1.0f)
                                                                 : ImVec4(0.84f, 0.91f, 0.98f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, dark_mode_ ? ImVec4(0.07f, 0.25f, 0.42f, 1.0f)
                                                                : ImVec4(0.84f, 0.91f, 0.98f, 1.0f));
        ImGui::SmallButton(badge);
        ImGui::PopStyleColor(3);
        draw_help_tooltip("Zero-copy memory-mapped C++17 analytics + DirectX 11 GPU canvas. Strictly empirical (no fit functions).");

        if (info.is_plateau_compressed) {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.75f, 0.20f, 1.0f));
            ImGui::TextUnformatted("[Plateau-Compressed]");
            ImGui::PopStyleColor();
            draw_help_tooltip("This dataset omits redundant constant-ToT steps (like Scc7). ZOH mode faithfully reconstructs constant plateaus; Raw Tree mode shows only stored entries.");
        }
    }

    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();

    // Quick .root File Dropdown
    ImGui::SetNextItemWidth(275.0f);
    std::string preview_name = (selected_file_idx_ >= 0 && selected_file_idx_ < static_cast<int>(discovered_files_.size()))
                                   ? basename_only(discovered_files_[selected_file_idx_])
                                   : "(Select calibration file)";
    if (ImGui::BeginCombo("##FileCombo", preview_name.c_str())) {
        for (int i = 0; i < static_cast<int>(discovered_files_.size()); ++i) {
            bool is_sel = (i == selected_file_idx_);
            std::string label = basename_only(discovered_files_[i]) + "##f" + std::to_string(i);
            if (ImGui::Selectable(label.c_str(), is_sel)) {
                load_file(discovered_files_[i], false);
            }
            if (is_sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    ImGui::SameLine();
    if (ImGui::Button("Open .root File...")) {
        if (hooks_.open_root_dialog) {
            std::string chosen = hooks_.open_root_dialog();
            if (!chosen.empty()) {
                load_file(chosen, false);
            }
        }
    }
    draw_help_tooltip("Open any ATLAS ITkPixV2 calibration .root or .itkbin file (or drag-and-drop directly onto the window).");

    ImGui::SameLine();
    ImGui::TextDisabled("(Drop .root anywhere)");

    // Right-aligned Theme toggle button
    float right_btn_w = 112.0f;
    float cur_x = ImGui::GetCursorPosX();
    float target_x = ImGui::GetWindowContentRegionMax().x - right_btn_w;
    if (target_x > cur_x + 8.0f) {
        ImGui::SameLine(target_x);
    } else {
        ImGui::SameLine();
    }
    if (ImGui::Button(dark_mode_ ? "CERN Light" : "Dark Slate", ImVec2(right_btn_w, 0.0f))) {
        apply_theme(!dark_mode_);
        if (map_layer_ == MapLayer::DeadPixels) {
            dirty_texture_ = true;
        }
    }

    // ---- Row 2: Global Charge Scrubber, Quick Jumps, Auto-Sweep, ZOH/Raw, Active/All ----
    if (dataset_.is_loaded() && dataset_.info().n_charges > 0) {
        const auto& info = dataset_.info();
        int max_q_idx = info.n_charges - 1;
        double cur_q = info.charges[charge_idx_];

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Charge:");
        ImGui::SameLine();

        if (ImGui::Button("<##QPrev")) {
            charge_idx_ = (std::max)(0, charge_idx_ - 1);
            mark_charge_dirty();
        }
        ImGui::SameLine();

        char q_fmt[64];
        std::snprintf(q_fmt, sizeof(q_fmt), "[%d/%d] %s",
                      charge_idx_ + 1, info.n_charges, format_charge(cur_q).c_str());
        ImGui::SetNextItemWidth(220.0f);
        if (ImGui::SliderInt("##ChargeSlider", &charge_idx_, 0, max_q_idx, q_fmt)) {
            mark_charge_dirty();
        }
        ImGui::SameLine();

        if (ImGui::Button(">##QNext")) {
            charge_idx_ = (std::min)(max_q_idx, charge_idx_ + 1);
            mark_charge_dirty();
        }
        ImGui::SameLine();

        if (auto_sweep_) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.80f, 0.25f, 0.25f, 1.0f));
        }
        if (ImGui::Button(auto_sweep_ ? "Pause" : "Sweep")) {
            auto_sweep_ = !auto_sweep_;
            sweep_accum_ = 0.0f;
        }
        if (auto_sweep_) {
            ImGui::PopStyleColor();
        }
        draw_help_tooltip("Automatically sweep through all injected charge levels at smooth GPU speed.");

        ImGui::SameLine();
        struct QuickJump { const char* label; double q; };
        static const QuickJump jumps[] = {
            {"1.5k", 1500.0}, {"3k", 3000.0}, {"6k MIP", 6000.0},
            {"9k", 9000.0}, {"15k", 15000.0}, {"30k", 30000.0}
        };
        for (const auto& j : jumps) {
            int jidx = find_nearest_charge_idx(j.q);
            bool active = (jidx == charge_idx_);
            if (active) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.42f, 0.78f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
            }
            if (ImGui::SmallButton(j.label)) {
                charge_idx_ = jidx;
                auto_sweep_ = false;
                mark_charge_dirty();
            }
            if (active) {
                ImGui::PopStyleColor(2);
            }
            ImGui::SameLine();
        }

        ImGui::TextDisabled("|");
        ImGui::SameLine();

        // ZOH vs Raw mode toggle
        int mode_int = static_cast<int>(data_mode_);
        if (ImGui::RadioButton("ZOH", &mode_int, 0)) {
            data_mode_ = DataMode::ZOH;
            mark_all_dirty();
        }
        draw_help_tooltip("Zero-Order Hold Reconstructed: restores constant-ToT plateau steps omitted in Scc7-style compressed TTrees (standard for full-chip averages).");
        ImGui::SameLine();
        if (ImGui::RadioButton("Raw Tree", &mode_int, 1)) {
            data_mode_ = DataMode::Raw;
            mark_all_dirty();
        }
        draw_help_tooltip("Raw Tree Entries Only: leaves plateau-omitted points as NaN/missing so you can inspect exact raw TTree storage.");

        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();

        if (ImGui::Checkbox("Include ToT=0", &include_zero_)) {
            mark_all_dirty();
        }
        draw_help_tooltip("Unchecked (default): Active pixels only (ToT > 0). Checked: Includes unhit/dead pixels (ToT = 0) in means and histograms.");

        // Optional status notification on right side of Row 2
        if (!status_msg_.empty() && status_timer_ > 0.0) {
            ImGui::SameLine();
            ImVec4 st_col = status_is_error_ ? ImVec4(1.0f, 0.38f, 0.38f, 1.0f)
                                             : ImVec4(0.32f, 0.85f, 0.56f, 1.0f);
            ImGui::TextColored(st_col, " %s", status_msg_.c_str());
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", status_msg_.c_str());
            }
        }
    } else {
        ImVec4 st_col = status_is_error_ ? ImVec4(1.0f, 0.42f, 0.42f, 1.0f)
                                         : ImVec4(0.60f, 0.72f, 0.85f, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, st_col);
        ImGui::TextWrapped("%s", status_msg_.c_str());
        ImGui::PopStyleColor();
    }

    ImGui::EndChild();
}

void MasterboardApp::render_left_chip_panel(float panel_width, float panel_height) {
    ImGui::BeginChild("##LeftChipPanel", ImVec2(panel_width, panel_height), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    if (!dataset_.is_loaded()) {
        ImGui::TextWrapped("No calibration file loaded. Click 'Open .root File...' or drag-and-drop a .root / .itkbin file here.");
        ImGui::EndChild();
        return;
    }

    const auto& info = dataset_.info();
    const int n_cols = info.n_cols;
    const int n_rows = info.n_rows;

    // ---- Map Layer Selector Row ----
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Layer:");
    ImGui::SameLine();
    int layer_int = static_cast<int>(map_layer_);
    if (ImGui::RadioButton("ToT Map @ Q", &layer_int, 0)) {
        map_layer_ = MapLayer::ToT;
        dirty_texture_ = true;
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("Least Charge (ToT>0)", &layer_int, 1)) {
        map_layer_ = MapLayer::LeastCharge;
        dirty_texture_ = true;
    }
    draw_help_tooltip("7th/8th Analysis Diagnostic: minimum injected charge at which each pixel first produces ToT > 0.");
    ImGui::SameLine();
    if (ImGui::RadioButton("Dead Pixels (ToT=0)", &layer_int, 2)) {
        map_layer_ = MapLayer::DeadPixels;
        dirty_texture_ = true;
    }
    draw_help_tooltip("Highlights permanently dead pixels (ToT = 0 across all injected charges) in bright crimson.");

    // ---- Interactive Map Toolbar Row ----
    auto tool_btn = [&](const char* label, MapTool tool, const char* tip) {
        bool active = (map_tool_ == tool);
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.42f, 0.78f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        if (ImGui::SmallButton(label)) {
            map_tool_ = tool;
        }
        if (active) {
            ImGui::PopStyleColor(2);
        }
        draw_help_tooltip(tip);
    };

    tool_btn("Draw Region", MapTool::DrawRegion, "Left-drag on the chip map to draw a new color-coded Region of Interest.");
    ImGui::SameLine();
    tool_btn("Pick Pixel", MapTool::PickPixel, "Left-click any pixel on the chip map to pin it to the Pixel Inspector.");
    ImGui::SameLine();
    tool_btn("Pan & Zoom", MapTool::PanZoom, "Left-drag (or Right-drag in any mode) to pan; scroll wheel zooms at cursor.");

    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();

    ImGui::SetNextItemWidth(92.0f);
    if (ImGui::BeginCombo("##Colormap", colormap_name(colormap_))) {
        for (int i = 0; i < static_cast<int>(ColormapId::COUNT); ++i) {
            ColormapId cid = static_cast<ColormapId>(i);
            bool sel = (cid == colormap_);
            if (ImGui::Selectable(colormap_name(cid), sel)) {
                colormap_ = cid;
                dirty_texture_ = true;
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    ImGui::SameLine();
    if (ImGui::SmallButton(swap_axes_ ? "Axes: Col/Row" : "Axes: Row/Col")) {
        swap_axes_ = !swap_axes_;
        reset_map_view();
        dirty_texture_ = true;
    }
    draw_help_tooltip("Toggle chip map orientation. Default: X = Row [0..383], Y = Col [0..399] (matching 8th Analysis).");

    if (map_layer_ == MapLayer::ToT) {
        ImGui::SameLine();
        if (ImGui::SmallButton(fixed_scale_ ? "Scale: 0-15 BC" : "Scale: Auto")) {
            fixed_scale_ = !fixed_scale_;
            dirty_texture_ = true;
        }
    }

    ImGui::SameLine();
    if (ImGui::SmallButton("Reset View")) {
        reset_map_view();
    }

    // ---- Interactive GPU 2D Chip Canvas ----
    // Reserve space at bottom for Hover Readout Strip (~28px) + KPI Cards (~58px)
    const float bottom_reserved = 96.0f;
    ImVec2 avail = ImGui::GetContentRegionAvail();
    float canvas_total_w = (std::max)(220.0f, avail.x);
    float canvas_total_h = (std::max)(220.0f, avail.y - bottom_reserved);

    // Axis & Colorbar margins
    const float margin_left   = 56.0f;
    const float margin_bottom = 40.0f;
    const float margin_top    = 10.0f;
    const float margin_right  = 74.0f; // Colorbar + labels

    float plot_avail_w = (std::max)(100.0f, canvas_total_w - margin_left - margin_right);
    float plot_avail_h = (std::max)(100.0f, canvas_total_h - margin_top - margin_bottom);

    const double dim_x = swap_axes_ ? static_cast<double>(n_cols) : static_cast<double>(n_rows);
    const double dim_y = swap_axes_ ? static_cast<double>(n_rows) : static_cast<double>(n_cols);

    // Preserve aspect ratio cleanly while maximizing chip size
    double aspect = (view_x1_ - view_x0_) / (std::max)(1e-6, (view_y1_ - view_y0_));
    float plot_w = plot_avail_w;
    float plot_h = static_cast<float>(plot_w / aspect);
    if (plot_h > plot_avail_h) {
        plot_h = plot_avail_h;
        plot_w = static_cast<float>(plot_h * aspect);
    }

    ImVec2 block_origin = ImGui::GetCursorScreenPos();
    float pad_x = (plot_avail_w - plot_w) * 0.5f;
    float pad_y = (plot_avail_h - plot_h) * 0.5f;
    ImVec2 p0(block_origin.x + margin_left + pad_x, block_origin.y + margin_top + pad_y);
    ImVec2 p1(p0.x + plot_w, p0.y + plot_h);

    ImDrawList* dl = ImGui::GetWindowDrawList();

    // Reserve full canvas area with an invisible button for clean mouse capture
    ImGui::SetCursorScreenPos(p0);
    ImGui::InvisibleButton("##ChipMapCanvas", ImVec2(plot_w, plot_h),
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    const bool is_hovered = ImGui::IsItemHovered();
    const bool is_active  = ImGui::IsItemActive();
    const ImGuiIO& io = ImGui::GetIO();

    auto data_to_screen = [&](double dx, double dy) -> ImVec2 {
        double fx = (dx - view_x0_) / (view_x1_ - view_x0_);
        double fy = (view_y1_ - dy) / (view_y1_ - view_y0_);
        return ImVec2(p0.x + static_cast<float>(fx) * plot_w,
                      p0.y + static_cast<float>(fy) * plot_h);
    };

    auto screen_to_data = [&](ImVec2 sp, double& dx, double& dy) {
        double fx = (sp.x - p0.x) / plot_w;
        double fy = (sp.y - p0.y) / plot_h;
        dx = view_x0_ + fx * (view_x1_ - view_x0_);
        dy = view_y1_ - fy * (view_y1_ - view_y0_);
    };

    auto clamp_view = [&]() {
        double w = view_x1_ - view_x0_;
        double h = view_y1_ - view_y0_;
        if (w > dim_x) w = dim_x;
        if (h > dim_y) h = dim_y;
        if (w < 8.0) w = 8.0;
        if (h < 8.0) h = 8.0;
        if (view_x0_ < 0.0) { view_x0_ = 0.0; view_x1_ = w; }
        if (view_x1_ > dim_x) { view_x1_ = dim_x; view_x0_ = dim_x - w; }
        if (view_y0_ < 0.0) { view_y0_ = 0.0; view_y1_ = h; }
        if (view_y1_ > dim_y) { view_y1_ = dim_y; view_y0_ = dim_y - h; }
    };

    // Mouse hover coordinates
    hover_valid_ = false;
    if (is_hovered || is_dragging_box_ || is_panning_) {
        double dx = 0.0, dy = 0.0;
        screen_to_data(io.MousePos, dx, dy);
        int col = swap_axes_ ? static_cast<int>(std::floor(dx)) : static_cast<int>(std::floor(dy));
        int row = swap_axes_ ? static_cast<int>(std::floor(dy)) : static_cast<int>(std::floor(dx));
        if (col >= 0 && col < n_cols && row >= 0 && row < n_rows) {
            hover_valid_ = true;
            hover_col_ = col;
            hover_row_ = row;
        }
    }

    // Scroll-wheel cursor-anchored zoom
    if (is_hovered && std::fabs(io.MouseWheel) > 1e-4f) {
        double mx = 0.0, my = 0.0;
        screen_to_data(io.MousePos, mx, my);
        double factor = (io.MouseWheel > 0.0f) ? 0.80 : 1.25;
        double cur_w = view_x1_ - view_x0_;
        double cur_h = view_y1_ - view_y0_;
        double new_w = std::clamp(cur_w * factor, 8.0, dim_x);
        double new_h = std::clamp(cur_h * factor, 8.0, dim_y);
        double fx = (mx - view_x0_) / cur_w;
        double fy = (my - view_y0_) / cur_h;
        view_x0_ = mx - fx * new_w;
        view_x1_ = view_x0_ + new_w;
        view_y0_ = my - fy * new_h;
        view_y1_ = view_y0_ + new_h;
        clamp_view();
    }

    // Double-click resets zoom/pan
    if (is_hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && map_tool_ != MapTool::PickPixel) {
        reset_map_view();
    }

    // Right-drag OR Left-drag in PanZoom mode => Pan
    bool start_pan = (is_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) ||
                     (is_hovered && map_tool_ == MapTool::PanZoom && ImGui::IsMouseClicked(ImGuiMouseButton_Left));
    if (start_pan) {
        is_panning_ = true;
        pan_last_mouse_ = io.MousePos;
    }
    if (is_panning_) {
        bool still_down = ImGui::IsMouseDown(ImGuiMouseButton_Right) ||
                          (map_tool_ == MapTool::PanZoom && ImGui::IsMouseDown(ImGuiMouseButton_Left));
        if (still_down) {
            ImVec2 delta(io.MousePos.x - pan_last_mouse_.x, io.MousePos.y - pan_last_mouse_.y);
            pan_last_mouse_ = io.MousePos;
            double ddx = -static_cast<double>(delta.x) / plot_w * (view_x1_ - view_x0_);
            double ddy =  static_cast<double>(delta.y) / plot_h * (view_y1_ - view_y0_);
            view_x0_ += ddx; view_x1_ += ddx;
            view_y0_ += ddy; view_y1_ += ddy;
            clamp_view();
        } else {
            is_panning_ = false;
        }
    }

    // Left-drag in DrawRegion mode => Draw new rectangular ROI
    if (map_tool_ == MapTool::DrawRegion && !is_panning_) {
        if (is_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && hover_valid_) {
            is_dragging_box_ = true;
            drag_start_col_ = drag_curr_col_ = hover_col_;
            drag_start_row_ = drag_curr_row_ = hover_row_;
        }
        if (is_dragging_box_) {
            double dx = 0.0, dy = 0.0;
            screen_to_data(io.MousePos, dx, dy);
            int c = swap_axes_ ? static_cast<int>(std::floor(dx)) : static_cast<int>(std::floor(dy));
            int r = swap_axes_ ? static_cast<int>(std::floor(dy)) : static_cast<int>(std::floor(dx));
            drag_curr_col_ = std::clamp(c, 0, n_cols - 1);
            drag_curr_row_ = std::clamp(r, 0, n_rows - 1);

            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                is_dragging_box_ = false;
                int c0 = (std::min)(drag_start_col_, drag_curr_col_);
                int c1 = (std::max)(drag_start_col_, drag_curr_col_);
                int r0 = (std::min)(drag_start_row_, drag_curr_row_);
                int r1 = (std::max)(drag_start_row_, drag_curr_row_);
                if ((c1 - c0) >= 1 || (r1 - r0) >= 1) {
                    char rname[64];
                    std::snprintf(rname, sizeof(rname), "ROI C%d-%d R%d-%d", c0, c1, r0, r1);
                    const float* col_ptr = kRegionPalette[regions_.size() % kRegionPaletteCount];
                    add_region(rname, c0, c1, r0, r1, col_ptr);
                    set_status(std::string("Added ") + rname, false);
                }
            }
        }
    }

    // Left-click in PickPixel mode => Pin pixel
    if (map_tool_ == MapTool::PickPixel && is_hovered && hover_valid_ &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        pin_pixel(hover_col_, hover_row_);
        char msg[80];
        std::snprintf(msg, sizeof(msg), "Pinned pixel (Col %d, Row %d | pixID %d)",
                      hover_col_, hover_row_, hover_col_ * n_rows + hover_row_);
        set_status(msg, false);
    }

    // ---- Draw GPU Chip Texture (Nearest-neighbor for pixel-crisp zoom!) ----
    dl->AddRectFilled(p0, p1, IM_COL32(12, 16, 24, 255));
    if (chip_tex_id_ != 0) {
        ImVec2 uv0(static_cast<float>(view_x0_ / dim_x),
                   static_cast<float>(1.0 - view_y1_ / dim_y));
        ImVec2 uv1(static_cast<float>(view_x1_ / dim_x),
                   static_cast<float>(1.0 - view_y0_ / dim_y));
        auto& pio = ImGui::GetPlatformIO();
        if (pio.DrawCallback_SetSamplerNearest) {
            dl->AddCallback(pio.DrawCallback_SetSamplerNearest, nullptr);
        }
        dl->AddImage(ImTextureRef(chip_tex_id_), p0, p1, uv0, uv1);
        if (pio.DrawCallback_SetSamplerLinear) {
            dl->AddCallback(pio.DrawCallback_SetSamplerLinear, nullptr);
        }
    }

    // ---- Clipped Overlays: Pixel Grid (when zoomed in), Regions, Live Drag Box, Pinned Pixels, Hover Box ----
    dl->PushClipRect(p0, p1, true);

    // Subtle pixel grid when zoomed in >= 10 screen px per detector pixel
    double px_per_x = plot_w / (view_x1_ - view_x0_);
    double px_per_y = plot_h / (view_y1_ - view_y0_);
    if (px_per_x >= 10.0 && px_per_y >= 10.0) {
        ImU32 grid_col = IM_COL32(255, 255, 255, 36);
        int x_start = static_cast<int>(std::ceil(view_x0_));
        int x_end   = static_cast<int>(std::floor(view_x1_));
        for (int gx = x_start; gx <= x_end; ++gx) {
            ImVec2 a = data_to_screen(gx, view_y0_);
            ImVec2 b = data_to_screen(gx, view_y1_);
            dl->AddLine(a, b, grid_col, 1.0f);
        }
        int y_start = static_cast<int>(std::ceil(view_y0_));
        int y_end   = static_cast<int>(std::floor(view_y1_));
        for (int gy = y_start; gy <= y_end; ++gy) {
            ImVec2 a = data_to_screen(view_x0_, gy);
            ImVec2 b = data_to_screen(view_x1_, gy);
            dl->AddLine(a, b, grid_col, 1.0f);
        }
    }

    // Draw all visible Region overlays
    for (const auto& reg : regions_) {
        if (!reg.visible) continue;
        double x0 = swap_axes_ ? reg.col_min : reg.row_min;
        double x1 = swap_axes_ ? (reg.col_max + 1) : (reg.row_max + 1);
        double y0 = swap_axes_ ? reg.row_min : reg.col_min;
        double y1 = swap_axes_ ? (reg.row_max + 1) : (reg.col_max + 1);

        ImVec2 tl = data_to_screen(x0, y1);
        ImVec2 br = data_to_screen(x1, y0);
        dl->AddRectFilled(tl, br, to_imu32(reg.color, 0.14f));
        dl->AddRect(tl, br, to_imu32(reg.color, 0.95f), 0.0f, 0, 2.0f);

        // Crisp label tag inside top-left corner of box
        ImVec2 tag_pos((std::max)(p0.x + 3.0f, tl.x + 3.0f),
                       (std::max)(p0.y + 3.0f, tl.y + 3.0f));
        ImVec2 tsz = ImGui::CalcTextSize(reg.name.c_str());
        if (br.x - tl.x > 26.0f && br.y - tl.y > 16.0f) {
            dl->AddRectFilled(ImVec2(tag_pos.x - 2.0f, tag_pos.y - 1.0f),
                              ImVec2(tag_pos.x + tsz.x + 4.0f, tag_pos.y + tsz.y + 1.0f),
                              IM_COL32(10, 15, 24, 195), 3.0f);
            dl->AddText(tag_pos, to_imu32(reg.color, 1.0f), reg.name.c_str());
        }
    }

    // Live drag-to-draw region preview
    if (is_dragging_box_) {
        int c0 = (std::min)(drag_start_col_, drag_curr_col_);
        int c1 = (std::max)(drag_start_col_, drag_curr_col_);
        int r0 = (std::min)(drag_start_row_, drag_curr_row_);
        int r1 = (std::max)(drag_start_row_, drag_curr_row_);
        double x0 = swap_axes_ ? c0 : r0;
        double x1 = swap_axes_ ? (c1 + 1) : (r1 + 1);
        double y0 = swap_axes_ ? r0 : c0;
        double y1 = swap_axes_ ? (r1 + 1) : (c1 + 1);

        ImVec2 tl = data_to_screen(x0, y1);
        ImVec2 br = data_to_screen(x1, y0);
        dl->AddRectFilled(tl, br, IM_COL32(56, 189, 248, 55));
        dl->AddRect(tl, br, IM_COL32(255, 255, 255, 240), 0.0f, 0, 2.0f);

        char badge[80];
        std::snprintf(badge, sizeof(badge), "Col %d..%d | Row %d..%d (%d px)",
                      c0, c1, r0, r1, (c1 - c0 + 1) * (r1 - r0 + 1));
        ImVec2 bsz = ImGui::CalcTextSize(badge);
        ImVec2 bpos(tl.x + 4.0f, (std::max)(p0.y + 4.0f, tl.y - bsz.y - 6.0f));
        dl->AddRectFilled(ImVec2(bpos.x - 3.0f, bpos.y - 2.0f),
                          ImVec2(bpos.x + bsz.x + 4.0f, bpos.y + bsz.y + 2.0f),
                          IM_COL32(10, 16, 28, 225), 3.0f);
        dl->AddText(bpos, IM_COL32(255, 255, 255, 255), badge);
    }

    // Draw Pinned Pixels crosshairs + badges
    for (const auto& pin : pinned_pixels_) {
        double cx = swap_axes_ ? (pin.col + 0.5) : (pin.row + 0.5);
        double cy = swap_axes_ ? (pin.row + 0.5) : (pin.col + 0.5);
        ImVec2 sp = data_to_screen(cx, cy);
        ImU32 pcol = to_imu32(pin.color, 1.0f);
        dl->AddLine(ImVec2(sp.x - 10.0f, sp.y), ImVec2(sp.x + 10.0f, sp.y), IM_COL32(0, 0, 0, 220), 3.0f);
        dl->AddLine(ImVec2(sp.x, sp.y - 10.0f), ImVec2(sp.x, sp.y + 10.0f), IM_COL32(0, 0, 0, 220), 3.0f);
        dl->AddLine(ImVec2(sp.x - 9.0f, sp.y), ImVec2(sp.x + 9.0f, sp.y), pcol, 1.8f);
        dl->AddLine(ImVec2(sp.x, sp.y - 9.0f), ImVec2(sp.x, sp.y + 9.0f), pcol, 1.8f);
        dl->AddCircle(sp, 5.5f, pcol, 16, 1.8f);

        char tag[32];
        std::snprintf(tag, sizeof(tag), "(%d,%d)", pin.col, pin.row);
        ImVec2 tsz = ImGui::CalcTextSize(tag);
        ImVec2 tp(sp.x + 8.0f, sp.y - tsz.y * 0.5f);
        dl->AddRectFilled(ImVec2(tp.x - 2.0f, tp.y - 1.0f),
                          ImVec2(tp.x + tsz.x + 3.0f, tp.y + tsz.y + 1.0f),
                          IM_COL32(10, 15, 24, 210), 3.0f);
        dl->AddText(tp, pcol, tag);
    }

    // Hover pixel highlight cursor
    if (hover_valid_ && !is_dragging_box_ && !is_panning_) {
        double hx0 = swap_axes_ ? hover_col_ : hover_row_;
        double hy0 = swap_axes_ ? hover_row_ : hover_col_;
        ImVec2 htl = data_to_screen(hx0, hy0 + 1.0);
        ImVec2 hbr = data_to_screen(hx0 + 1.0, hy0);
        if (hbr.x - htl.x < 4.0f) {
            float midx = 0.5f * (htl.x + hbr.x);
            float midy = 0.5f * (htl.y + hbr.y);
            dl->AddCircle(ImVec2(midx, midy), 4.0f, IM_COL32(255, 255, 255, 220), 12, 1.5f);
        } else {
            dl->AddRect(htl, hbr, IM_COL32(255, 255, 255, 235), 0.0f, 0, 1.5f);
        }
    }

    dl->PopClipRect();

    // Crisp border around map canvas
    ImU32 border_col = dark_mode_ ? IM_COL32(90, 115, 148, 220) : IM_COL32(100, 118, 140, 220);
    ImU32 text_col   = dark_mode_ ? IM_COL32(203, 213, 225, 255) : IM_COL32(30, 41, 59, 255);
    dl->AddRect(p0, p1, border_col, 0.0f, 0, 1.2f);

    // ---- X & Y Axis Ticks & Labels ----
    const int n_ticks = 5;
    for (int i = 0; i <= n_ticks; ++i) {
        double t = static_cast<double>(i) / n_ticks;
        // X tick
        double xv = view_x0_ + t * (view_x1_ - view_x0_);
        float sx = p0.x + static_cast<float>(t) * plot_w;
        dl->AddLine(ImVec2(sx, p1.y), ImVec2(sx, p1.y + 5.0f), border_col, 1.0f);
        char lbl[24];
        std::snprintf(lbl, sizeof(lbl), "%.0f", xv);
        ImVec2 sz = ImGui::CalcTextSize(lbl);
        dl->AddText(ImVec2(sx - sz.x * 0.5f, p1.y + 6.0f), text_col, lbl);

        // Y tick
        double yv = view_y0_ + t * (view_y1_ - view_y0_);
        float sy = p1.y - static_cast<float>(t) * plot_h;
        dl->AddLine(ImVec2(p0.x - 5.0f, sy), ImVec2(p0.x, sy), border_col, 1.0f);
        std::snprintf(lbl, sizeof(lbl), "%.0f", yv);
        sz = ImGui::CalcTextSize(lbl);
        dl->AddText(ImVec2(p0.x - sz.x - 8.0f, sy - sz.y * 0.5f), text_col, lbl);
    }

    const char* x_axis_lbl = swap_axes_ ? "Column Index [0..399]" : "Row Index [0..383]";
    const char* y_axis_lbl = swap_axes_ ? "Row" : "Col";
    ImVec2 xsz = ImGui::CalcTextSize(x_axis_lbl);
    dl->AddText(ImVec2(p0.x + (plot_w - xsz.x) * 0.5f, p1.y + 22.0f), text_col, x_axis_lbl);
    dl->AddText(ImVec2(block_origin.x + 4.0f, p0.y + 2.0f), text_col, y_axis_lbl);

    // ---- Vertical Colorbar on Right of Map ----
    float cb_x0 = p1.x + 12.0f;
    float cb_x1 = cb_x0 + 16.0f;
    if (map_layer_ != MapLayer::DeadPixels) {
        const ColormapLUT& lut = get_colormap_lut(colormap_);
        const int segs = 64;
        for (int s = 0; s < segs; ++s) {
            float t0 = static_cast<float>(s) / segs;
            float t1 = static_cast<float>(s + 1) / segs;
            int idx0 = std::clamp(static_cast<int>(t0 * 255.0f), 0, 255);
            int idx1 = std::clamp(static_cast<int>(t1 * 255.0f), 0, 255);
            ImU32 c_bot = lut.rgba[idx0];
            ImU32 c_top = lut.rgba[idx1];
            float y_bot = p1.y - t0 * plot_h;
            float y_top = p1.y - t1 * plot_h;
            dl->AddRectFilledMultiColor(ImVec2(cb_x0, y_top), ImVec2(cb_x1, y_bot),
                                        c_top, c_top, c_bot, c_bot);
        }
        dl->AddRect(ImVec2(cb_x0, p0.y), ImVec2(cb_x1, p1.y), border_col, 0.0f, 0, 1.0f);

        char lb_max[24], lb_mid[24], lb_min[24];
        if (map_layer_ == MapLayer::ToT) {
            std::snprintf(lb_max, sizeof(lb_max), "%.1f", tex_vmax_);
            std::snprintf(lb_mid, sizeof(lb_mid), "%.1f", 0.5f * (tex_vmin_ + tex_vmax_));
            std::snprintf(lb_min, sizeof(lb_min), "%.1f", tex_vmin_);
            dl->AddText(ImVec2(cb_x0 - 2.0f, p0.y - 16.0f), text_col, "ToT");
        } else {
            std::snprintf(lb_max, sizeof(lb_max), "%s", format_charge_short(tex_vmax_).c_str());
            std::snprintf(lb_mid, sizeof(lb_mid), "%s", format_charge_short(0.5f * (tex_vmin_ + tex_vmax_)).c_str());
            std::snprintf(lb_min, sizeof(lb_min), "%s", format_charge_short(tex_vmin_).c_str());
            dl->AddText(ImVec2(cb_x0 - 4.0f, p0.y - 16.0f), text_col, "Q_min");
        }
        dl->AddText(ImVec2(cb_x1 + 4.0f, p0.y - 2.0f), text_col, lb_max);
        dl->AddText(ImVec2(cb_x1 + 4.0f, 0.5f * (p0.y + p1.y) - 7.0f), text_col, lb_mid);
        dl->AddText(ImVec2(cb_x1 + 4.0f, p1.y - 13.0f), text_col, lb_min);
    } else {
        // Legend for Dead Pixels layer
        dl->AddRectFilled(ImVec2(cb_x0, p0.y + 4.0f), ImVec2(cb_x1, p0.y + 18.0f), IM_COL32(244, 48, 86, 255));
        dl->AddText(ImVec2(cb_x1 + 4.0f, p0.y + 3.0f), text_col, "Dead");
        ImU32 alive_c = dark_mode_ ? IM_COL32(30, 44, 64, 255) : IM_COL32(218, 227, 238, 255);
        dl->AddRectFilled(ImVec2(cb_x0, p0.y + 26.0f), ImVec2(cb_x1, p0.y + 40.0f), alive_c);
        dl->AddRect(ImVec2(cb_x0, p0.y + 26.0f), ImVec2(cb_x1, p0.y + 40.0f), border_col);
        dl->AddText(ImVec2(cb_x1 + 4.0f, p0.y + 25.0f), text_col, "Alive");
    }

    // Advance cursor below canvas block
    ImGui::SetCursorScreenPos(ImVec2(block_origin.x, block_origin.y + canvas_total_h + 2.0f));

    // ---- 60 FPS Live Hover Readout Strip ----
    ImGui::BeginChild("##HoverStrip", ImVec2(0.0f, 26.0f), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (hover_valid_) {
        int pid = hover_col_ * n_rows + hover_row_;
        float tot = dataset_.pixel_tot(hover_col_, hover_row_, charge_idx_, data_mode_);
        float lq  = dataset_.pixel_least_charge(hover_col_, hover_row_);
        bool dead = dataset_.pixel_is_dead(hover_col_, hover_row_);

        const char* status_str = dead ? "DEAD (ToT=0 all Q)"
                                      : (!is_finite_f(tot) ? "Omitted (Raw Plateau)"
                                                           : (tot > 0.0f ? "Active" : "Unhit (ToT=0)"));
        ImVec4 st_col = dead ? ImVec4(1.0f, 0.35f, 0.42f, 1.0f)
                             : (is_finite_f(tot) && tot > 0.0f ? ImVec4(0.30f, 0.88f, 0.56f, 1.0f)
                                                               : ImVec4(0.96f, 0.76f, 0.25f, 1.0f));

        char tot_s[32], lq_s[32];
        if (is_finite_f(tot)) std::snprintf(tot_s, sizeof(tot_s), "%.3f BC", tot);
        else std::snprintf(tot_s, sizeof(tot_s), "NaN");
        if (is_finite_f(lq) && lq > 0.0f) std::snprintf(lq_s, sizeof(lq_s), "%s", format_charge(lq).c_str());
        else std::snprintf(lq_s, sizeof(lq_s), "Never");

        ImGui::Text("Col: %3d | Row: %3d | pixID: %6d | ToT: %s | Turn-on Q: %s | ",
                    hover_col_, hover_row_, pid, tot_s, lq_s);
        ImGui::SameLine(0.0f, 0.0f);
        ImGui::TextColored(st_col, "%s", status_str);
    } else {
        ImGui::TextDisabled("Hover chip map for 60 FPS pixel telemetry | Scroll: Zoom | Right-Drag: Pan | Double-Click: Reset");
    }
    ImGui::EndChild();

    // ---- KPI Summary Cards Row ----
    const auto& cs = cached_chip_summary_.summary;
    ImGui::BeginChild("##KpiRow", ImVec2(0.0f, 58.0f), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (ImGui::BeginTable("##KpiTbl", 6, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame)) {
        auto kpi_card = [&](const char* title, const std::string& val, const ImVec4& vcol) {
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", title);
            ImGui::TextColored(vcol, "%s", val.c_str());
        };
        ImVec4 c_blue  = dark_mode_ ? ImVec4(0.32f, 0.78f, 1.0f, 1.0f) : ImVec4(0.00f, 0.36f, 0.70f, 1.0f);
        ImVec4 c_green = dark_mode_ ? ImVec4(0.30f, 0.88f, 0.56f, 1.0f) : ImVec4(0.05f, 0.55f, 0.28f, 1.0f);
        ImVec4 c_amber = dark_mode_ ? ImVec4(0.98f, 0.76f, 0.24f, 1.0f) : ImVec4(0.75f, 0.45f, 0.00f, 1.0f);
        ImVec4 c_red   = dark_mode_ ? ImVec4(0.98f, 0.42f, 0.48f, 1.0f) : ImVec4(0.78f, 0.12f, 0.22f, 1.0f);

        char b1[32], b2[32], b3[32], b4[48], b5[32], b6[32];
        if (cs.has_value) {
            std::snprintf(b1, sizeof(b1), "%.3f BC", cs.mean);
            std::snprintf(b2, sizeof(b2), "%.3f BC", cs.std_dev);
            std::snprintf(b3, sizeof(b3), "%.3f BC", cs.median);
        } else {
            std::snprintf(b1, sizeof(b1), "--");
            std::snprintf(b2, sizeof(b2), "--");
            std::snprintf(b3, sizeof(b3), "--");
        }
        std::snprintf(b4, sizeof(b4), "%d (%.1f%%)", cs.active_count, cs.hit_eff_pct);
        std::snprintf(b5, sizeof(b5), "%d (%.2f%%)", info.total_dead_pixels,
                      info.total_pixels > 0 ? (100.0 * info.total_dead_pixels / info.total_pixels) : 0.0);
        std::snprintf(b6, sizeof(b6), "%.2f ms", cached_reg_bundle_.compute_ms);

        kpi_card("Chip Mean", b1, c_blue);
        kpi_card("Spread (Std)", b2, c_blue);
        kpi_card("Median", b3, c_blue);
        kpi_card("Active / Hit Eff", b4, c_green);
        kpi_card("Dead (All Q)", b5, c_red);
        kpi_card("C++ Compute", b6, c_amber);
        ImGui::EndTable();
    }
    ImGui::EndChild();

    ImGui::EndChild();
}

void MasterboardApp::render_right_workbench(float panel_width, float panel_height) {
    ImGui::BeginChild("##RightWorkbench", ImVec2(panel_width, panel_height), ImGuiChildFlags_Borders);

    if (!dataset_.is_loaded()) {
        ImGui::TextDisabled("Load a calibration .root or .itkbin dataset to begin empirical analysis.");
        ImGui::EndChild();
        return;
    }

    if (ImGui::BeginTabBar("##WorkbenchTabs", ImGuiTabBarFlags_None)) {
        if (ImGui::BeginTabItem("Regions & Compare")) {
            render_tab_regions_compare();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Pixel Inspector")) {
            render_tab_pixel_inspector();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Profiles & 7th/8th Diagnostics")) {
            render_tab_profiles_diagnostics();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Export & CERN ROOT")) {
            render_tab_export_root();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }

    ImGui::EndChild();
}

void MasterboardApp::render_tab_regions_compare() {
    const auto& info = dataset_.info();
    const int max_c = info.n_cols - 1;
    const int max_r = info.n_rows - 1;

    // ---- Presets Bar ----
    ImGui::TextDisabled("Presets:");
    ImGui::SameLine();
    if (ImGui::SmallButton("+ Whole Chip")) {
        apply_preset_whole_chip();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("+ Cols 0-249 & 250-399")) {
        apply_preset_split_cols();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("+ 4 Irrad. Row Zones")) {
        apply_preset_irrad_rows();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Clear All")) {
        regions_.clear();
        mark_regions_dirty();
    }

    // ---- Manual Add Region Form ----
    ImGui::SetNextItemWidth(118.0f);
    ImGui::InputText("##NewRegName", new_reg_name_, sizeof(new_reg_name_));
    ImGui::SameLine();
    ImGui::TextUnformatted("C:");
    ImGui::SameLine(0.0f, 3.0f);
    ImGui::SetNextItemWidth(52.0f);
    ImGui::InputInt("##NewC0", &new_col_min_, 0, 0);
    ImGui::SameLine(0.0f, 2.0f);
    ImGui::TextUnformatted("-");
    ImGui::SameLine(0.0f, 2.0f);
    ImGui::SetNextItemWidth(52.0f);
    ImGui::InputInt("##NewC1", &new_col_max_, 0, 0);
    ImGui::SameLine();
    ImGui::TextUnformatted("R:");
    ImGui::SameLine(0.0f, 3.0f);
    ImGui::SetNextItemWidth(52.0f);
    ImGui::InputInt("##NewR0", &new_row_min_, 0, 0);
    ImGui::SameLine(0.0f, 2.0f);
    ImGui::TextUnformatted("-");
    ImGui::SameLine(0.0f, 2.0f);
    ImGui::SetNextItemWidth(52.0f);
    ImGui::InputInt("##NewR1", &new_row_max_, 0, 0);
    ImGui::SameLine();
    ImGui::ColorEdit4("##NewRegCol", new_reg_color_, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel);
    ImGui::SameLine();
    if (ImGui::Button("+ Add Region")) {
        add_region(new_reg_name_, new_col_min_, new_col_max_, new_row_min_, new_row_max_, new_reg_color_);
    }

    // ---- Active Regions Editable Table ----
    if (!regions_.empty()) {
        float list_h = (std::min)(135.0f, 28.0f + regions_.size() * 27.0f);
        if (ImGui::BeginTable("##ActiveRegionsTbl", 7,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, list_h))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Vis",    ImGuiTableColumnFlags_WidthFixed, 28.0f);
            ImGui::TableSetupColumn("Col",    ImGuiTableColumnFlags_WidthFixed, 26.0f);
            ImGui::TableSetupColumn("Region", ImGuiTableColumnFlags_WidthStretch, 1.3f);
            ImGui::TableSetupColumn("Col Min..Max", ImGuiTableColumnFlags_WidthFixed, 118.0f);
            ImGui::TableSetupColumn("Row Min..Max", ImGuiTableColumnFlags_WidthFixed, 118.0f);
            ImGui::TableSetupColumn("Pixels", ImGuiTableColumnFlags_WidthFixed, 64.0f);
            ImGui::TableSetupColumn("Del",    ImGuiTableColumnFlags_WidthFixed, 30.0f);
            ImGui::TableHeadersRow();

            int delete_idx = -1;
            for (int i = 0; i < static_cast<int>(regions_.size()); ++i) {
                auto& reg = regions_[i];
                ImGui::PushID(reg.id);
                ImGui::TableNextRow();

                ImGui::TableNextColumn();
                if (ImGui::Checkbox("##vis", &reg.visible)) {
                    mark_regions_dirty();
                }

                ImGui::TableNextColumn();
                ImGui::ColorEdit4("##clr", reg.color, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel);

                ImGui::TableNextColumn();
                char name_buf[64];
                std::snprintf(name_buf, sizeof(name_buf), "%s", reg.name.c_str());
                ImGui::SetNextItemWidth(-1.0f);
                if (ImGui::InputText("##rn", name_buf, sizeof(name_buf))) {
                    reg.name = name_buf;
                    mark_regions_dirty();
                }

                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(52.0f);
                bool c_changed = ImGui::DragInt("##c0", &reg.col_min, 1.0f, 0, max_c);
                ImGui::SameLine(0.0f, 3.0f);
                ImGui::SetNextItemWidth(52.0f);
                c_changed |= ImGui::DragInt("##c1", &reg.col_max, 1.0f, 0, max_c);
                if (c_changed) {
                    if (reg.col_min > reg.col_max) std::swap(reg.col_min, reg.col_max);
                    mark_regions_dirty();
                }

                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(52.0f);
                bool r_changed = ImGui::DragInt("##r0", &reg.row_min, 1.0f, 0, max_r);
                ImGui::SameLine(0.0f, 3.0f);
                ImGui::SetNextItemWidth(52.0f);
                r_changed |= ImGui::DragInt("##r1", &reg.row_max, 1.0f, 0, max_r);
                if (r_changed) {
                    if (reg.row_min > reg.row_max) std::swap(reg.row_min, reg.row_max);
                    mark_regions_dirty();
                }

                ImGui::TableNextColumn();
                int npx = (reg.col_max - reg.col_min + 1) * (reg.row_max - reg.row_min + 1);
                ImGui::Text("%d", npx);

                ImGui::TableNextColumn();
                if (ImGui::SmallButton("X")) {
                    delete_idx = i;
                }

                ImGui::PopID();
            }

            if (delete_idx >= 0) {
                regions_.erase(regions_.begin() + delete_idx);
                mark_regions_dirty();
            }
            ImGui::EndTable();
        }
    } else {
        ImGui::TextDisabled("No regions defined. Drag a rectangle on the 2D chip map or click a preset above!");
    }

    // ---- Specific Charges Selector Chips ----
    ImGui::Spacing();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Specific Charges:");
    ImGui::SameLine();

    const double preset_qs[] = {1500.0, 3000.0, 6000.0, 9000.0, 15000.0, 30000.0};
    for (double pq : preset_qs) {
        int qidx = find_nearest_charge_idx(pq);
        auto it = std::find(selected_charges_.begin(), selected_charges_.end(), qidx);
        bool selected = (it != selected_charges_.end());
        if (selected) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.42f, 0.78f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        std::string lbl = format_charge_short(info.charges[qidx]) + "##sc" + std::to_string(qidx);
        if (ImGui::SmallButton(lbl.c_str())) {
            if (selected) {
                selected_charges_.erase(it);
            } else {
                selected_charges_.push_back(qidx);
                std::sort(selected_charges_.begin(), selected_charges_.end());
            }
            mark_charge_dirty();
        }
        if (selected) ImGui::PopStyleColor(2);
        ImGui::SameLine();
    }

    // Pin current scrubber charge if not already in selected_charges_
    if (std::find(selected_charges_.begin(), selected_charges_.end(), charge_idx_) == selected_charges_.end()) {
        std::string pin_lbl = "+ Pin " + format_charge_short(info.charges[charge_idx_]);
        if (ImGui::SmallButton(pin_lbl.c_str())) {
            selected_charges_.push_back(charge_idx_);
            std::sort(selected_charges_.begin(), selected_charges_.end());
            mark_charge_dirty();
        }
        ImGui::SameLine();
    }
    ImGui::NewLine();

    // ---- ImPlot 1: Mean ToT vs Injected Charge (STRICTLY EMPIRICAL — NO FITS!) ----
    ImGui::Checkbox("Show +/-1 sigma band", &show_sigma_band_);
    ImGui::SameLine();
    ImGui::TextDisabled("(Empirical data only — no fit functions)");

    if (ImPlot::BeginPlot("Mean ToT vs Injected Charge (Empirical)", ImVec2(-1.0f, 230.0f))) {
        ImPlot::SetupAxes("Injected Charge [e-]", "Mean ToT [BC]");
        ImPlot::SetupLegend(ImPlotLocation_NorthWest, ImPlotLegendFlags_None);

        // Vertical current charge marker
        double cur_q = info.charges[charge_idx_];
        ImPlotSpec vspec;
        vspec.LineColor = ImVec4(0.98f, 0.78f, 0.22f, 0.85f);
        vspec.LineWeight = 1.6f;
        vspec.Flags = ImPlotItemFlags_NoLegend;
        ImPlot::PlotInfLines("##CurrentQ", &cur_q, 1, vspec);
        ImPlot::TagX(cur_q, ImVec4(0.98f, 0.78f, 0.22f, 1.0f), "%s", format_charge_short(cur_q).c_str());

        for (const auto& rr : cached_reg_bundle_.regions) {
            const int n = static_cast<int>(rr.full_curve.size());
            if (n <= 0) continue;
            std::vector<double> xs(n), ys(n), y_lo(n), y_hi(n);
            for (int i = 0; i < n; ++i) {
                xs[i] = rr.full_curve[i].charge;
                if (rr.full_curve[i].has_value) {
                    ys[i]   = rr.full_curve[i].mean;
                    y_lo[i] = rr.full_curve[i].mean - rr.full_curve[i].std_dev;
                    y_hi[i] = rr.full_curve[i].mean + rr.full_curve[i].std_dev;
                } else {
                    double nan_v = std::numeric_limits<double>::quiet_NaN();
                    ys[i] = y_lo[i] = y_hi[i] = nan_v;
                }
            }
            ImVec4 col = to_imvec4(rr.region.color, 1.0f);
            if (show_sigma_band_) {
                ImPlotSpec sspec;
                sspec.FillColor = col;
                sspec.FillAlpha = 0.16f;
                sspec.Flags = ImPlotItemFlags_NoLegend;
                std::string sid = rr.region.name + "##band" + std::to_string(rr.region.id);
                ImPlot::PlotShaded(sid.c_str(), xs.data(), y_lo.data(), y_hi.data(), n, sspec);
            }
            ImPlotSpec lspec;
            lspec.LineColor = col;
            lspec.LineWeight = 2.0f;
            lspec.Marker = ImPlotMarker_Circle;
            lspec.MarkerSize = 3.2f;
            lspec.Flags = ImPlotLineFlags_SkipNaN;
            std::string lid = rr.region.name + "##reg" + std::to_string(rr.region.id);
            ImPlot::PlotLine(lid.c_str(), xs.data(), ys.data(), n, lspec);
        }

        ImPlot::EndPlot();
    }

    // ---- ImPlot 2: Overlaid 0.1-BC ToT Distribution at Current Charge ----
    ImGui::Checkbox("Probability Density (per 0.1 BC)", &hist_as_density_);
    ImGui::SameLine();
    ImGui::TextDisabled("Current Q: %s", format_charge(info.charges[charge_idx_]).c_str());

    // Find index of charge_idx_ inside cached_reg_bundle_.charge_indices
    int cur_slot = -1;
    for (int k = 0; k < static_cast<int>(cached_reg_bundle_.charge_indices.size()); ++k) {
        if (cached_reg_bundle_.charge_indices[k] == charge_idx_) {
            cur_slot = k;
            break;
        }
    }

    if (ImPlot::BeginPlot("ToT Distribution @ Current Charge (0.1 BC Bins)", ImVec2(-1.0f, 195.0f))) {
        ImPlot::SetupAxes("ToT [BC]", hist_as_density_ ? "Density" : "Pixel Count");
        ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, 16.0, ImPlotCond_Once);
        ImPlot::SetupLegend(ImPlotLocation_NorthEast, ImPlotLegendFlags_None);

        const auto& xs = hist_bin_edges();
        if (cur_slot >= 0) {
            for (const auto& rr : cached_reg_bundle_.regions) {
                if (cur_slot >= static_cast<int>(rr.at_charges.size())) continue;
                const auto& dcs = rr.at_charges[cur_slot];
                ImVec4 col = to_imvec4(rr.region.color, 1.0f);
                ImPlotSpec hspec;
                hspec.LineColor = col;
                hspec.LineWeight = 1.8f;
                hspec.FillColor = col;
                hspec.FillAlpha = 0.22f;
                hspec.Flags = ImPlotStairsFlags_Shaded;
                std::string hid = rr.region.name + "##hist" + std::to_string(rr.region.id);
                if (hist_as_density_ && static_cast<int>(dcs.hist_density.size()) == HIST_BINS) {
                    ImPlot::PlotStairs(hid.c_str(), xs.data(), dcs.hist_density.data(), HIST_BINS, hspec);
                } else if (static_cast<int>(dcs.hist_counts.size()) == HIST_BINS) {
                    std::vector<double> cnts(HIST_BINS);
                    for (int b = 0; b < HIST_BINS; ++b) cnts[b] = static_cast<double>(dcs.hist_counts[b]);
                    ImPlot::PlotStairs(hid.c_str(), xs.data(), cnts.data(), HIST_BINS, hspec);
                }
            }
        }
        ImPlot::EndPlot();
    }

    // ---- ImPlot 3: Empirical Pairwise Delta <ToT> Curve (2+ visible regions) ----
    if (cached_reg_bundle_.regions.size() >= 2) {
        const auto& regs = cached_reg_bundle_.regions;
        int nr = static_cast<int>(regs.size());
        diff_reg_a_ = std::clamp(diff_reg_a_, 0, nr - 1);
        diff_reg_b_ = std::clamp(diff_reg_b_, 0, nr - 1);
        if (diff_reg_a_ == diff_reg_b_ && nr >= 2) diff_reg_b_ = (diff_reg_a_ + 1) % nr;

        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Delta Curve:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(145.0f);
        if (ImGui::BeginCombo("##DiffB", regs[diff_reg_b_].region.name.c_str())) {
            for (int i = 0; i < nr; ++i) {
                if (ImGui::Selectable(regs[i].region.name.c_str(), i == diff_reg_b_)) diff_reg_b_ = i;
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("minus");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(145.0f);
        if (ImGui::BeginCombo("##DiffA", regs[diff_reg_a_].region.name.c_str())) {
            for (int i = 0; i < nr; ++i) {
                if (ImGui::Selectable(regs[i].region.name.c_str(), i == diff_reg_a_)) diff_reg_a_ = i;
            }
            ImGui::EndCombo();
        }

        if (ImPlot::BeginPlot("Empirical Delta <ToT> = Mean(B) - Mean(A) [No Fit]", ImVec2(-1.0f, 175.0f))) {
            ImPlot::SetupAxes("Injected Charge [e-]", "Delta <ToT> [BC]");

            double zero_y = 0.0;
            ImPlotSpec zspec;
            zspec.LineColor = ImVec4(0.6f, 0.65f, 0.72f, 0.65f);
            zspec.LineWeight = 1.2f;
            zspec.Flags = ImPlotInfLinesFlags_Horizontal | ImPlotItemFlags_NoLegend;
            ImPlot::PlotInfLines("##ZeroRef", &zero_y, 1, zspec);

            double cur_q = info.charges[charge_idx_];
            ImPlotSpec vspec;
            vspec.LineColor = ImVec4(0.98f, 0.78f, 0.22f, 0.75f);
            vspec.LineWeight = 1.4f;
            vspec.Flags = ImPlotItemFlags_NoLegend;
            ImPlot::PlotInfLines("##CurQDiff", &cur_q, 1, vspec);

            const auto& ca = regs[diff_reg_a_].full_curve;
            const auto& cb = regs[diff_reg_b_].full_curve;
            int n = static_cast<int>((std::min)(ca.size(), cb.size()));
            std::vector<double> xs(n), ds(n);
            for (int i = 0; i < n; ++i) {
                xs[i] = ca[i].charge;
                ds[i] = (ca[i].has_value && cb[i].has_value)
                            ? (cb[i].mean - ca[i].mean)
                            : std::numeric_limits<double>::quiet_NaN();
            }
            ImPlotSpec dspec;
            dspec.LineColor = ImVec4(0.98f, 0.56f, 0.24f, 1.0f);
            dspec.LineWeight = 2.0f;
            dspec.Marker = ImPlotMarker_Diamond;
            dspec.MarkerSize = 3.8f;
            dspec.Flags = ImPlotLineFlags_SkipNaN;
            std::string dtitle = regs[diff_reg_b_].region.name + " - " + regs[diff_reg_a_].region.name;
            ImPlot::PlotLine(dtitle.c_str(), xs.data(), ds.data(), n, dspec);
            ImPlot::EndPlot();
        }
    }

    // ---- Region Comparison Table (Across All Effective Specific Charges) ----
    ImGui::Spacing();
    if (ImGui::CollapsingHeader("Region Summary Table (Selected Specific Charges)", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::BeginTable("##RegCompTbl", 9,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, 165.0f))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Charge",   ImGuiTableColumnFlags_WidthFixed, 68.0f);
            ImGui::TableSetupColumn("Region",   ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableSetupColumn("Pixels",   ImGuiTableColumnFlags_WidthFixed, 56.0f);
            ImGui::TableSetupColumn("Active",   ImGuiTableColumnFlags_WidthFixed, 56.0f);
            ImGui::TableSetupColumn("Hit Eff%", ImGuiTableColumnFlags_WidthFixed, 58.0f);
            ImGui::TableSetupColumn("Dead",     ImGuiTableColumnFlags_WidthFixed, 46.0f);
            ImGui::TableSetupColumn("Mean",     ImGuiTableColumnFlags_WidthFixed, 58.0f);
            ImGui::TableSetupColumn("Std",      ImGuiTableColumnFlags_WidthFixed, 54.0f);
            ImGui::TableSetupColumn("Median",   ImGuiTableColumnFlags_WidthFixed, 56.0f);
            ImGui::TableHeadersRow();

            for (int k = 0; k < static_cast<int>(cached_reg_bundle_.charge_indices.size()); ++k) {
                int qidx = cached_reg_bundle_.charge_indices[k];
                bool is_cur = (qidx == charge_idx_);
                for (const auto& rr : cached_reg_bundle_.regions) {
                    if (k >= static_cast<int>(rr.at_charges.size())) continue;
                    const auto& s = rr.at_charges[k].summary;
                    ImGui::TableNextRow();
                    if (is_cur) {
                        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                               dark_mode_ ? IM_COL32(18, 52, 88, 120) : IM_COL32(214, 234, 255, 180));
                    }
                    ImGui::TableNextColumn();
                    ImGui::Text("%s%s", format_charge_short(s.charge).c_str(), is_cur ? "*" : "");
                    ImGui::TableNextColumn();
                    ImGui::TextColored(to_imvec4(rr.region.color, 1.0f), "%s", rr.region.name.c_str());
                    ImGui::TableNextColumn(); ImGui::Text("%d", rr.n_pixels);
                    ImGui::TableNextColumn(); ImGui::Text("%d", s.active_count);
                    ImGui::TableNextColumn(); ImGui::Text("%.1f%%", s.hit_eff_pct);
                    ImGui::TableNextColumn(); ImGui::Text("%d", rr.n_dead_all_pulses);
                    ImGui::TableNextColumn();
                    if (s.has_value) ImGui::Text("%.3f", s.mean); else ImGui::TextDisabled("--");
                    ImGui::TableNextColumn();
                    if (s.has_value) ImGui::Text("%.3f", s.std_dev); else ImGui::TextDisabled("--");
                    ImGui::TableNextColumn();
                    if (s.has_value) ImGui::Text("%.3f", s.median); else ImGui::TextDisabled("--");
                }
            }
            ImGui::EndTable();
        }
    }

    // ---- Pairwise Region Differences Table ----
    if (!cached_reg_bundle_.pairwise.empty() &&
        ImGui::CollapsingHeader("Pairwise Region Differences (Region B - Region A)", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::BeginTable("##PairwiseTbl", 7,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, 140.0f))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Charge",   ImGuiTableColumnFlags_WidthFixed, 64.0f);
            ImGui::TableSetupColumn("Pair (B - A)", ImGuiTableColumnFlags_WidthStretch, 1.8f);
            ImGui::TableSetupColumn("Mean A",   ImGuiTableColumnFlags_WidthFixed, 58.0f);
            ImGui::TableSetupColumn("Mean B",   ImGuiTableColumnFlags_WidthFixed, 58.0f);
            ImGui::TableSetupColumn("Delta",    ImGuiTableColumnFlags_WidthFixed, 64.0f);
            ImGui::TableSetupColumn("Ratio B/A",ImGuiTableColumnFlags_WidthFixed, 64.0f);
            ImGui::TableSetupColumn("% Offset", ImGuiTableColumnFlags_WidthFixed, 66.0f);
            ImGui::TableHeadersRow();

            for (const auto& pw : cached_reg_bundle_.pairwise) {
                ImGui::TableNextRow();
                bool is_cur = (pw.charge_idx == charge_idx_);
                if (is_cur) {
                    ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                           dark_mode_ ? IM_COL32(18, 52, 88, 120) : IM_COL32(214, 234, 255, 180));
                }
                ImGui::TableNextColumn(); ImGui::Text("%s", format_charge_short(pw.charge).c_str());
                ImGui::TableNextColumn(); ImGui::Text("%s - %s", pw.name_b.c_str(), pw.name_a.c_str());
                ImGui::TableNextColumn();
                if (pw.valid) ImGui::Text("%.3f", pw.mean_a); else ImGui::TextDisabled("--");
                ImGui::TableNextColumn();
                if (pw.valid) ImGui::Text("%.3f", pw.mean_b); else ImGui::TextDisabled("--");
                ImGui::TableNextColumn();
                if (pw.valid) {
                    ImVec4 dc = pw.delta >= 0.0 ? ImVec4(0.30f, 0.88f, 0.56f, 1.0f)
                                                : ImVec4(0.98f, 0.48f, 0.45f, 1.0f);
                    ImGui::TextColored(dc, "%+.3f", pw.delta);
                } else {
                    ImGui::TextDisabled("--");
                }
                ImGui::TableNextColumn();
                if (pw.ratio_valid) ImGui::Text("%.4f", pw.ratio); else ImGui::TextDisabled("--");
                ImGui::TableNextColumn();
                if (pw.ratio_valid) ImGui::Text("%+.2f%%", pw.pct_offset); else ImGui::TextDisabled("--");
            }
            ImGui::EndTable();
        }
    }
}

void MasterboardApp::render_tab_pixel_inspector() {
    const auto& info = dataset_.info();
    const int max_c = info.n_cols - 1;
    const int max_r = info.n_rows - 1;

    // ---- Pin Pixel Controls ----
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Col:");
    ImGui::SameLine(0.0f, 4.0f);
    ImGui::SetNextItemWidth(62.0f);
    ImGui::InputInt("##PinCol", &pin_col_input_, 0, 0);
    pin_col_input_ = std::clamp(pin_col_input_, 0, max_c);
    ImGui::SameLine();
    ImGui::TextUnformatted("Row:");
    ImGui::SameLine(0.0f, 4.0f);
    ImGui::SetNextItemWidth(62.0f);
    ImGui::InputInt("##PinRow", &pin_row_input_, 0, 0);
    pin_row_input_ = std::clamp(pin_row_input_, 0, max_r);
    ImGui::SameLine();
    if (ImGui::Button("+ Pin (Col,Row)")) {
        pin_pixel(pin_col_input_, pin_row_input_);
    }

    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    ImGui::TextUnformatted("pixID:");
    ImGui::SameLine(0.0f, 4.0f);
    ImGui::SetNextItemWidth(82.0f);
    ImGui::InputInt("##PinId", &pin_id_input_, 0, 0);
    pin_id_input_ = std::clamp(pin_id_input_, 0, info.total_pixels - 1);
    ImGui::SameLine();
    if (ImGui::Button("+ Pin pixID")) {
        int c = pin_id_input_ / info.n_rows;
        int r = pin_id_input_ % info.n_rows;
        pin_pixel(c, r);
    }

    ImGui::SameLine();
    if (ImGui::Button("Clear Pins")) {
        pinned_pixels_.clear();
        mark_pixels_dirty();
    }

    ImGui::TextDisabled("Tip: Switch 2D map tool to 'Pick Pixel' and click any pixel on the chip to pin it directly!");

    // ---- Pinned Pixels Summary Table ----
    if (!pinned_pixels_.empty()) {
        float h = (std::min)(130.0f, 28.0f + pinned_pixels_.size() * 26.0f);
        if (ImGui::BeginTable("##PinnedPxTbl", 7,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, h))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Col",      ImGuiTableColumnFlags_WidthFixed, 24.0f);
            ImGui::TableSetupColumn("(C, R)",   ImGuiTableColumnFlags_WidthFixed, 78.0f);
            ImGui::TableSetupColumn("pixID",    ImGuiTableColumnFlags_WidthFixed, 68.0f);
            ImGui::TableSetupColumn("Status",   ImGuiTableColumnFlags_WidthFixed, 68.0f);
            ImGui::TableSetupColumn("Turn-on Q",ImGuiTableColumnFlags_WidthFixed, 84.0f);
            ImGui::TableSetupColumn("ToT @ Q",  ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("Del",      ImGuiTableColumnFlags_WidthFixed, 30.0f);
            ImGui::TableHeadersRow();

            int del_idx = -1;
            for (int i = 0; i < static_cast<int>(pinned_pixels_.size()); ++i) {
                auto& pin = pinned_pixels_[i];
                const PixelReport* rep = (i < static_cast<int>(cached_pixel_reports_.size()))
                                             ? &cached_pixel_reports_[i] : nullptr;
                ImGui::PushID(i);
                ImGui::TableNextRow();

                ImGui::TableNextColumn();
                ImGui::ColorEdit4("##pcol", pin.color, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel);

                ImGui::TableNextColumn();
                ImGui::Text("(%d, %d)", pin.col, pin.row);

                ImGui::TableNextColumn();
                ImGui::Text("%d", pin.pix_id);

                ImGui::TableNextColumn();
                bool dead = rep ? rep->is_dead_all_pulses : dataset_.pixel_is_dead(pin.col, pin.row);
                ImGui::TextColored(dead ? ImVec4(1.0f, 0.35f, 0.42f, 1.0f) : ImVec4(0.30f, 0.88f, 0.56f, 1.0f),
                                   "%s", dead ? "DEAD" : "Alive");

                ImGui::TableNextColumn();
                if (rep && rep->has_least_charge) {
                    ImGui::Text("%s", format_charge(rep->least_charge).c_str());
                } else {
                    ImGui::TextDisabled("Never");
                }

                ImGui::TableNextColumn();
                float cur_tot = dataset_.pixel_tot(pin.col, pin.row, charge_idx_, data_mode_);
                if (is_finite_f(cur_tot)) {
                    ImGui::Text("%.3f BC", cur_tot);
                } else {
                    ImGui::TextDisabled("NaN (Raw)");
                }

                ImGui::TableNextColumn();
                if (ImGui::SmallButton("X")) del_idx = i;
                ImGui::PopID();
            }
            if (del_idx >= 0) remove_pinned_pixel(del_idx);
            ImGui::EndTable();
        }
    }

    // ---- ImPlot: Specific Pixel vs Region & Whole-Chip Empirical Traces (NO FITS!) ----
    ImGui::Checkbox("Overlay Raw-Measured Markers on Pixel Traces", &show_raw_markers_);
    ImGui::SameLine();
    ImGui::TextDisabled("(ZOH step trace + raw TTree points, no fit functions)");

    if (ImPlot::BeginPlot("Specific Pixel vs Region & Whole-Chip Empirical Traces", ImVec2(-1.0f, 260.0f))) {
        ImPlot::SetupAxes("Injected Charge [e-]", "ToT [BC]");
        ImPlot::SetupLegend(ImPlotLocation_NorthWest, ImPlotLegendFlags_None);

        double cur_q = info.charges[charge_idx_];
        ImPlotSpec vspec;
        vspec.LineColor = ImVec4(0.98f, 0.78f, 0.22f, 0.85f);
        vspec.LineWeight = 1.5f;
        vspec.Flags = ImPlotItemFlags_NoLegend;
        ImPlot::PlotInfLines("##CurQPix", &cur_q, 1, vspec);

        // Whole-Chip reference curve
        if (!cached_whole_chip_.full_curve.empty()) {
            int n = static_cast<int>(cached_whole_chip_.full_curve.size());
            std::vector<double> xs(n), ys(n);
            for (int i = 0; i < n; ++i) {
                xs[i] = cached_whole_chip_.full_curve[i].charge;
                ys[i] = cached_whole_chip_.full_curve[i].has_value
                            ? cached_whole_chip_.full_curve[i].mean
                            : std::numeric_limits<double>::quiet_NaN();
            }
            ImPlotSpec wspec;
            wspec.LineColor = dark_mode_ ? ImVec4(0.78f, 0.84f, 0.92f, 0.65f)
                                         : ImVec4(0.25f, 0.30f, 0.38f, 0.70f);
            wspec.LineWeight = 2.2f;
            wspec.Flags = ImPlotLineFlags_SkipNaN;
            ImPlot::PlotLine("Whole Chip Mean", xs.data(), ys.data(), n, wspec);
        }

        // Visible Region mean curves
        for (const auto& rr : cached_reg_bundle_.regions) {
            int n = static_cast<int>(rr.full_curve.size());
            if (n <= 0) continue;
            std::vector<double> xs(n), ys(n);
            for (int i = 0; i < n; ++i) {
                xs[i] = rr.full_curve[i].charge;
                ys[i] = rr.full_curve[i].has_value
                            ? rr.full_curve[i].mean
                            : std::numeric_limits<double>::quiet_NaN();
            }
            ImPlotSpec rspec;
            rspec.LineColor = to_imvec4(rr.region.color, 0.75f);
            rspec.LineWeight = 1.7f;
            rspec.Flags = ImPlotLineFlags_SkipNaN;
            std::string lbl = "Region: " + rr.region.name + "##pr" + std::to_string(rr.region.id);
            ImPlot::PlotLine(lbl.c_str(), xs.data(), ys.data(), n, rspec);
        }

        // Pinned pixel traces (ZOH curve + distinct raw-measured markers)
        const auto& qs = info.charges;
        for (int i = 0; i < static_cast<int>(cached_pixel_reports_.size()); ++i) {
            const auto& rep = cached_pixel_reports_[i];
            const float* pcol = (i < static_cast<int>(pinned_pixels_.size()))
                                    ? pinned_pixels_[i].color
                                    : kPixelPalette[i % kPixelPaletteCount];
            ImVec4 col = to_imvec4(pcol, 1.0f);
            int n = static_cast<int>((std::min)(qs.size(), rep.curve_zoh.size()));
            if (n <= 0) continue;

            std::vector<double> ys(n);
            for (int k = 0; k < n; ++k) {
                float v = (data_mode_ == DataMode::ZOH) ? rep.curve_zoh[k] : rep.curve_raw[k];
                ys[k] = std::isfinite(v) ? static_cast<double>(v) : std::numeric_limits<double>::quiet_NaN();
            }

            char plbl[64];
            std::snprintf(plbl, sizeof(plbl), "Px(%d,%d)##px%d", rep.col, rep.row, i);
            ImPlotSpec pspec;
            pspec.LineColor = col;
            pspec.LineWeight = 2.6f;
            pspec.Flags = ImPlotLineFlags_SkipNaN;
            ImPlot::PlotLine(plbl, qs.data(), ys.data(), n, pspec);

            if (show_raw_markers_ && static_cast<int>(rep.curve_raw.size()) == n) {
                std::vector<double> rx, ry;
                rx.reserve(n);
                ry.reserve(n);
                for (int k = 0; k < n; ++k) {
                    if (std::isfinite(rep.curve_raw[k])) {
                        rx.push_back(qs[k]);
                        ry.push_back(static_cast<double>(rep.curve_raw[k]));
                    }
                }
                if (!rx.empty()) {
                    ImPlotSpec mspec;
                    mspec.LineColor = col;
                    mspec.Marker = ImPlotMarker_Circle;
                    mspec.MarkerSize = 4.2f;
                    mspec.MarkerFillColor = col;
                    mspec.MarkerLineColor = ImVec4(0.05f, 0.07f, 0.10f, 1.0f);
                    mspec.Flags = ImPlotItemFlags_NoLegend;
                    char mlbl[64];
                    std::snprintf(mlbl, sizeof(mlbl), "##rawpx%d", i);
                    ImPlot::PlotScatter(mlbl, rx.data(), ry.data(), static_cast<int>(rx.size()), mspec);
                }
            }
        }

        ImPlot::EndPlot();
    }

    // ---- Detailed Pixel vs Whole Chip & Region Comparison Table (at Specific Charges) ----
    ImGui::Spacing();
    if (!cached_pixel_reports_.empty() &&
        ImGui::CollapsingHeader("Pixel vs Whole Chip & Selected Regions (Specific Charges)", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::BeginTable("##PixVsRegTbl", 7,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, 220.0f))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Charge",   ImGuiTableColumnFlags_WidthFixed, 62.0f);
            ImGui::TableSetupColumn("Pixel",    ImGuiTableColumnFlags_WidthFixed, 76.0f);
            ImGui::TableSetupColumn("Pix ToT",  ImGuiTableColumnFlags_WidthFixed, 58.0f);
            ImGui::TableSetupColumn("Target",   ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableSetupColumn("Target Mean", ImGuiTableColumnFlags_WidthFixed, 74.0f);
            ImGui::TableSetupColumn("Delta ToT",ImGuiTableColumnFlags_WidthFixed, 68.0f);
            ImGui::TableSetupColumn("Z-Score",  ImGuiTableColumnFlags_WidthFixed, 64.0f);
            ImGui::TableHeadersRow();

            auto emit_row = [&](const PixelAtCharge& pac, const PixelReport& rep,
                                const float* pcol, const PixelVsTarget& tgt) {
                ImGui::TableNextRow();
                if (pac.charge_idx == charge_idx_) {
                    ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                           dark_mode_ ? IM_COL32(18, 52, 88, 110) : IM_COL32(214, 234, 255, 170));
                }
                ImGui::TableNextColumn(); ImGui::Text("%s", format_charge_short(pac.charge).c_str());
                ImGui::TableNextColumn(); ImGui::TextColored(to_imvec4(pcol, 1.0f), "(%d,%d)", rep.col, rep.row);
                ImGui::TableNextColumn();
                if (pac.has_tot) ImGui::Text("%.2f", pac.tot); else ImGui::TextDisabled("--");
                ImGui::TableNextColumn(); ImGui::TextUnformatted(tgt.target_name.c_str());
                ImGui::TableNextColumn();
                if (tgt.has_target) ImGui::Text("%.3f", tgt.target_mean); else ImGui::TextDisabled("--");
                ImGui::TableNextColumn();
                if (tgt.has_delta) {
                    ImVec4 dc = tgt.delta >= 0.0 ? ImVec4(0.30f, 0.88f, 0.56f, 1.0f)
                                                 : ImVec4(0.98f, 0.48f, 0.45f, 1.0f);
                    ImGui::TextColored(dc, "%+.3f", tgt.delta);
                } else {
                    ImGui::TextDisabled("--");
                }
                ImGui::TableNextColumn();
                if (tgt.has_zscore) {
                    ImVec4 zc = std::fabs(tgt.zscore) > 2.5 ? ImVec4(0.98f, 0.45f, 0.35f, 1.0f)
                                                            : (dark_mode_ ? ImVec4(0.85f, 0.90f, 0.96f, 1.0f)
                                                                          : ImVec4(0.12f, 0.16f, 0.22f, 1.0f));
                    ImGui::TextColored(zc, "%+.2f s", tgt.zscore);
                } else {
                    ImGui::TextDisabled("--");
                }
            };

            for (int i = 0; i < static_cast<int>(cached_pixel_reports_.size()); ++i) {
                const auto& rep = cached_pixel_reports_[i];
                const float* pcol = (i < static_cast<int>(pinned_pixels_.size()))
                                        ? pinned_pixels_[i].color
                                        : kPixelPalette[i % kPixelPaletteCount];
                for (const auto& pac : rep.at_charges) {
                    emit_row(pac, rep, pcol, pac.vs_chip);
                    for (const auto& vr : pac.vs_regions) {
                        emit_row(pac, rep, pcol, vr);
                    }
                }
            }
            ImGui::EndTable();
        }
    }
}

void MasterboardApp::render_tab_profiles_diagnostics() {
    const auto& info = dataset_.info();

    ImGui::Checkbox("Overlay Selected Regions on Row/Col Profiles", &overlay_regions_profiles_);
    ImGui::SameLine();
    ImGui::TextDisabled("Active Q: %s", format_charge(info.charges[charge_idx_]).c_str());

    // Find slot of current charge in cached_reg_bundle_
    int cur_slot = -1;
    for (int k = 0; k < static_cast<int>(cached_reg_bundle_.charge_indices.size()); ++k) {
        if (cached_reg_bundle_.charge_indices[k] == charge_idx_) {
            cur_slot = k;
            break;
        }
    }

    // ---- 1. Row Average Profile (384 Rows) ----
    if (ImPlot::BeginPlot("Row Average ToT Profile (384 Rows)", ImVec2(-1.0f, 185.0f))) {
        ImPlot::SetupAxes("Row Index [0..383]", "Mean ToT [BC]");
        ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, static_cast<double>(info.n_rows - 1), ImPlotCond_Once);
        ImPlot::SetupLegend(ImPlotLocation_NorthEast, ImPlotLegendFlags_None);

        const auto& rm = cached_chip_summary_.row_means;
        if (!rm.empty()) {
            ImPlotSpec wspec;
            wspec.LineColor = dark_mode_ ? ImVec4(0.32f, 0.78f, 1.0f, 0.95f) : ImVec4(0.00f, 0.36f, 0.72f, 0.95f);
            wspec.LineWeight = 1.6f;
            wspec.Flags = ImPlotLineFlags_SkipNaN;
            ImPlot::PlotLine("Whole Chip", rm.data(), static_cast<int>(rm.size()), 1.0, 0.0, wspec);
        }

        if (overlay_regions_profiles_ && cur_slot >= 0) {
            for (const auto& rr : cached_reg_bundle_.regions) {
                if (cur_slot >= static_cast<int>(rr.at_charges.size())) continue;
                const auto& rrm = rr.at_charges[cur_slot].row_means;
                if (rrm.empty()) continue;
                ImPlotSpec rspec;
                rspec.LineColor = to_imvec4(rr.region.color, 0.90f);
                rspec.LineWeight = 1.5f;
                rspec.Flags = ImPlotLineFlags_SkipNaN;
                std::string lbl = rr.region.name + "##rowp" + std::to_string(rr.region.id);
                ImPlot::PlotLine(lbl.c_str(), rrm.data(), static_cast<int>(rrm.size()),
                                 1.0, static_cast<double>(rr.region.row_min), rspec);
            }
        }
        ImPlot::EndPlot();
    }

    // ---- 2. Column Average Profile (400 Columns + Col 250 Reference Marker) ----
    if (ImPlot::BeginPlot("Column Average ToT Profile (400 Columns)", ImVec2(-1.0f, 185.0f))) {
        ImPlot::SetupAxes("Column Index [0..399]", "Mean ToT [BC]");
        ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, static_cast<double>(info.n_cols - 1), ImPlotCond_Once);
        ImPlot::SetupLegend(ImPlotLocation_NorthEast, ImPlotLegendFlags_None);

        // Classic Col 250 vertical boundary reference marker (7th/8th Analysis)
        double ref_col = 250.0;
        ImPlotSpec mspec;
        mspec.LineColor = ImVec4(0.98f, 0.42f, 0.42f, 0.80f);
        mspec.LineWeight = 1.5f;
        mspec.Flags = ImPlotItemFlags_NoLegend;
        ImPlot::PlotInfLines("##Col250", &ref_col, 1, mspec);
        ImPlot::TagX(ref_col, ImVec4(0.98f, 0.42f, 0.42f, 1.0f), "Col 250");

        const auto& cm = cached_chip_summary_.col_means;
        if (!cm.empty()) {
            ImPlotSpec wspec;
            wspec.LineColor = dark_mode_ ? ImVec4(0.30f, 0.88f, 0.56f, 0.95f) : ImVec4(0.05f, 0.55f, 0.28f, 0.95f);
            wspec.LineWeight = 1.6f;
            wspec.Flags = ImPlotLineFlags_SkipNaN;
            ImPlot::PlotLine("Whole Chip", cm.data(), static_cast<int>(cm.size()), 1.0, 0.0, wspec);
        }

        if (overlay_regions_profiles_ && cur_slot >= 0) {
            for (const auto& rr : cached_reg_bundle_.regions) {
                if (cur_slot >= static_cast<int>(rr.at_charges.size())) continue;
                const auto& rcm = rr.at_charges[cur_slot].col_means;
                if (rcm.empty()) continue;
                ImPlotSpec rspec;
                rspec.LineColor = to_imvec4(rr.region.color, 0.90f);
                rspec.LineWeight = 1.5f;
                rspec.Flags = ImPlotLineFlags_SkipNaN;
                std::string lbl = rr.region.name + "##colp" + std::to_string(rr.region.id);
                ImPlot::PlotLine(lbl.c_str(), rcm.data(), static_cast<int>(rcm.size()),
                                 1.0, static_cast<double>(rr.region.col_min), rspec);
            }
        }
        ImPlot::EndPlot();
    }

    // ---- 3. Multi-Charge ToT Distributions (Plot 6 of 7th/8th Analysis!) ----
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Multi-Charge Hist Target:");
    ImGui::SameLine();
    int nr = static_cast<int>(cached_reg_bundle_.regions.size());
    if (multi_q_target_region_ >= nr) multi_q_target_region_ = -1;
    std::string tgt_name = (multi_q_target_region_ < 0)
                               ? "Whole Chip"
                               : cached_reg_bundle_.regions[multi_q_target_region_].region.name;
    ImGui::SetNextItemWidth(180.0f);
    if (ImGui::BeginCombo("##MultiQTgt", tgt_name.c_str())) {
        if (ImGui::Selectable("Whole Chip", multi_q_target_region_ < 0)) multi_q_target_region_ = -1;
        for (int i = 0; i < nr; ++i) {
            if (ImGui::Selectable(cached_reg_bundle_.regions[i].region.name.c_str(),
                                  multi_q_target_region_ == i)) {
                multi_q_target_region_ = i;
            }
        }
        ImGui::EndCombo();
    }

    if (ImPlot::BeginPlot("Multi-Charge ToT Distributions (0.1 BC Bins)", ImVec2(-1.0f, 190.0f))) {
        ImPlot::SetupAxes("ToT [BC]", hist_as_density_ ? "Density" : "Count");
        ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, 16.0, ImPlotCond_Once);
        ImPlot::SetupLegend(ImPlotLocation_NorthEast, ImPlotLegendFlags_None);

        const RegionResult& src = (multi_q_target_region_ < 0)
                                      ? cached_whole_chip_
                                      : cached_reg_bundle_.regions[multi_q_target_region_];
        const auto& xs = hist_bin_edges();
        for (int k = 0; k < static_cast<int>(src.at_charges.size()); ++k) {
            const auto& dcs = src.at_charges[k];
            const float* c = kRegionPalette[k % kRegionPaletteCount];
            ImVec4 col = to_imvec4(c, 1.0f);
            ImPlotSpec hspec;
            hspec.LineColor = col;
            hspec.LineWeight = 1.8f;
            hspec.FillColor = col;
            hspec.FillAlpha = 0.15f;
            hspec.Flags = ImPlotStairsFlags_Shaded;
            std::string lbl = format_charge(dcs.summary.charge) + "##mqh" + std::to_string(k);
            if (hist_as_density_ && static_cast<int>(dcs.hist_density.size()) == HIST_BINS) {
                ImPlot::PlotStairs(lbl.c_str(), xs.data(), dcs.hist_density.data(), HIST_BINS, hspec);
            } else if (static_cast<int>(dcs.hist_counts.size()) == HIST_BINS) {
                std::vector<double> cnts(HIST_BINS);
                for (int b = 0; b < HIST_BINS; ++b) cnts[b] = static_cast<double>(dcs.hist_counts[b]);
                ImPlot::PlotStairs(lbl.c_str(), xs.data(), cnts.data(), HIST_BINS, hspec);
            }
        }
        ImPlot::EndPlot();
    }

    // ---- 4. Searchable Dead Pixels Locator Table (144 FPS ImGuiListClipper) ----
    ImGui::Spacing();
    const auto& dead = dataset_.dead_pixels();
    char hdr[96];
    std::snprintf(hdr, sizeof(hdr), "Permanently Dead Pixels (ToT=0 All Q): %d total (%d shown)",
                  static_cast<int>(dead.size()), static_cast<int>(filtered_dead_indices_.size()));
    if (ImGui::CollapsingHeader(hdr, ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::SetNextItemWidth(220.0f);
        if (ImGui::InputTextWithHint("##DeadFilter", "Filter pixID or col,row...",
                                     dead_filter_buf_, sizeof(dead_filter_buf_))) {
            dirty_dead_filter_ = true;
        }
        ImGui::SameLine();
        ImGui::TextDisabled("Click any row to pin & highlight on 2D map");

        if (ImGui::BeginTable("##DeadPxTbl", 4,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, 165.0f))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("pixID",  ImGuiTableColumnFlags_WidthFixed, 85.0f);
            ImGui::TableSetupColumn("Col",    ImGuiTableColumnFlags_WidthFixed, 65.0f);
            ImGui::TableSetupColumn("Row",    ImGuiTableColumnFlags_WidthFixed, 65.0f);
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableHeadersRow();

            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(filtered_dead_indices_.size()));
            while (clipper.Step()) {
                for (int row_i = clipper.DisplayStart; row_i < clipper.DisplayEnd; ++row_i) {
                    const auto& dp = dead[filtered_dead_indices_[row_i]];
                    ImGui::PushID(dp.pix_id);
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    char sel_lbl[32];
                    std::snprintf(sel_lbl, sizeof(sel_lbl), "%d", dp.pix_id);
                    if (ImGui::Selectable(sel_lbl, false, ImGuiSelectableFlags_SpanAllColumns)) {
                        pin_pixel(dp.col, dp.row);
                        // Zoom/center gently onto this dead pixel if currently zoomed out
                        double cx = swap_axes_ ? (dp.col + 0.5) : (dp.row + 0.5);
                        double cy = swap_axes_ ? (dp.row + 0.5) : (dp.col + 0.5);
                        double half = 24.0;
                        double dim_x = swap_axes_ ? info.n_cols : info.n_rows;
                        double dim_y = swap_axes_ ? info.n_rows : info.n_cols;
                        view_x0_ = std::clamp(cx - half, 0.0, (std::max)(0.0, dim_x - 2.0 * half));
                        view_x1_ = (std::min)(dim_x, view_x0_ + 2.0 * half);
                        view_y0_ = std::clamp(cy - half, 0.0, (std::max)(0.0, dim_y - 2.0 * half));
                        view_y1_ = (std::min)(dim_y, view_y0_ + 2.0 * half);
                        char msg[80];
                        std::snprintf(msg, sizeof(msg), "Pinned & zoomed to dead pixel (%d, %d)", dp.col, dp.row);
                        set_status(msg, false);
                    }
                    ImGui::TableNextColumn(); ImGui::Text("%d", dp.col);
                    ImGui::TableNextColumn(); ImGui::Text("%d", dp.row);
                    ImGui::TableNextColumn(); ImGui::TextDisabled("Pin & Zoom");
                    ImGui::PopID();
                }
            }
            ImGui::EndTable();
        }
    }
}

void MasterboardApp::render_tab_export_root() {
    const auto& info = dataset_.info();

    if (dirty_macro_) {
        root_macro_preview_ = dataset_.generate_root_macro(
            cached_eff_charges_, visible_regions(), pinned_pixels_, data_mode_);
        dirty_macro_ = false;
    }

    ImGui::TextColored(dark_mode_ ? ImVec4(0.30f, 0.88f, 0.56f, 1.0f) : ImVec4(0.05f, 0.55f, 0.28f, 1.0f),
                       "Zero Fit Functions Guaranteed — 100%% Empirical CSV & Native CERN ROOT (.C) Exports");
    ImGui::Spacing();

    if (ImGui::Button("Save Comparison Table (.csv)...")) {
        if (hooks_.save_file_dialog) {
            std::string def_name = info.filename + "_comparison.csv";
            std::string out_path = hooks_.save_file_dialog(def_name, "CSV Spreadsheet (*.csv)", "csv");
            if (!out_path.empty()) {
                std::string csv = dataset_.generate_csv(
                    cached_reg_bundle_, cached_pixel_reports_, data_mode_, include_zero_);
                std::ofstream ofs(out_path, std::ios::binary);
                if (ofs) {
                    ofs.write(csv.data(), static_cast<std::streamsize>(csv.size()));
                    set_status("Saved CSV to " + basename_only(out_path), false);
                } else {
                    set_status("Failed to write CSV file: " + out_path, true);
                }
            }
        }
    }

    ImGui::SameLine();
    if (ImGui::Button("Save CERN ROOT Macro (.C)...")) {
        if (hooks_.save_file_dialog) {
            std::string def_name = "analyze_itk_empirical.C";
            std::string out_path = hooks_.save_file_dialog(def_name, "CERN ROOT Macro (*.C)", "C");
            if (!out_path.empty()) {
                std::ofstream ofs(out_path, std::ios::binary);
                if (ofs) {
                    ofs.write(root_macro_preview_.data(),
                              static_cast<std::streamsize>(root_macro_preview_.size()));
                    set_status("Saved CERN ROOT macro to " + basename_only(out_path), false);
                } else {
                    set_status("Failed to write ROOT macro: " + out_path, true);
                }
            }
        }
    }

    ImGui::SameLine();
    if (ImGui::Button("Copy ROOT Macro")) {
        ImGui::SetClipboardText(root_macro_preview_.c_str());
        set_status("Copied CERN ROOT macro (.C) to clipboard.", false);
    }

    ImGui::SameLine();
    if (ImGui::Button("Refresh Preview")) {
        dirty_macro_ = true;
    }

    ImGui::Spacing();
    ImGui::TextDisabled("Live CERN ROOT Macro Preview (Read-Only — Run with: root -l analyze_itk_empirical.C):");

    ImVec2 avail = ImGui::GetContentRegionAvail();
    ImGui::InputTextMultiline("##RootMacroPreview",
                              const_cast<char*>(root_macro_preview_.c_str()),
                              root_macro_preview_.size() + 1,
                              ImVec2(-1.0f, (std::max)(260.0f, avail.y - 6.0f)),
                              ImGuiInputTextFlags_ReadOnly);
}

} // namespace itk
