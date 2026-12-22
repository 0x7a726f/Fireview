#include "itk_ui.hpp"
#include "itk_thread_pool.hpp"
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

// Restrained scientific palette (Matplotlib / Okabe-Ito inspired — crisp on both Dark Graphite and Lab Light)
const float kRegionPalette[][4] = {
    {0.20f, 0.54f, 0.80f, 1.0f}, // Steel Blue
    {0.85f, 0.45f, 0.14f, 1.0f}, // Ochre Orange
    {0.18f, 0.62f, 0.38f, 1.0f}, // Forest Green
    {0.78f, 0.28f, 0.48f, 1.0f}, // Muted Magenta
    {0.55f, 0.40f, 0.78f, 1.0f}, // Slate Purple
    {0.75f, 0.60f, 0.12f, 1.0f}, // Olive Gold
    {0.15f, 0.60f, 0.62f, 1.0f}, // Petrol Teal
    {0.76f, 0.25f, 0.24f, 1.0f}, // Brick Red
};
constexpr int kRegionPaletteCount = static_cast<int>(sizeof(kRegionPalette) / sizeof(kRegionPalette[0]));

const float kPixelPalette[][4] = {
    {0.85f, 0.22f, 0.22f, 1.0f}, // Crimson
    {0.88f, 0.64f, 0.10f, 1.0f}, // Amber
    {0.16f, 0.68f, 0.42f, 1.0f}, // Green
    {0.68f, 0.34f, 0.82f, 1.0f}, // Violet
    {0.18f, 0.62f, 0.78f, 1.0f}, // Cerulean
    {0.86f, 0.44f, 0.16f, 1.0f}, // Rust
};
constexpr int kPixelPaletteCount = static_cast<int>(sizeof(kPixelPalette) / sizeof(kPixelPalette[0]));

inline ImVec4 to_imvec4(const float c[4], float alpha_override = -1.0f) {
    return ImVec4(c[0], c[1], c[2], alpha_override >= 0.0f ? alpha_override : c[3]);
}

inline ImU32 to_imu32(const float c[4], float alpha_override = -1.0f) {
    return ImGui::ColorConvertFloat4ToU32(to_imvec4(c, alpha_override));
}

inline bool pt_in_rect(ImVec2 p, ImVec2 tl, ImVec2 br) {
    return p.x >= tl.x && p.x <= br.x && p.y >= tl.y && p.y <= br.y;
}

std::string format_charge(double q) {
    if (!std::isfinite(q)) return "N/A";
    char buf[64];
    if (std::fabs(q) > 1.0e15) {
        std::snprintf(buf, sizeof(buf), "%.3g e-", q);
        return std::string(buf);
    }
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
    if (!std::isfinite(q)) return "N/A";
    char buf[32];
    if (std::fabs(q) > 1.0e15) {
        std::snprintf(buf, sizeof(buf), "%.2g", q);
        return std::string(buf);
    }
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
#ifdef _WIN32
        return wide_to_utf8_path(std::filesystem::path(utf8_to_wide_path(p)).filename().wstring());
#else
        return std::filesystem::path(p).filename().string();
#endif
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

// Histogram X-axis bin edges (0.0, 0.1, ..., 16.0 BC -> HIST_BINS + 1 points so final bin has full 0.1 BC width)
const std::vector<double>& hist_bin_edges() {
    static std::vector<double> xs = []() {
        std::vector<double> v(HIST_BINS + 1);
        for (int i = 0; i <= HIST_BINS; ++i) {
            v[i] = HIST_MIN + i * HIST_WIDTH;
        }
        return v;
    }();
    return xs;
}

// Compute outlier-resistant Y-axis framing for continuous curves/profiles (initial/reset only; never locks user zoom)
void compute_robust_y_range(const std::vector<double>& values,
                            bool non_negative,
                            double& out_lo,
                            double& out_hi,
                            double min_span = 0.20) {
    std::vector<double> finite;
    finite.reserve(values.size());
    for (double v : values) {
        if (std::isfinite(v)) finite.push_back(v);
    }
    if (finite.empty()) {
        out_lo = non_negative ? 0.0 : -1.0;
        out_hi = 1.0;
        return;
    }
    std::sort(finite.begin(), finite.end());
    const size_t n = finite.size();
    const double vmin = finite.front();
    const double vmax = finite.back();

    double lo = vmin;
    double hi = vmax;
    if (n >= 12) {
        const double p02 = finite[static_cast<size_t>(0.02 * static_cast<double>(n - 1))];
        const double p98 = finite[static_cast<size_t>(0.98 * static_cast<double>(n - 1))];
        const double rspan = p98 - p02;
        if (rspan > 1e-9 && (vmax - vmin) > 2.5 * rspan) {
            const double pad = (std::max)(0.25 * rspan, 0.5 * min_span);
            lo = p02 - pad;
            hi = p98 + pad;
        } else {
            const double span = (std::max)(vmax - vmin, min_span);
            lo = vmin - 0.15 * span;
            hi = vmax + 0.15 * span;
        }
    } else {
        const double span = (std::max)(vmax - vmin, min_span);
        lo = vmin - 0.18 * span;
        hi = vmax + 0.18 * span;
    }

    if (non_negative && lo < 0.0) lo = 0.0;
    if (hi <= lo) hi = lo + min_span;
    out_lo = lo;
    out_hi = hi;
}

// Compute Y-axis upper bound for histograms/bar charts with clean headroom (never clips physical ToT peaks; never locks user zoom)
double compute_robust_hist_ymax(const std::vector<double>& values, double min_hi = 1.0) {
    double vmax = 0.0;
    for (double v : values) {
        if (std::isfinite(v) && v > vmax) vmax = v;
    }
    if (vmax <= 0.0) return min_hi;
    return (std::max)(vmax * 1.18, min_hi);
}

void draw_help_tooltip(const char* desc) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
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
    wait_for_pub_export();
    dataset_.close();
}

void MasterboardApp::wait_for_pub_export() {
    if (pub_export_thread_.joinable()) {
        pub_export_thread_.join();
    }
    pub_export_running_.store(false);
    pub_export_done_.store(false);
}

void MasterboardApp::push_mono_font() const {
    if (mono_font_) {
        ImGui::PushFont(mono_font_);
    }
}

void MasterboardApp::pop_mono_font() const {
    if (mono_font_) {
        ImGui::PopFont();
    }
}

void MasterboardApp::init(const std::string& app_dir,
                          const PlatformHooks& hooks,
                          const std::string& initial_file) {
    std::vector<std::string> paths;
    if (!initial_file.empty()) paths.push_back(initial_file);
    init_with_paths(app_dir, hooks, paths);
}

void MasterboardApp::init_with_paths(const std::string& app_dir,
                                     const PlatformHooks& hooks,
                                     const std::vector<std::string>& initial_paths) {
    app_dir_ = app_dir;
    hooks_ = hooks;
    apply_theme(true);

    // Initialize default Publication Export output directory (<app_dir>\publication_exports)
    try {
#ifdef _WIN32
        std::string def_pub_dir = wide_to_utf8_path(
            (std::filesystem::path(utf8_to_wide_path(app_dir_)) / L"publication_exports").wstring());
#else
        std::string def_pub_dir = (std::filesystem::path(app_dir_) / "publication_exports").string();
#endif
        std::snprintf(pub_output_dir_buf_, sizeof(pub_output_dir_buf_), "%s", def_pub_dir.c_str());
    } catch (...) {
        std::snprintf(pub_output_dir_buf_, sizeof(pub_output_dir_buf_), "publication_exports");
    }
    sync_pub_config_from_ui();

    discovered_files_ = ITKDataset::discover_root_files(app_dir_);

    if (!initial_paths.empty()) {
        on_paths_dropped(initial_paths);
    } else if (!discovered_files_.empty()) {
        load_file(discovered_files_.front(), false);
    } else {
        set_status("No calibration file loaded. Open or drop .root, .json (1Q or sweep), .itkbin, or a scan folder.", false);
    }
}

void MasterboardApp::set_dpi_scale(float scale) {
    dpi_scale_ = std::clamp(scale, 0.75f, 3.0f);
    apply_theme(dark_mode_);
}

void MasterboardApp::on_graphics_reset() {
    chip_tex_id_ = (ImTextureID)0;
    dirty_texture_ = true;
    if (dataset_.is_loaded() && hooks_.gpu_upload_dataset) {
        gpu_active_ = hooks_.gpu_upload_dataset(dataset_);
    } else {
        gpu_active_ = false;
    }
}

void MasterboardApp::apply_theme(bool dark) {
    dark_mode_ = dark;
    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle();
    if (dark) {
        ImGui::StyleColorsDark(&st);
    } else {
        ImGui::StyleColorsLight(&st);
    }

    // Sharp workstation geometry (Qt Creator / ROOT TBrowser / VS Code)
    st.WindowRounding    = 0.0f;
    st.ChildRounding     = 0.0f;
    st.FrameRounding     = 2.0f;
    st.PopupRounding     = 2.0f;
    st.ScrollbarRounding = 2.0f;
    st.GrabRounding      = 2.0f;
    st.TabRounding       = 2.0f;

    st.WindowBorderSize  = 0.0f;
    st.ChildBorderSize   = 1.0f;
    st.FrameBorderSize   = 1.0f;
    st.PopupBorderSize   = 1.0f;
    st.TabBorderSize     = 1.0f;
    st.TabBarBorderSize  = 1.0f;

    st.WindowPadding     = ImVec2(6.0f, 5.0f);
    st.FramePadding      = ImVec2(6.0f, 3.0f);
    st.CellPadding       = ImVec2(5.0f, 3.0f);
    st.ItemSpacing       = ImVec2(6.0f, 4.0f);
    st.ItemInnerSpacing  = ImVec2(4.0f, 3.0f);
    st.ScrollbarSize     = 12.0f;
    st.GrabMinSize       = 10.0f;
    st.FontScaleDpi      = dpi_scale_;
    if (std::fabs(dpi_scale_ - 1.0f) > 1e-3f) {
        st.ScaleAllSizes(dpi_scale_);
    }

    ImVec4* c = st.Colors;
    if (dark) {
        // Neutral Dark Graphite (#1E1E1E / #252526 / #2D2D30 / #3E3E42 / accent #2D6DA3)
        const ImVec4 accent      = ImVec4(0.176f, 0.427f, 0.639f, 1.00f); // #2D6DA3
        const ImVec4 accent_hov  = ImVec4(0.220f, 0.490f, 0.722f, 1.00f);
        const ImVec4 accent_act  = ImVec4(0.141f, 0.353f, 0.533f, 1.00f);

        c[ImGuiCol_Text]                    = ImVec4(0.863f, 0.863f, 0.863f, 1.00f); // #DCDCDC
        c[ImGuiCol_TextDisabled]            = ImVec4(0.588f, 0.588f, 0.588f, 1.00f); // #969696
        c[ImGuiCol_WindowBg]                = ImVec4(0.118f, 0.118f, 0.118f, 1.00f); // #1E1E1E
        c[ImGuiCol_ChildBg]                 = ImVec4(0.145f, 0.145f, 0.149f, 1.00f); // #252526
        c[ImGuiCol_PopupBg]                 = ImVec4(0.145f, 0.145f, 0.149f, 0.99f); // #252526
        c[ImGuiCol_Border]                  = ImVec4(0.243f, 0.243f, 0.259f, 1.00f); // #3E3E42
        c[ImGuiCol_BorderShadow]            = ImVec4(0.000f, 0.000f, 0.000f, 0.00f);
        c[ImGuiCol_MenuBarBg]               = ImVec4(0.176f, 0.176f, 0.188f, 1.00f); // #2D2D30
        c[ImGuiCol_FrameBg]                 = ImVec4(0.176f, 0.176f, 0.188f, 1.00f); // #2D2D30
        c[ImGuiCol_FrameBgHovered]          = ImVec4(0.224f, 0.224f, 0.239f, 1.00f);
        c[ImGuiCol_FrameBgActive]           = ImVec4(0.251f, 0.251f, 0.271f, 1.00f);
        c[ImGuiCol_TitleBg]                 = ImVec4(0.145f, 0.145f, 0.149f, 1.00f);
        c[ImGuiCol_TitleBgActive]           = ImVec4(0.176f, 0.176f, 0.188f, 1.00f);
        c[ImGuiCol_ScrollbarBg]             = ImVec4(0.118f, 0.118f, 0.118f, 1.00f);
        c[ImGuiCol_ScrollbarGrab]           = ImVec4(0.280f, 0.280f, 0.295f, 1.00f);
        c[ImGuiCol_ScrollbarGrabHovered]    = ImVec4(0.360f, 0.360f, 0.380f, 1.00f);
        c[ImGuiCol_ScrollbarGrabActive]     = ImVec4(0.450f, 0.450f, 0.470f, 1.00f);
        c[ImGuiCol_CheckMark]               = ImVec4(0.350f, 0.620f, 0.850f, 1.00f);
        c[ImGuiCol_SliderGrab]              = accent;
        c[ImGuiCol_SliderGrabActive]        = accent_hov;
        c[ImGuiCol_Button]                  = ImVec4(0.200f, 0.200f, 0.212f, 1.00f);
        c[ImGuiCol_ButtonHovered]           = ImVec4(0.255f, 0.255f, 0.270f, 1.00f);
        c[ImGuiCol_ButtonActive]            = accent_act;
        c[ImGuiCol_Header]                  = ImVec4(0.176f, 0.427f, 0.639f, 0.45f);
        c[ImGuiCol_HeaderHovered]           = ImVec4(0.176f, 0.427f, 0.639f, 0.68f);
        c[ImGuiCol_HeaderActive]            = accent;
        c[ImGuiCol_Separator]               = ImVec4(0.243f, 0.243f, 0.259f, 1.00f);
        c[ImGuiCol_SeparatorHovered]        = accent_hov;
        c[ImGuiCol_SeparatorActive]         = accent;
        c[ImGuiCol_Tab]                     = ImVec4(0.176f, 0.176f, 0.188f, 1.00f);
        c[ImGuiCol_TabHovered]              = ImVec4(0.235f, 0.235f, 0.250f, 1.00f);
        c[ImGuiCol_TabSelected]             = ImVec4(0.145f, 0.145f, 0.149f, 1.00f);
        c[ImGuiCol_TabSelectedOverline]     = accent;
        c[ImGuiCol_TabDimmed]               = ImVec4(0.155f, 0.155f, 0.165f, 1.00f);
        c[ImGuiCol_TabDimmedSelected]       = ImVec4(0.145f, 0.145f, 0.149f, 1.00f);
        c[ImGuiCol_TabDimmedSelectedOverline] = accent_act;
        c[ImGuiCol_TableHeaderBg]           = ImVec4(0.184f, 0.184f, 0.196f, 1.00f);
        c[ImGuiCol_TableBorderStrong]       = ImVec4(0.270f, 0.270f, 0.286f, 1.00f);
        c[ImGuiCol_TableBorderLight]        = ImVec4(0.205f, 0.205f, 0.220f, 1.00f);
        c[ImGuiCol_TableRowBg]              = ImVec4(0.145f, 0.145f, 0.149f, 1.00f);
        c[ImGuiCol_TableRowBgAlt]           = ImVec4(0.162f, 0.162f, 0.168f, 1.00f);

        ImPlot::StyleColorsDark();
        ImPlotStyle& ps = ImPlot::GetStyle();
        ps.Colors[ImPlotCol_FrameBg]        = ImVec4(0.145f, 0.145f, 0.149f, 1.00f);
        ps.Colors[ImPlotCol_PlotBg]         = ImVec4(0.102f, 0.102f, 0.106f, 1.00f);
        ps.Colors[ImPlotCol_PlotBorder]     = ImVec4(0.260f, 0.260f, 0.275f, 1.00f);
        ps.Colors[ImPlotCol_AxisGrid]       = ImVec4(0.750f, 0.750f, 0.750f, 0.14f);
        ps.Colors[ImPlotCol_AxisText]       = ImVec4(0.780f, 0.780f, 0.780f, 1.00f);
        ps.Colors[ImPlotCol_LegendBg]       = ImVec4(0.145f, 0.145f, 0.149f, 0.92f);
        ps.Colors[ImPlotCol_LegendBorder]   = ImVec4(0.260f, 0.260f, 0.275f, 1.00f);
        ps.PlotPadding                      = ImVec2(6.0f * dpi_scale_, 6.0f * dpi_scale_);
        ps.LabelPadding                     = ImVec2(4.0f * dpi_scale_, 4.0f * dpi_scale_);
    } else {
        // Classic Lab Light (#EFEFEF / #FFFFFF / #E5E5E5 / #C8C8C8 / accent #1B5E9E)
        const ImVec4 accent      = ImVec4(0.106f, 0.369f, 0.620f, 1.00f); // #1B5E9E
        const ImVec4 accent_hov  = ImVec4(0.145f, 0.435f, 0.710f, 1.00f);
        const ImVec4 accent_act  = ImVec4(0.082f, 0.298f, 0.510f, 1.00f);

        c[ImGuiCol_Text]                    = ImVec4(0.102f, 0.102f, 0.102f, 1.00f); // #1A1A1A
        c[ImGuiCol_TextDisabled]            = ImVec4(0.353f, 0.353f, 0.353f, 1.00f); // #5A5A5A
        c[ImGuiCol_WindowBg]                = ImVec4(0.937f, 0.937f, 0.937f, 1.00f); // #EFEFEF
        c[ImGuiCol_ChildBg]                 = ImVec4(1.000f, 1.000f, 1.000f, 1.00f); // #FFFFFF
        c[ImGuiCol_PopupBg]                 = ImVec4(1.000f, 1.000f, 1.000f, 0.99f); // #FFFFFF
        c[ImGuiCol_Border]                  = ImVec4(0.784f, 0.784f, 0.784f, 1.00f); // #C8C8C8
        c[ImGuiCol_BorderShadow]            = ImVec4(0.000f, 0.000f, 0.000f, 0.00f);
        c[ImGuiCol_MenuBarBg]               = ImVec4(0.898f, 0.898f, 0.898f, 1.00f); // #E5E5E5
        c[ImGuiCol_FrameBg]                 = ImVec4(1.000f, 1.000f, 1.000f, 1.00f);
        c[ImGuiCol_FrameBgHovered]          = ImVec4(0.910f, 0.945f, 0.980f, 1.00f);
        c[ImGuiCol_FrameBgActive]           = ImVec4(0.840f, 0.905f, 0.965f, 1.00f);
        c[ImGuiCol_TitleBg]                 = ImVec4(0.898f, 0.898f, 0.898f, 1.00f);
        c[ImGuiCol_TitleBgActive]           = ImVec4(0.850f, 0.850f, 0.850f, 1.00f);
        c[ImGuiCol_ScrollbarBg]             = ImVec4(0.945f, 0.945f, 0.945f, 1.00f);
        c[ImGuiCol_ScrollbarGrab]           = ImVec4(0.740f, 0.740f, 0.740f, 1.00f);
        c[ImGuiCol_ScrollbarGrabHovered]    = ImVec4(0.620f, 0.620f, 0.620f, 1.00f);
        c[ImGuiCol_ScrollbarGrabActive]     = ImVec4(0.500f, 0.500f, 0.500f, 1.00f);
        c[ImGuiCol_CheckMark]               = accent;
        c[ImGuiCol_SliderGrab]              = accent;
        c[ImGuiCol_SliderGrabActive]        = accent_act;
        c[ImGuiCol_Button]                  = ImVec4(0.898f, 0.898f, 0.898f, 1.00f); // #E5E5E5
        c[ImGuiCol_ButtonHovered]           = ImVec4(0.835f, 0.885f, 0.940f, 1.00f);
        c[ImGuiCol_ButtonActive]            = ImVec4(0.760f, 0.840f, 0.920f, 1.00f);
        c[ImGuiCol_Header]                  = ImVec4(0.106f, 0.369f, 0.620f, 0.16f);
        c[ImGuiCol_HeaderHovered]           = ImVec4(0.106f, 0.369f, 0.620f, 0.26f);
        c[ImGuiCol_HeaderActive]            = ImVec4(0.106f, 0.369f, 0.620f, 0.36f);
        c[ImGuiCol_Separator]               = ImVec4(0.784f, 0.784f, 0.784f, 1.00f);
        c[ImGuiCol_SeparatorHovered]        = accent_hov;
        c[ImGuiCol_SeparatorActive]         = accent;
        c[ImGuiCol_Tab]                     = ImVec4(0.885f, 0.885f, 0.885f, 1.00f);
        c[ImGuiCol_TabHovered]              = ImVec4(0.945f, 0.960f, 0.980f, 1.00f);
        c[ImGuiCol_TabSelected]             = ImVec4(1.000f, 1.000f, 1.000f, 1.00f);
        c[ImGuiCol_TabSelectedOverline]     = accent;
        c[ImGuiCol_TabDimmed]               = ImVec4(0.900f, 0.900f, 0.900f, 1.00f);
        c[ImGuiCol_TabDimmedSelected]       = ImVec4(0.980f, 0.980f, 0.980f, 1.00f);
        c[ImGuiCol_TabDimmedSelectedOverline] = accent_act;
        c[ImGuiCol_TableHeaderBg]           = ImVec4(0.910f, 0.910f, 0.910f, 1.00f);
        c[ImGuiCol_TableBorderStrong]       = ImVec4(0.760f, 0.760f, 0.760f, 1.00f);
        c[ImGuiCol_TableBorderLight]        = ImVec4(0.865f, 0.865f, 0.865f, 1.00f);
        c[ImGuiCol_TableRowBg]              = ImVec4(1.000f, 1.000f, 1.000f, 1.00f);
        c[ImGuiCol_TableRowBgAlt]           = ImVec4(0.968f, 0.968f, 0.968f, 1.00f);

        ImPlot::StyleColorsLight();
        ImPlotStyle& ps = ImPlot::GetStyle();
        ps.Colors[ImPlotCol_FrameBg]        = ImVec4(0.980f, 0.980f, 0.980f, 1.00f);
        ps.Colors[ImPlotCol_PlotBg]         = ImVec4(1.000f, 1.000f, 1.000f, 1.00f);
        ps.Colors[ImPlotCol_PlotBorder]     = ImVec4(0.740f, 0.740f, 0.740f, 1.00f);
        ps.Colors[ImPlotCol_AxisGrid]       = ImVec4(0.250f, 0.250f, 0.250f, 0.16f);
        ps.Colors[ImPlotCol_AxisText]       = ImVec4(0.150f, 0.150f, 0.150f, 1.00f);
        ps.Colors[ImPlotCol_LegendBg]       = ImVec4(1.000f, 1.000f, 1.000f, 0.94f);
        ps.Colors[ImPlotCol_LegendBorder]   = ImVec4(0.760f, 0.760f, 0.760f, 1.00f);
        ps.PlotPadding                      = ImVec2(6.0f * dpi_scale_, 6.0f * dpi_scale_);
        ps.LabelPadding                     = ImVec2(4.0f * dpi_scale_, 4.0f * dpi_scale_);
    }
}

void MasterboardApp::set_status(const std::string& msg, bool is_error) {
    status_msg_ = msg;
    status_is_error_ = is_error;
    status_timer_ = is_error ? 15.0 : 6.0;
}

void MasterboardApp::mark_all_dirty() {
    dirty_texture_ = true;
    dirty_chip_stats_ = true;
    dirty_active_charge_ = true;
    dirty_whole_chip_ = true;
    dirty_regions_ = true;
    dirty_pixels_ = true;
    dirty_dead_filter_ = true;
    dirty_dead_hist_ = true;
    dirty_reg_dead_ = true;
    ++hist_scale_gen_;
    ++diff_scale_gen_;
    last_hist_q_ = -1;
    last_prof_q_ = -1;
}

void MasterboardApp::mark_charge_dirty() {
    dirty_texture_ = true;
    dirty_chip_stats_ = true;
    dirty_active_charge_ = true;
    dirty_pixels_ = true;
}

void MasterboardApp::mark_regions_dirty() {
    dirty_regions_ = true;
    dirty_pixels_ = true;
    dirty_reg_dead_ = true;
}

void MasterboardApp::mark_pixels_dirty() {
    dirty_pixels_ = true;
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

int MasterboardApp::find_region_index_by_id(int id) const {
    for (int i = 0; i < static_cast<int>(regions_.size()); ++i) {
        if (regions_[i].id == id) return i;
    }
    return -1;
}

int MasterboardApp::find_vis_region_index_by_id(int id) const {
    if (id < 0) return -1;
    int vis_idx = 0;
    for (const auto& r : regions_) {
        if (!r.visible) continue;
        if (r.id == id) return vis_idx;
        ++vis_idx;
    }
    return -1;
}

void MasterboardApp::resolve_diff_pair_indices(int& out_a, int& out_b) const {
    int nr = static_cast<int>(cached_reg_bundle_.regions.size());
    if (nr <= 0) {
        out_a = 0;
        out_b = 0;
        return;
    }
    auto find_in_bundle = [&](int id) -> int {
        if (id < 0) return -1;
        for (int i = 0; i < nr; ++i) {
            if (cached_reg_bundle_.regions[i].region.id == id) return i;
        }
        return -1;
    };
    int ia = find_in_bundle(diff_reg_a_id_);
    if (ia < 0) ia = 0;
    int ib = find_in_bundle(diff_reg_b_id_);
    if (ib < 0) ib = (nr > 1 && ia == 0) ? 1 : 0;
    if (nr > 1 && ib == ia) ib = (ia + 1) % nr;
    out_a = ia;
    out_b = ib;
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

void MasterboardApp::zoom_to_region(const RegionDef& reg) {
    int n_cols = dataset_.is_loaded() ? dataset_.info().n_cols : 400;
    int n_rows = dataset_.is_loaded() ? dataset_.info().n_rows : 384;
    double dim_x = swap_axes_ ? static_cast<double>(n_cols) : static_cast<double>(n_rows);
    double dim_y = swap_axes_ ? static_cast<double>(n_rows) : static_cast<double>(n_cols);

    double x0 = swap_axes_ ? static_cast<double>(reg.col_min) : static_cast<double>(reg.row_min);
    double x1 = swap_axes_ ? static_cast<double>(reg.col_max + 1) : static_cast<double>(reg.row_max + 1);
    double y0 = swap_axes_ ? static_cast<double>(reg.row_min) : static_cast<double>(reg.col_min);
    double y1 = swap_axes_ ? static_cast<double>(reg.row_max + 1) : static_cast<double>(reg.col_max + 1);

    double pad_x = (std::max)(2.0, (x1 - x0) * 0.06);
    double pad_y = (std::max)(2.0, (y1 - y0) * 0.06);
    x0 = (std::max)(0.0, x0 - pad_x);
    x1 = (std::min)(dim_x, x1 + pad_x);
    y0 = (std::max)(0.0, y0 - pad_y);
    y1 = (std::min)(dim_y, y1 + pad_y);

    if (x1 - x0 < 8.0) {
        double mid = 0.5 * (x0 + x1);
        x0 = std::clamp(mid - 4.0, 0.0, (std::max)(0.0, dim_x - 8.0));
        x1 = (std::min)(dim_x, x0 + 8.0);
    }
    if (y1 - y0 < 8.0) {
        double mid = 0.5 * (y0 + y1);
        y0 = std::clamp(mid - 4.0, 0.0, (std::max)(0.0, dim_y - 8.0));
        y1 = (std::min)(dim_y, y0 + 8.0);
    }
    view_x0_ = x0; view_x1_ = x1;
    view_y0_ = y0; view_y1_ = y1;
}

void MasterboardApp::zoom_to_pixel(int col, int row, double half_span) {
    int n_cols = dataset_.is_loaded() ? dataset_.info().n_cols : 400;
    int n_rows = dataset_.is_loaded() ? dataset_.info().n_rows : 384;
    col = std::clamp(col, 0, n_cols - 1);
    row = std::clamp(row, 0, n_rows - 1);

    double dim_x = swap_axes_ ? static_cast<double>(n_cols) : static_cast<double>(n_rows);
    double dim_y = swap_axes_ ? static_cast<double>(n_rows) : static_cast<double>(n_cols);
    double cx = swap_axes_ ? (col + 0.5) : (row + 0.5);
    double cy = swap_axes_ ? (row + 0.5) : (col + 0.5);
    double span = (std::max)(8.0, 2.0 * half_span);

    view_x0_ = std::clamp(cx - span * 0.5, 0.0, (std::max)(0.0, dim_x - span));
    view_x1_ = (std::min)(dim_x, view_x0_ + span);
    view_y0_ = std::clamp(cy - span * 0.5, 0.0, (std::max)(0.0, dim_y - span));
    view_y1_ = (std::min)(dim_y, view_y0_ + span);

    has_highlight_pixel_ = true;
    highlight_col_ = col;
    highlight_row_ = row;
    highlight_timer_ = 4.0f;
}

void MasterboardApp::init_default_charges_and_regions() {
    if (!dataset_.is_loaded()) return;
    const auto& info = dataset_.info();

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

    // Initialize default geometric L/R comparison if user hasn't created any regions yet
    if (regions_.empty()) {
        apply_preset_lr_halves();
    }

    // Sync coord bar inputs cleanly
    pin_col_input_ = std::clamp(pin_col_input_, 0, info.n_cols - 1);
    pin_row_input_ = std::clamp(pin_row_input_, 0, info.n_rows - 1);
    pin_id_input_  = pin_col_input_ * info.n_rows + pin_row_input_;

    // Auto-enable dead pixel coordinate labels when dead count is small (<= 40)
    show_dead_labels_ = (info.total_dead_pixels > 0 && info.total_dead_pixels <= 40);

    reset_map_view();
    mark_all_dirty();
}

void MasterboardApp::finalize_dataset_load(const std::string& track_path, bool check_sibling_sweep) {
    filtered_dead_indices_.clear();
    dead_per_col_.clear();
    dead_per_row_.clear();
    cached_wc_charges_.clear();

    selected_file_idx_ = -1;
    if (!track_path.empty()) {
        for (int i = 0; i < static_cast<int>(discovered_files_.size()); ++i) {
            if (discovered_files_[i] == track_path) {
                selected_file_idx_ = i;
                break;
            }
        }
        if (selected_file_idx_ < 0) {
            discovered_files_.insert(discovered_files_.begin(), track_path);
            selected_file_idx_ = 0;
        }
    }

    const auto& info = dataset_.info();
    has_sibling_sweep_ = false;
    sibling_sweep_cand_ = JsonDatasetCandidate{};
    if (check_sibling_sweep && info.is_json_source && !info.is_json_sweep && !info.source_path.empty()) {
        JsonDatasetCandidate sw;
        if (detect_sibling_sweep_for_json(info.source_path, sw) && sw.steps.size() > 1) {
            has_sibling_sweep_ = true;
            sibling_sweep_cand_ = std::move(sw);
        }
    }

    if (hooks_.set_window_title) {
        hooks_.set_window_title("Fireview - " + info.filename);
    }
    if (hooks_.gpu_upload_dataset) {
        gpu_active_ = hooks_.gpu_upload_dataset(dataset_);
    } else {
        gpu_active_ = false;
    }

    init_default_charges_and_regions();
    ++plot_reset_gen_;
    ++hist_scale_gen_;
    ++diff_scale_gen_;
    last_hist_q_ = -1;
    last_prof_q_ = -1;

    // Immediately populate caches so any UI rendered later in the same frame sees consistent data
    sync_state_if_needed();

    char buf[320];
    if (info.is_json_source) {
        if (info.is_json_sweep) {
            std::snprintf(buf, sizeof(buf), "Loaded JSON Sweep %s (%d Q steps, %d dead px) in %.1f ms",
                          info.filename.c_str(), info.n_charges, info.total_dead_pixels, info.load_time_ms);
        } else if (has_sibling_sweep_) {
            std::snprintf(buf, sizeof(buf), "Loaded JSON 1Q %s @ %s (%d dead px) | %zu-Q sibling sweep available!",
                          info.filename.c_str(),
                          format_charge(info.charges.empty() ? 0.0 : info.charges[0]).c_str(),
                          info.total_dead_pixels, sibling_sweep_cand_.steps.size());
        } else {
            std::snprintf(buf, sizeof(buf), "Loaded JSON 1Q %s @ %s (%d dead px) in %.1f ms",
                          info.filename.c_str(),
                          format_charge(info.charges.empty() ? 0.0 : info.charges[0]).c_str(),
                          info.total_dead_pixels, info.load_time_ms);
        }
    } else {
        std::snprintf(buf, sizeof(buf), "Loaded %s (%d Q steps, %d always-dead px) in %.1f ms",
                      info.filename.c_str(), info.n_charges, info.total_dead_pixels, info.load_time_ms);
    }
    set_status(buf, false);
}

bool MasterboardApp::load_file(const std::string& path, bool force_rebuild) {
    wait_for_pub_export();
    std::string err;
    if (!dataset_.load(path, force_rebuild, err)) {
        if (!dataset_.is_loaded()) {
            selected_file_idx_ = -1;
            gpu_active_ = false;
            chip_tex_id_ = (ImTextureID)0;
            filtered_dead_indices_.clear();
            dead_per_col_.clear();
            dead_per_row_.clear();
            cached_wc_charges_.clear();
            if (hooks_.gpu_release_dataset) {
                hooks_.gpu_release_dataset();
            }
        }
        set_status("Load error (" + basename_only(path) + "): " + err, true);
        return false;
    }

    finalize_dataset_load(path, true);
    return true;
}

bool MasterboardApp::load_json_candidate(const JsonDatasetCandidate& cand, bool force_rebuild) {
    wait_for_pub_export();
    std::string err;
    if (!dataset_.load_json_candidate(cand, force_rebuild, err)) {
        if (!dataset_.is_loaded()) {
            selected_file_idx_ = -1;
            gpu_active_ = false;
            chip_tex_id_ = (ImTextureID)0;
            filtered_dead_indices_.clear();
            dead_per_col_.clear();
            dead_per_row_.clear();
            cached_wc_charges_.clear();
            if (hooks_.gpu_release_dataset) {
                hooks_.gpu_release_dataset();
            }
        }
        set_status("JSON sweep load error (" + cand.display_label + "): " + err, true);
        return false;
    }

    const bool check_sib = (cand.steps.size() == 1);
    finalize_dataset_load(cand.steps.size() == 1 ? cand.steps[0].json_path : "", check_sib);
    return true;
}

bool MasterboardApp::load_json_files(const std::vector<std::string>& paths, bool force_rebuild) {
    if (paths.empty()) return false;
    if (paths.size() == 1) return load_file(paths[0], force_rebuild);

    wait_for_pub_export();
    std::string err;
    if (!dataset_.load_json_files(paths, force_rebuild, err)) {
        if (!dataset_.is_loaded()) {
            selected_file_idx_ = -1;
            gpu_active_ = false;
            chip_tex_id_ = (ImTextureID)0;
            filtered_dead_indices_.clear();
            dead_per_col_.clear();
            dead_per_row_.clear();
            cached_wc_charges_.clear();
            if (hooks_.gpu_release_dataset) {
                hooks_.gpu_release_dataset();
            }
        }
        set_status("Multi-JSON load error: " + err, true);
        return false;
    }
    finalize_dataset_load("", false);
    return true;
}

void MasterboardApp::open_json_directory(const std::string& dir_path) {
    if (dir_path.empty()) return;
    auto cands = scan_directory_for_json_datasets(dir_path);
    if (cands.empty()) {
        set_status("No YARR MeanTotMap / Histo2d JSON files found in: " + basename_only(dir_path), true);
        return;
    }
    json_picker_dir_ = dir_path;
    json_picker_candidates_ = std::move(cands);
    json_picker_filter_buf_[0] = '\0';
    json_picker_selected_idx_ = 0;

    if (json_picker_candidates_.size() == 1) {
        load_json_candidate(json_picker_candidates_[0], false);
    } else {
        json_picker_request_open_ = true;
        char msg[192];
        std::snprintf(msg, sizeof(msg), "Found %zu chip datasets in %s — select one to load.",
                      json_picker_candidates_.size(), basename_only(dir_path).c_str());
        set_status(msg, false);
    }
}

void MasterboardApp::on_file_dropped(const std::string& path) {
    on_paths_dropped({path});
}

void MasterboardApp::on_paths_dropped(const std::vector<std::string>& paths) {
    if (paths.empty()) return;

    auto is_dir = [](const std::string& p) -> bool {
        std::error_code ec;
#ifdef _WIN32
        return std::filesystem::is_directory(std::filesystem::path(utf8_to_wide_path(p)), ec);
#else
        return std::filesystem::is_directory(std::filesystem::path(p), ec);
#endif
    };
    auto is_json = [](const std::string& p) -> bool {
        if (p.size() < 5) return false;
        std::string ext = p.substr(p.size() - 5);
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return ext == ".json";
    };

    if (paths.size() == 1) {
        if (is_dir(paths[0])) {
            open_json_directory(paths[0]);
        } else {
            load_file(paths[0], false);
        }
        return;
    }

    // Multiple dropped/selected paths: collect all JSON files and assemble a sweep
    std::vector<std::string> jsons;
    for (const auto& p : paths) {
        if (is_dir(p)) {
            open_json_directory(p);
            return;
        }
        if (is_json(p)) jsons.push_back(p);
    }
    if (jsons.size() > 1) {
        load_json_files(jsons, false);
    } else {
        load_file(paths[0], false);
    }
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
    reg.name = name.empty() ? ("ROI " + std::to_string(reg.id)) : name;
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
    selected_region_id_ = reg.id;

    const float* next_c = kRegionPalette[regions_.size() % kRegionPaletteCount];
    std::memcpy(new_reg_color_, next_c, sizeof(new_reg_color_));

    mark_regions_dirty();
}

void MasterboardApp::remove_region_by_index(int idx) {
    if (idx < 0 || idx >= static_cast<int>(regions_.size())) return;
    std::string removed_name = regions_[idx].name;
    int removed_id = regions_[idx].id;
    regions_.erase(regions_.begin() + idx);
    if (multi_q_target_reg_id_ == removed_id) multi_q_target_reg_id_ = -1;
    if (diff_reg_a_id_ == removed_id) diff_reg_a_id_ = -1;
    if (diff_reg_b_id_ == removed_id) diff_reg_b_id_ = -1;
    if (selected_region_id_ == removed_id) {
        selected_region_id_ = regions_.empty() ? -1 : regions_.back().id;
    }
    mark_regions_dirty();
    set_status("Removed region: " + removed_name, false);
}

void MasterboardApp::remove_region_by_id(int id) {
    int idx = find_region_index_by_id(id);
    if (idx >= 0) {
        remove_region_by_index(idx);
    }
}

void MasterboardApp::pin_pixel(int col, int row) {
    int n_cols = dataset_.is_loaded() ? dataset_.info().n_cols : 400;
    int n_rows = dataset_.is_loaded() ? dataset_.info().n_rows : 384;
    col = std::clamp(col, 0, n_cols - 1);
    row = std::clamp(row, 0, n_rows - 1);

    pin_col_input_ = col;
    pin_row_input_ = row;
    pin_id_input_  = col * n_rows + row;

    for (const auto& p : pinned_pixels_) {
        if (p.col == col && p.row == row) {
            return;
        }
    }

    PixelPin pin;
    pin.col = col;
    pin.row = row;
    pin.pix_id = col * n_rows + row;
    const float* c = kPixelPalette[pinned_pixels_.size() % kPixelPaletteCount];
    std::memcpy(pin.color, c, sizeof(pin.color));
    char buf[48];
    std::snprintf(buf, sizeof(buf), "(%d,%d)", col, row);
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

void MasterboardApp::apply_preset_lr_halves() {
    regions_.clear();
    selected_region_id_ = -1;
    int max_c = dataset_.is_loaded() ? (dataset_.info().n_cols - 1) : 399;
    int max_r = dataset_.is_loaded() ? (dataset_.info().n_rows - 1) : 383;
    int split = (std::min)(199, max_c / 2);
    char lbl_a[48], lbl_b[48];
    std::snprintf(lbl_a, sizeof(lbl_a), "Left Half (C0-%d)", split);
    add_region(lbl_a, 0, split, 0, max_r, kRegionPalette[0]);
    if (split + 1 <= max_c) {
        std::snprintf(lbl_b, sizeof(lbl_b), "Right Half (C%d-%d)", split + 1, max_c);
        add_region(lbl_b, split + 1, max_c, 0, max_r, kRegionPalette[1]);
    }
    diff_reg_a_id_ = !regions_.empty() ? regions_[0].id : -1;
    diff_reg_b_id_ = (regions_.size() >= 2) ? regions_[1].id : -1;
    ++diff_scale_gen_;
}

void MasterboardApp::apply_preset_tb_halves() {
    regions_.clear();
    selected_region_id_ = -1;
    int max_c = dataset_.is_loaded() ? (dataset_.info().n_cols - 1) : 399;
    int max_r = dataset_.is_loaded() ? (dataset_.info().n_rows - 1) : 383;
    int split = (std::min)(191, max_r / 2);
    char lbl_a[48], lbl_b[48];
    std::snprintf(lbl_a, sizeof(lbl_a), "Top Half (R0-%d)", split);
    add_region(lbl_a, 0, max_c, 0, split, kRegionPalette[0]);
    if (split + 1 <= max_r) {
        std::snprintf(lbl_b, sizeof(lbl_b), "Bottom Half (R%d-%d)", split + 1, max_r);
        add_region(lbl_b, 0, max_c, split + 1, max_r, kRegionPalette[1]);
    }
    diff_reg_a_id_ = !regions_.empty() ? regions_[0].id : -1;
    diff_reg_b_id_ = (regions_.size() >= 2) ? regions_[1].id : -1;
    ++diff_scale_gen_;
}

void MasterboardApp::apply_preset_quadrants() {
    regions_.clear();
    selected_region_id_ = -1;
    int max_c = dataset_.is_loaded() ? (dataset_.info().n_cols - 1) : 399;
    int max_r = dataset_.is_loaded() ? (dataset_.info().n_rows - 1) : 383;
    int sc = (std::min)(199, max_c / 2);
    int sr = (std::min)(191, max_r / 2);
    add_region("Q1 Top-Left",  0,      sc,    0,      sr,    kRegionPalette[0]);
    if (sc + 1 <= max_c)
        add_region("Q2 Top-Right", sc + 1, max_c, 0,      sr,    kRegionPalette[1]);
    if (sr + 1 <= max_r)
        add_region("Q3 Bot-Left",  0,      sc,    sr + 1, max_r, kRegionPalette[2]);
    if (sc + 1 <= max_c && sr + 1 <= max_r)
        add_region("Q4 Bot-Right", sc + 1, max_c, sr + 1, max_r, kRegionPalette[3]);
    diff_reg_a_id_ = !regions_.empty() ? regions_[0].id : -1;
    diff_reg_b_id_ = (regions_.size() >= 2) ? regions_[1].id : -1;
    ++diff_scale_gen_;
}

void MasterboardApp::open_file_via_dialog() {
    if (pub_export_running_.load()) return;
    if (hooks_.open_files_dialog) {
        auto chosen = hooks_.open_files_dialog();
        if (!chosen.empty()) {
            on_paths_dropped(chosen);
        }
        return;
    }
    if (hooks_.open_root_dialog) {
        std::string chosen = hooks_.open_root_dialog();
        if (!chosen.empty()) {
            load_file(chosen, false);
        }
    }
}

void MasterboardApp::open_json_folder_via_dialog() {
    if (pub_export_running_.load()) return;
    const std::string init_dir = !json_picker_dir_.empty() ? json_picker_dir_ : app_dir_;
    if (hooks_.open_json_folder_dialog) {
        std::string chosen = hooks_.open_json_folder_dialog(init_dir);
        if (!chosen.empty()) {
            open_json_directory(chosen);
        }
    } else if (hooks_.pick_folder_dialog) {
        std::string chosen = hooks_.pick_folder_dialog(init_dir);
        if (!chosen.empty()) {
            open_json_directory(chosen);
        }
    }
}

void MasterboardApp::render_json_picker_modal() {
    if (json_picker_request_open_) {
        ImGui::OpenPopup("YARR JSON Dataset Picker");
        json_picker_request_open_ = false;
        json_picker_open_ = true;
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(760.0f * dpi_scale_, 470.0f * dpi_scale_), ImGuiCond_Appearing);

    if (ImGui::BeginPopupModal("YARR JSON Dataset Picker", &json_picker_open_, ImGuiWindowFlags_NoCollapse)) {
        ImGui::TextDisabled("Folder: %s", json_picker_dir_.c_str());
        ImGui::SetNextItemWidth(280.0f * dpi_scale_);
        ImGui::InputTextWithHint("##JsonFilter", "Filter by module, chip ID, ring (R0 / R0.5)...",
                                 json_picker_filter_buf_, sizeof(json_picker_filter_buf_));
        ImGui::SameLine();
        ImGui::TextDisabled("%zu chip dataset(s)", json_picker_candidates_.size());
        ImGui::Separator();

        std::string flt = json_picker_filter_buf_;
        for (char& c : flt) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

        const ImVec4 sweep_col = dark_mode_ ? ImVec4(0.36f, 0.78f, 0.54f, 1.0f) : ImVec4(0.08f, 0.50f, 0.25f, 1.0f);
        const ImVec4 oneq_col  = dark_mode_ ? ImVec4(0.60f, 0.75f, 0.92f, 1.0f) : ImVec4(0.11f, 0.37f, 0.62f, 1.0f);

        int to_load_idx = -1;
        bool selected_visible = false;
        const bool export_busy = pub_export_running_.load();
        push_mono_font();
        const float tbl_h = (std::max)(180.0f * dpi_scale_, ImGui::GetContentRegionAvail().y - 38.0f * dpi_scale_);
        if (ImGui::BeginTable("##JsonCandTbl", 6,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable |
                              ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, tbl_h))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Mode",    ImGuiTableColumnFlags_WidthFixed, 68.0f * dpi_scale_);
            ImGui::TableSetupColumn("Module",  ImGuiTableColumnFlags_WidthStretch, 1.2f);
            ImGui::TableSetupColumn("Ring",    ImGuiTableColumnFlags_WidthFixed, 48.0f * dpi_scale_);
            ImGui::TableSetupColumn("Chip ID", ImGuiTableColumnFlags_WidthFixed, 82.0f * dpi_scale_);
            ImGui::TableSetupColumn("Steps",   ImGuiTableColumnFlags_WidthFixed, 54.0f * dpi_scale_);
            ImGui::TableSetupColumn("Charge Range", ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableHeadersRow();

            for (int i = 0; i < static_cast<int>(json_picker_candidates_.size()); ++i) {
                const auto& c = json_picker_candidates_[i];
                if (!flt.empty()) {
                    std::string hay = c.display_label + " " + c.module_sn + " " + c.chip_id + " " + c.ring_type;
                    for (char& ch : hay) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                    if (hay.find(flt) == std::string::npos) continue;
                }

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                const bool sel = (i == json_picker_selected_idx_);
                if (sel) selected_visible = true;
                char row_id[48];
                std::snprintf(row_id, sizeof(row_id), "%s##jc%d", c.is_sweep() ? "SWEEP" : "1-Q", i);
                ImGui::PushStyleColor(ImGuiCol_Text, c.is_sweep() ? sweep_col : oneq_col);
                if (ImGui::Selectable(row_id, sel, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick)) {
                    json_picker_selected_idx_ = i;
                    selected_visible = true;
                    if (!export_busy && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                        to_load_idx = i;
                    }
                }
                ImGui::PopStyleColor();

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(c.module_sn.empty() ? "(Standalone)" : c.module_sn.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(c.ring_type.empty() ? "--" : c.ring_type.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(c.chip_id.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%zu", c.steps.size());
                ImGui::TableNextColumn();
                if (c.steps.size() == 1) {
                    ImGui::Text("%s", format_charge(c.steps[0].charge_e).c_str());
                } else if (!c.steps.empty()) {
                    ImGui::Text("%s .. %s",
                                format_charge(c.steps.front().charge_e).c_str(),
                                format_charge(c.steps.back().charge_e).c_str());
                }
            }
            ImGui::EndTable();
        }
        pop_mono_font();

        ImGui::Spacing();
        const bool can_load = (selected_visible &&
                               json_picker_selected_idx_ >= 0 &&
                               json_picker_selected_idx_ < static_cast<int>(json_picker_candidates_.size()) &&
                               !export_busy);
        ImGui::BeginDisabled(!can_load);
        if (ImGui::Button("Load Selected Dataset", ImVec2(170.0f * dpi_scale_, 0.0f))) {
            to_load_idx = json_picker_selected_idx_;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Close", ImVec2(90.0f * dpi_scale_, 0.0f))) {
            json_picker_open_ = false;
            ImGui::CloseCurrentPopup();
        }

        if (to_load_idx >= 0 && to_load_idx < static_cast<int>(json_picker_candidates_.size())) {
            const JsonDatasetCandidate chosen = json_picker_candidates_[to_load_idx];
            json_picker_open_ = false;
            ImGui::CloseCurrentPopup();
            load_json_candidate(chosen, false);
        }
        ImGui::EndPopup();
    }
}

void MasterboardApp::export_comparison_csv() {
    if (!dataset_.is_loaded() || !hooks_.save_file_dialog) return;
    std::string def_name = dataset_.info().filename + "_comparison.csv";
    std::string out_path = hooks_.save_file_dialog(def_name, "CSV File (*.csv)", "csv");
    if (out_path.empty()) return;
    std::string csv = dataset_.generate_csv(cached_reg_bundle_, cached_pixel_reports_, data_mode_, include_zero_);
#ifdef _WIN32
    std::ofstream ofs(std::filesystem::path(utf8_to_wide_path(out_path)), std::ios::binary);
#else
    std::ofstream ofs(out_path, std::ios::binary);
#endif
    if (ofs) {
        ofs.write(csv.data(), static_cast<std::streamsize>(csv.size()));
        ofs.flush();
        if (ofs.good()) {
            set_status("Saved CSV: " + basename_only(out_path), false);
        } else {
            set_status("I/O error while writing CSV: " + out_path, true);
        }
    } else {
        set_status("Failed to write CSV: " + out_path, true);
    }
}

void MasterboardApp::export_dead_pixels_csv() {
    if (!dataset_.is_loaded() || !hooks_.save_file_dialog) return;
    std::string def_name = dataset_.info().filename + "_always_dead.csv";
    std::string out_path = hooks_.save_file_dialog(def_name, "CSV File (*.csv)", "csv");
    if (out_path.empty()) return;

    const auto& dead = dataset_.dead_pixels();
#ifdef _WIN32
    std::ofstream ofs(std::filesystem::path(utf8_to_wide_path(out_path)), std::ios::binary);
#else
    std::ofstream ofs(out_path, std::ios::binary);
#endif
    if (ofs) {
        ofs << "pix_id,col,row\n";
        for (const auto& dp : dead) {
            ofs << dp.pix_id << "," << dp.col << "," << dp.row << "\n";
        }
        ofs.flush();
        if (ofs.good()) {
            char msg[160];
            std::snprintf(msg, sizeof(msg), "Saved %d always-dead pixels to %s",
                          static_cast<int>(dead.size()), basename_only(out_path).c_str());
            set_status(msg, false);
        } else {
            set_status("I/O error while writing dead pixel CSV: " + out_path, true);
        }
    } else {
        set_status("Failed to write dead pixel CSV: " + out_path, true);
    }
}

void MasterboardApp::handle_global_shortcuts() {
    const ImGuiIO& io = ImGui::GetIO();

    // Ctrl+O / Ctrl+Shift+O: Open file or JSON sweep folder dialog (safe even when not typing)
    if (io.KeyCtrl && !io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_O, false)) {
        if (io.KeyShift) open_json_folder_via_dialog();
        else open_file_via_dialog();
        return;
    }

    if (io.WantTextInput || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) return;

    // Ctrl+Z: Undo / remove most recently added region
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Z, false)) {
        if (!regions_.empty()) {
            remove_region_by_index(static_cast<int>(regions_.size()) - 1);
        }
        return;
    }

    // Delete: remove currently selected or last-drawn region
    if (ImGui::IsKeyPressed(ImGuiKey_Delete, false)) {
        if (!regions_.empty()) {
            int idx = find_region_index_by_id(selected_region_id_);
            if (idx < 0) {
                idx = static_cast<int>(regions_.size()) - 1;
            }
            remove_region_by_index(idx);
        }
    }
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

    // Fast path: DirectX 11 Compute Shader 5.0 directly from VRAM-resident cubes (zero CPU loop, zero PCIe copy)
    if (gpu_active_ && hooks_.gpu_render_chip_map) {
        ImTextureID gpu_tex = (ImTextureID)0;
        int gw = 0, gh = 0;
        float gvmin = 0.0f, gvmax = 15.0f;
        double gms = 0.0;
        const int active_ref_col = show_ref_col_ ? ref_col_ : -1;
        if (hooks_.gpu_render_chip_map(
                static_cast<int>(map_layer_), charge_idx_, data_mode_, colormap_,
                include_zero_, swap_axes_, fixed_scale_, dark_mode_, active_ref_col,
                gpu_tex, gw, gh, gvmin, gvmax, gms)) {
            chip_tex_id_ = gpu_tex;
            tex_w_ = gw;
            tex_h_ = gh;
            tex_vmin_ = gvmin;
            tex_vmax_ = gvmax;
            last_gpu_ms_ = gms;
            dirty_texture_ = false;
            return;
        }
        gpu_active_ = false;
    }

    tex_w_ = swap_axes_ ? n_cols : n_rows;
    tex_h_ = swap_axes_ ? n_rows : n_cols;
    tex_rgba_.resize(static_cast<size_t>(tex_w_) * static_cast<size_t>(tex_h_));

    const ColormapLUT& lut = get_colormap_lut(colormap_);
    const uint32_t col_nan  = dark_mode_ ? ColormapLUT::pack_rgba(32, 32, 35, 255)
                                         : ColormapLUT::pack_rgba(220, 220, 224, 255);
    const uint32_t col_zero = dark_mode_ ? ColormapLUT::pack_rgba(20, 20, 22, 255)
                                         : ColormapLUT::pack_rgba(235, 235, 238, 255);
    const uint32_t col_dead = ColormapLUT::pack_rgba(217, 43, 43, 255); // #D92B2B

    if (map_layer_ == MapLayer::ToT) {
        const float* ptr = dataset_.chip_map_ptr(charge_idx_, data_mode_);
        float vmin = 0.0f;
        float vmax = 15.0f;
        if (!fixed_scale_ && ptr) {
            float lo = std::numeric_limits<float>::infinity();
            float hi = -std::numeric_limits<float>::infinity();
            for (int i = 0; i < info.total_pixels; ++i) {
                float v = ptr[i];
                if (std::isfinite(v) && ((include_zero_ && v >= 0.0f) || v > 0.0f)) {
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
        const float inv_span = (vmax > vmin + 1e-4f) ? (255.0f / (vmax - vmin)) : 0.0f;

        for (int ty = 0; ty < tex_h_; ++ty) {
            for (int tx = 0; tx < tex_w_; ++tx) {
                int col = swap_axes_ ? tx : (n_cols - 1 - ty);
                int row = swap_axes_ ? (n_rows - 1 - ty) : tx;
                float v = ptr ? ptr[col * n_rows + row] : std::numeric_limits<float>::quiet_NaN();
                uint32_t px = col_nan;
                if (std::isfinite(v)) {
                    if ((!include_zero_ && v <= 0.0f) || v < 0.0f) {
                        px = col_zero;
                    } else {
                        int idx = static_cast<int>(std::clamp((v - vmin) * inv_span, 0.0f, 255.0f) + 0.5f);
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
                if (std::isfinite(v) && v >= 0.0f) {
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
        const float inv_span = (vmax > vmin + 1e-4f) ? (255.0f / (vmax - vmin)) : 0.0f;

        for (int ty = 0; ty < tex_h_; ++ty) {
            for (int tx = 0; tx < tex_w_; ++tx) {
                int col = swap_axes_ ? tx : (n_cols - 1 - ty);
                int row = swap_axes_ ? (n_rows - 1 - ty) : tx;
                float v = ptr ? ptr[col * n_rows + row] : std::numeric_limits<float>::quiet_NaN();
                uint32_t px = col_dead;
                if (std::isfinite(v) && v >= 0.0f) {
                    int idx = static_cast<int>(std::clamp((v - vmin) * inv_span, 0.0f, 255.0f) + 0.5f);
                    idx = std::clamp(idx, 0, 255);
                    px = lut.rgba[idx];
                }
                tex_rgba_[static_cast<size_t>(ty) * tex_w_ + tx] = px;
            }
        }
    } else {
        // MapLayer::DeadPixels — neutral lab-grid background; crisp vector markers rendered on top
        const uint8_t* mask = dataset_.dead_mask_ptr();
        tex_vmin_ = 0.0f;
        tex_vmax_ = 1.0f;

        const uint32_t bg_base  = dark_mode_ ? ColormapLUT::pack_rgba(26, 27, 30, 255)
                                             : ColormapLUT::pack_rgba(244, 245, 247, 255);
        const uint32_t bg_grid  = dark_mode_ ? ColormapLUT::pack_rgba(40, 42, 47, 255)
                                             : ColormapLUT::pack_rgba(220, 223, 228, 255);
        const uint32_t bg_ref   = dark_mode_ ? ColormapLUT::pack_rgba(58, 62, 70, 255)
                                             : ColormapLUT::pack_rgba(195, 200, 208, 255);

        for (int ty = 0; ty < tex_h_; ++ty) {
            for (int tx = 0; tx < tex_w_; ++tx) {
                int col = swap_axes_ ? tx : (n_cols - 1 - ty);
                int row = swap_axes_ ? (n_rows - 1 - ty) : tx;
                uint8_t is_dead = mask ? mask[col * n_rows + row] : 0;
                uint32_t px = bg_base;
                if (is_dead) {
                    px = col_dead;
                } else if (show_ref_col_ && col == ref_col_) {
                    px = bg_ref;
                } else if ((col % 50 == 0) || (row % 48 == 0)) {
                    px = bg_grid;
                }
                tex_rgba_[static_cast<size_t>(ty) * tex_w_ + tx] = px;
            }
        }
    }

    if (hooks_.upload_chip_texture) {
        chip_tex_id_ = hooks_.upload_chip_texture(tex_rgba_.data(), tex_w_, tex_h_);
    }
    dirty_texture_ = false;
}

void MasterboardApp::refresh_active_charge_caches(bool update_wc, bool update_reg) {
    const auto& info = dataset_.info();
    const std::vector<int> new_charges = cached_eff_charges_;

    // 1. Incrementally update Whole Chip at_charges using its OWN charge_idx tags (never borrows reg_bundle)
    if (update_wc && static_cast<int>(cached_whole_chip_.full_curve.size()) == info.n_charges) {
        std::vector<DetailedChargeStats> old_wc = std::move(cached_whole_chip_.at_charges);
        auto find_old_wc_slot = [&](int q_idx) -> int {
            for (int i = 0; i < static_cast<int>(old_wc.size()); ++i) {
                if (old_wc[static_cast<size_t>(i)].summary.charge_idx == q_idx) return i;
            }
            return -1;
        };
        std::vector<DetailedChargeStats> new_wc_at(new_charges.size());
        for (size_t qi = 0; qi < new_charges.size(); ++qi) {
            const int k = new_charges[qi];
            if (k == charge_idx_) {
                new_wc_at[qi] = cached_chip_summary_;
            } else {
                const int old_s = find_old_wc_slot(k);
                if (old_s >= 0) {
                    new_wc_at[qi] = std::move(old_wc[static_cast<size_t>(old_s)]);
                } else {
                    new_wc_at[qi] = dataset_.compute_chip_summary(k, data_mode_, include_zero_);
                }
            }
        }
        cached_whole_chip_.at_charges = std::move(new_wc_at);
        cached_wc_charges_ = new_charges;
    }

    if (!update_reg) return;

    const std::vector<int> old_reg_charges = cached_reg_bundle_.charge_indices;
    auto find_old_reg_slot = [&](int q_idx) -> int {
        for (int i = 0; i < static_cast<int>(old_reg_charges.size()); ++i) {
            if (old_reg_charges[i] == q_idx) return i;
        }
        return -1;
    };

    // 2. Incrementally update each visible region's at_charges (compute ONLY newly-needed slices in parallel)
    const size_t n_reg = cached_reg_bundle_.regions.size();
    struct SliceTask {
        size_t ri;
        size_t qi;
        int charge_idx;
    };
    std::vector<SliceTask> missing_tasks;
    std::vector<std::vector<DetailedChargeStats>> new_reg_at(n_reg);

    for (size_t ri = 0; ri < n_reg; ++ri) {
        auto& rr = cached_reg_bundle_.regions[ri];
        new_reg_at[ri].resize(new_charges.size());
        for (size_t qi = 0; qi < new_charges.size(); ++qi) {
            const int k = new_charges[qi];
            const int old_s = find_old_reg_slot(k);
            if (old_s >= 0 && static_cast<size_t>(old_s) < rr.at_charges.size()) {
                new_reg_at[ri][qi] = std::move(rr.at_charges[static_cast<size_t>(old_s)]);
            } else {
                missing_tasks.push_back({ri, qi, k});
            }
        }
    }

    if (!missing_tasks.empty()) {
        ThreadPool::instance().parallel_for(0u, missing_tasks.size(), [&](size_t ti) {
            const auto& t = missing_tasks[ti];
            new_reg_at[t.ri][t.qi] = dataset_.compute_region_detailed_slice(
                cached_reg_bundle_.regions[t.ri].region, t.charge_idx, data_mode_, include_zero_);
        }, 1u);
    }

    for (size_t ri = 0; ri < n_reg; ++ri) {
        cached_reg_bundle_.regions[ri].at_charges = std::move(new_reg_at[ri]);
    }
    cached_reg_bundle_.charge_indices = new_charges;

    // 3. Rebuild lightweight pairwise differences table
    cached_reg_bundle_.pairwise.clear();
    if (n_reg >= 2 && !new_charges.empty()) {
        cached_reg_bundle_.pairwise.reserve(new_charges.size() * (n_reg * (n_reg - 1) / 2));
        for (size_t qi = 0; qi < new_charges.size(); ++qi) {
            const int k = new_charges[qi];
            const double q = info.charges[static_cast<size_t>(k)];
            for (size_t i = 0; i < n_reg; ++i) {
                const ChargeStatPoint& sa = cached_reg_bundle_.regions[i].at_charges[qi].summary;
                for (size_t j = i + 1; j < n_reg; ++j) {
                    const ChargeStatPoint& sb = cached_reg_bundle_.regions[j].at_charges[qi].summary;
                    PairwiseDiff pd{};
                    pd.charge_idx = k;
                    pd.charge = q;
                    pd.idx_a = static_cast<int>(i);
                    pd.idx_b = static_cast<int>(j);
                    pd.name_a = cached_reg_bundle_.regions[i].region.name;
                    pd.name_b = cached_reg_bundle_.regions[j].region.name;
                    if (sa.has_value && sb.has_value) {
                        pd.valid = true;
                        pd.mean_a = sa.mean;
                        pd.mean_b = sb.mean;
                        pd.delta = sb.mean - sa.mean;
                        dataset_.compute_pairwise_delta_se(
                            cached_reg_bundle_.regions[i].region,
                            cached_reg_bundle_.regions[j].region,
                            k, data_mode_, include_zero_,
                            sa, sb,
                            pd.delta_se, pd.delta_se_valid, pd.overlapping);
                        if (std::fabs(sa.mean) > 1e-12) {
                            pd.ratio_valid = true;
                            pd.ratio = sb.mean / sa.mean;
                            pd.pct_offset = (pd.ratio - 1.0) * 100.0;
                        }
                    }
                    cached_reg_bundle_.pairwise.push_back(pd);
                }
            }
        }
    }
}

void MasterboardApp::sync_state_if_needed() {
    if (!dataset_.is_loaded()) return;
    const auto& info = dataset_.info();

    if (dirty_texture_) {
        rebuild_chip_texture();
    }

    if (dirty_chip_stats_) {
        cached_chip_summary_ = dataset_.compute_chip_summary(charge_idx_, data_mode_, include_zero_);
        dirty_chip_stats_ = false;
    }

    if (dirty_whole_chip_ || dirty_regions_ || dirty_active_charge_ || dirty_pixels_) {
        cached_eff_charges_ = build_effective_charge_indices();
    }

    const bool did_full_wc = dirty_whole_chip_;
    const bool did_full_reg = dirty_regions_;

    if (dirty_whole_chip_) {
        RegionDef wc;
        wc.id = 0;
        wc.name = "Whole Chip";
        wc.col_min = 0;
        wc.col_max = info.n_cols - 1;
        wc.row_min = 0;
        wc.row_max = info.n_rows - 1;
        wc.visible = true;
        auto bundle = dataset_.compare_regions({wc}, cached_eff_charges_, data_mode_, include_zero_);
        if (!bundle.regions.empty()) {
            cached_whole_chip_ = std::move(bundle.regions[0]);
            cached_wc_charges_ = cached_eff_charges_;
        } else {
            cached_whole_chip_ = RegionResult{};
            cached_wc_charges_.clear();
        }
        dirty_whole_chip_ = false;
    }

    if (dirty_regions_) {
        auto vis = visible_regions();
        cached_reg_bundle_ = dataset_.compare_regions(vis, cached_eff_charges_, data_mode_, include_zero_);
        dirty_regions_ = false;
    }

    if (dirty_active_charge_) {
        if (!did_full_wc || !did_full_reg) {
            refresh_active_charge_caches(!did_full_wc, !did_full_reg);
        }
        dirty_active_charge_ = false;
    }

    if (dirty_pixels_) {
        cached_pixel_reports_ = dataset_.inspect_pixels_cached(
            pinned_pixels_, cached_eff_charges_, cached_whole_chip_, cached_reg_bundle_, data_mode_);
        dirty_pixels_ = false;
    }

    if (dirty_dead_hist_) {
        dead_per_col_.assign(static_cast<size_t>(info.n_cols), 0.0);
        dead_per_row_.assign(static_cast<size_t>(info.n_rows), 0.0);
        const auto& dead = dataset_.dead_pixels();
        for (const auto& dp : dead) {
            if (dp.col >= 0 && dp.col < info.n_cols) dead_per_col_[dp.col] += 1.0;
            if (dp.row >= 0 && dp.row < info.n_rows) dead_per_row_[dp.row] += 1.0;
        }
        dirty_dead_hist_ = false;
        dirty_reg_dead_ = true;
    }

    if (dirty_reg_dead_) {
        const auto& dead = dataset_.dead_pixels();
        cached_all_reg_dead_.assign(regions_.size(), 0);
        for (size_t ri = 0; ri < regions_.size(); ++ri) {
            const auto& reg = regions_[ri];
            int cnt = 0;
            for (const auto& dp : dead) {
                if (dp.col >= reg.col_min && dp.col <= reg.col_max &&
                    dp.row >= reg.row_min && dp.row <= reg.row_max) {
                    ++cnt;
                }
            }
            cached_all_reg_dead_[ri] = cnt;
        }
        dirty_reg_dead_ = false;
    }

    if (dirty_dead_filter_) {
        filtered_dead_indices_.clear();
        const auto& dead = dataset_.dead_pixels();
        std::string query = to_lower_copy(dead_filter_buf_);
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
    // Poll async publication export completion
    if (pub_export_done_.exchange(false)) {
        if (pub_export_thread_.joinable()) {
            pub_export_thread_.join();
        }
        {
            std::lock_guard<std::mutex> lk(pub_export_mtx_);
            last_pub_result_ = std::move(pending_pub_result_);
            last_pub_output_dir_ = std::move(pending_pub_out_dir_);
        }
        has_pub_result_ = true;
        if (last_pub_result_.ok) {
            char msg[192];
            std::snprintf(msg, sizeof(msg), "Exported %d file(s) in %.1f ms",
                          last_pub_result_.files_written, last_pub_result_.elapsed_ms);
            set_status(msg, false);
        } else {
            set_status("Figure export failed: " + last_pub_result_.error_msg, true);
        }
    }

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
    if (highlight_timer_ > 0.0f) {
        highlight_timer_ -= dt_sec;
        if (highlight_timer_ <= 0.0f) {
            highlight_timer_ = 0.0f;
            has_highlight_pixel_ = false;
        }
    }

    handle_global_shortcuts();
    sync_state_if_needed();

    // 1. Classic Native Top Menu Bar
    float menu_h = render_main_menu_bar();

    // 2. Full-viewport workstation root directly below menu bar
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x, vp->Pos.y + menu_h));
    ImGui::SetNextWindowSize(ImVec2(vp->Size.x, (std::max)(100.0f, vp->Size.y - menu_h)));

    ImGuiWindowFlags root_flags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4.0f, 4.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f, 4.0f));
    ImGui::Begin("##WorkstationRoot", nullptr, root_flags);
    ImGui::PopStyleVar(2);

    // Compact single-row Instrument Toolbar
    render_toolbar();

    // Middle Split: Left 2D Chip Map + Right Workbench
    const float status_bar_h = 24.0f * dpi_scale_;
    ImVec2 avail = ImGui::GetContentRegionAvail();
    float body_h = (std::max)(180.0f * dpi_scale_, avail.y - status_bar_h - 4.0f * dpi_scale_);
    float left_w = std::floor(avail.x * 0.51f);
    float right_w = avail.x - left_w - 4.0f * dpi_scale_;

    render_left_chip_panel(left_w, body_h);
    ImGui::SameLine(0.0f, 4.0f);
    render_right_workbench(right_w, body_h);

    // Full-width 24px Bottom Status Bar
    render_status_bar();

    render_json_picker_modal();

    ImGui::End();
}

float MasterboardApp::render_main_menu_bar() {
    float menu_h = ImGui::GetFrameHeight();
    if (ImGui::BeginMainMenuBar()) {
        menu_h = ImGui::GetWindowSize().y;

        if (ImGui::BeginMenu("File")) {
            const bool export_busy = pub_export_running_.load();
            if (ImGui::MenuItem("Open .root / .json / .itkbin...", "Ctrl+O", false, !export_busy)) {
                open_file_via_dialog();
            }
            if (ImGui::MenuItem("Open JSON Sweep / Module Folder...", "Ctrl+Shift+O", false, !export_busy)) {
                open_json_folder_via_dialog();
            }
            if (!json_picker_candidates_.empty()) {
                if (ImGui::MenuItem("Browse Folder Chips...", nullptr, false, !export_busy)) {
                    json_picker_request_open_ = true;
                }
            }
            if (ImGui::BeginMenu("Detected Files", !discovered_files_.empty() && !export_busy)) {
                for (int i = 0; i < static_cast<int>(discovered_files_.size()); ++i) {
                    bool cur = (i == selected_file_idx_);
                    std::string lbl = basename_only(discovered_files_[i]) + "##mf" + std::to_string(i);
                    if (ImGui::MenuItem(lbl.c_str(), nullptr, cur)) {
                        load_file(discovered_files_[i], false);
                    }
                }
                ImGui::EndMenu();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Export Figures & Tables...", nullptr, false, dataset_.is_loaded())) {
                request_focus_pub_tab_ = true;
            }
            if (ImGui::MenuItem("Export Comparison CSV...", nullptr, false, dataset_.is_loaded())) {
                export_comparison_csv();
            }
            if (ImGui::MenuItem("Export Dead Pixels CSV...", nullptr, false, dataset_.is_loaded())) {
                export_dead_pixels_csv();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Quit", "Alt+F4")) {
                if (hooks_.request_quit) hooks_.request_quit();
            }
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("View")) {
            if (ImGui::MenuItem("Dark Graphite Theme", nullptr, dark_mode_)) {
                apply_theme(true);
                dirty_texture_ = true;
            }
            if (ImGui::MenuItem("Lab Light Theme", nullptr, !dark_mode_)) {
                apply_theme(false);
                dirty_texture_ = true;
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Swap Axes (Row / Col)", nullptr, !swap_axes_)) {
                swap_axes_ = !swap_axes_;
                reset_map_view();
                dirty_texture_ = true;
            }
            if (ImGui::MenuItem("Fixed 0-15 BC Scale", nullptr, fixed_scale_)) {
                fixed_scale_ = !fixed_scale_;
                dirty_texture_ = true;
            }
            if (ImGui::MenuItem("Overlay Always-Dead Pixels", nullptr, show_dead_overlay_)) {
                show_dead_overlay_ = !show_dead_overlay_;
            }
            if (ImGui::MenuItem("Dead Pixel Labels", nullptr, show_dead_labels_)) {
                show_dead_labels_ = !show_dead_labels_;
            }
            if (ImGui::MenuItem("Show Reference Column Guide", nullptr, show_ref_col_)) {
                show_ref_col_ = !show_ref_col_;
                dirty_texture_ = true;
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Reset Map Zoom")) {
                reset_map_view();
            }
            if (ImGui::MenuItem("Reset All Plot Scales")) {
                ++plot_reset_gen_;
            }
            if (ImGui::BeginMenu("Plot Height")) {
                if (ImGui::MenuItem("Compact (0.75x)", nullptr, std::fabs(plot_height_scale_ - 0.75f) < 0.01f)) {
                    plot_height_scale_ = 0.75f;
                }
                if (ImGui::MenuItem("Standard (1.0x)", nullptr, std::fabs(plot_height_scale_ - 1.0f) < 0.01f)) {
                    plot_height_scale_ = 1.0f;
                }
                if (ImGui::MenuItem("Tall (1.3x)", nullptr, std::fabs(plot_height_scale_ - 1.3f) < 0.01f)) {
                    plot_height_scale_ = 1.3f;
                }
                if (ImGui::MenuItem("Extra Tall (1.6x)", nullptr, std::fabs(plot_height_scale_ - 1.6f) < 0.01f)) {
                    plot_height_scale_ = 1.6f;
                }
                ImGui::EndMenu();
            }
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Regions")) {
            if (ImGui::MenuItem("Preset: Whole Chip", nullptr, false, dataset_.is_loaded())) {
                apply_preset_whole_chip();
            }
            if (ImGui::MenuItem("Preset: Left / Right Halves (C0-199 / C200-399)", nullptr, false, dataset_.is_loaded())) {
                apply_preset_lr_halves();
            }
            if (ImGui::MenuItem("Preset: Top / Bottom Halves (R0-191 / R192-383)", nullptr, false, dataset_.is_loaded())) {
                apply_preset_tb_halves();
            }
            if (ImGui::MenuItem("Preset: Quadrants (2x2)", nullptr, false, dataset_.is_loaded())) {
                apply_preset_quadrants();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Undo Last Region", "Ctrl+Z", false, !regions_.empty())) {
                remove_region_by_index(static_cast<int>(regions_.size()) - 1);
            }
            if (ImGui::MenuItem("Clear All Regions", nullptr, false, !regions_.empty())) {
                regions_.clear();
                selected_region_id_ = -1;
                mark_regions_dirty();
                set_status("Cleared all regions.", false);
            }
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Data")) {
            if (ImGui::MenuItem("ZOH Reconstructed", nullptr, data_mode_ == DataMode::ZOH)) {
                data_mode_ = DataMode::ZOH;
                mark_all_dirty();
            }
            if (ImGui::MenuItem("Raw Tree Entries", nullptr, data_mode_ == DataMode::Raw)) {
                data_mode_ = DataMode::Raw;
                mark_all_dirty();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Active Pixels Only (ToT > 0)", nullptr, !include_zero_)) {
                include_zero_ = false;
                mark_all_dirty();
            }
            if (ImGui::MenuItem("Include ToT = 0", nullptr, include_zero_)) {
                include_zero_ = true;
                mark_all_dirty();
            }
            ImGui::EndMenu();
        }

        ImGui::EndMainMenuBar();
    }
    return menu_h;
}

void MasterboardApp::render_toolbar() {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f * dpi_scale_, 4.0f * dpi_scale_));
    ImGui::BeginChild("##InstrumentToolbar", ImVec2(0.0f, 42.0f * dpi_scale_), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_HorizontalScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();

    // File selector combo + Open... + Folder...
    ImGui::SetNextItemWidth(175.0f * dpi_scale_);
    std::string preview_name = dataset_.is_loaded()
                                   ? dataset_.info().filename
                                   : ((selected_file_idx_ >= 0 && selected_file_idx_ < static_cast<int>(discovered_files_.size()))
                                          ? basename_only(discovered_files_[selected_file_idx_])
                                          : "(No file loaded)");
    const bool export_busy = pub_export_running_.load();
    const ImVec4 active_accent = dark_mode_ ? ImVec4(0.176f, 0.427f, 0.639f, 1.0f)
                                            : ImVec4(0.106f, 0.369f, 0.620f, 1.0f);
    ImGui::BeginDisabled(export_busy);
    if (ImGui::BeginCombo("##FileCombo", preview_name.c_str())) {
        for (int i = 0; i < static_cast<int>(discovered_files_.size()); ++i) {
            bool is_sel = (i == selected_file_idx_);
            std::string label = basename_only(discovered_files_[i]) + "##tf" + std::to_string(i);
            if (ImGui::Selectable(label.c_str(), is_sel)) {
                load_file(discovered_files_[i], false);
            }
            if (is_sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    ImGui::SameLine(0.0f, 4.0f);
    if (ImGui::Button("Open...")) {
        open_file_via_dialog();
    }
    draw_help_tooltip("Open a .root, .json (1-energy or multi-select sweep), or .itkbin file (Ctrl+O).");

    ImGui::SameLine(0.0f, 3.0f);
    if (ImGui::Button("Folder...")) {
        open_json_folder_via_dialog();
    }
    draw_help_tooltip("Scan a YARR JSON sweep or production module folder (Ctrl+Shift+O).");

    if (!json_picker_candidates_.empty()) {
        ImGui::SameLine(0.0f, 3.0f);
        if (ImGui::Button("Chips...")) {
            json_picker_request_open_ = true;
        }
        draw_help_tooltip("Switch between discovered chips in the active JSON folder.");
    }

    if (has_sibling_sweep_) {
        ImGui::SameLine(0.0f, 4.0f);
        ImGui::PushStyleColor(ImGuiCol_Button, active_accent);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        char sw_btn[64];
        std::snprintf(sw_btn, sizeof(sw_btn), "Load %zu-Q Sweep", sibling_sweep_cand_.steps.size());
        if (ImGui::Button(sw_btn)) {
            JsonDatasetCandidate sw_copy = sibling_sweep_cand_;
            ImGui::PopStyleColor(2);
            ImGui::EndDisabled();
            load_json_candidate(sw_copy, false);
            ImGui::EndChild();
            return;
        }
        ImGui::PopStyleColor(2);
        draw_help_tooltip("Sibling *_std_totscan folders detected for this chip — click to load full multi-energy sweep.");
    }
    ImGui::EndDisabled();

    if (!dataset_.is_loaded() || dataset_.info().n_charges <= 0) {
        ImGui::EndChild();
        return;
    }

    const auto& info = dataset_.info();
    const int max_q_idx = info.n_charges - 1;
    const double cur_q = info.charges[charge_idx_];

    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("|");
    ImGui::SameLine();

    if (info.n_charges == 1) {
        const ImVec4 q_badge_col = dark_mode_ ? ImVec4(0.45f, 0.75f, 0.98f, 1.0f) : active_accent;
        push_mono_font();
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(q_badge_col, "Single Q: %s", format_charge(cur_q).c_str());
        pop_mono_font();
        draw_help_tooltip("Single-energy 2D ToT map (1 injected charge point). Open a sweep folder or select multiple JSONs for multi-Q curves.");
        ImGui::SameLine();
    } else {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Q:");
        ImGui::SameLine(0.0f, 4.0f);

        if (ImGui::Button("<##QPrev")) {
            charge_idx_ = (std::max)(0, charge_idx_ - 1);
            auto_sweep_ = false;
            mark_charge_dirty();
        }
        ImGui::SameLine(0.0f, 2.0f);

        char q_fmt[64];
        std::snprintf(q_fmt, sizeof(q_fmt), "%d/%d  %s",
                      charge_idx_ + 1, info.n_charges, format_charge(cur_q).c_str());
        push_mono_font();
        ImGui::SetNextItemWidth(168.0f * dpi_scale_);
        if (ImGui::SliderInt("##ChargeSlider", &charge_idx_, 0, max_q_idx, q_fmt, ImGuiSliderFlags_AlwaysClamp)) {
            auto_sweep_ = false;
            mark_charge_dirty();
        }
        pop_mono_font();
        ImGui::SameLine(0.0f, 2.0f);

        if (ImGui::Button(">##QNext")) {
            charge_idx_ = (std::min)(max_q_idx, charge_idx_ + 1);
            auto_sweep_ = false;
            mark_charge_dirty();
        }
        ImGui::SameLine(0.0f, 4.0f);

        if (auto_sweep_) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.22f, 0.22f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        if (ImGui::Button(auto_sweep_ ? "Stop" : "Sweep")) {
            auto_sweep_ = !auto_sweep_;
            sweep_accum_ = 0.0f;
        }
        if (auto_sweep_) {
            ImGui::PopStyleColor(2);
        }
        draw_help_tooltip("Step continuously through all injected charge levels.");

        ImGui::SameLine(0.0f, 6.0f);
        struct QuickJump { const char* label; double q; };
        static const QuickJump jumps[] = {
            {"1.5k", 1500.0}, {"6k", 6000.0}, {"15k", 15000.0}, {"30k", 30000.0}
        };
        for (const auto& j : jumps) {
            int jidx = find_nearest_charge_idx(j.q);
            bool active = (jidx == charge_idx_);
            if (active) {
                ImGui::PushStyleColor(ImGuiCol_Button, active_accent);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
            }
            if (ImGui::SmallButton(j.label)) {
                charge_idx_ = jidx;
                auto_sweep_ = false;
                mark_charge_dirty();
            }
            if (active) ImGui::PopStyleColor(2);
            ImGui::SameLine(0.0f, 3.0f);
        }
    }

    ImGui::TextDisabled("|");
    ImGui::SameLine();

    int mode_int = static_cast<int>(data_mode_);
    if (ImGui::RadioButton("ZOH", &mode_int, 0)) {
        data_mode_ = DataMode::ZOH;
        mark_all_dirty();
    }
    draw_help_tooltip("Zero-Order Hold: reconstructs omitted constant-ToT plateaus.");
    ImGui::SameLine(0.0f, 4.0f);
    if (ImGui::RadioButton("Raw", &mode_int, 1)) {
        data_mode_ = DataMode::Raw;
        mark_all_dirty();
    }
    draw_help_tooltip("Raw Tree Entries: shows only explicitly stored TTree entries (omitted plateaus appear as NaN).");

    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();

    if (ImGui::Checkbox("ToT=0", &include_zero_)) {
        mark_all_dirty();
    }
    draw_help_tooltip("Include unhit/dead pixels (ToT = 0) in averages, histograms, and color scaling.");

    ImGui::EndChild();
}

void MasterboardApp::render_left_chip_panel(float panel_width, float panel_height) {
    ImGui::BeginChild("##LeftChipPanel", ImVec2(panel_width, panel_height), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    if (!dataset_.is_loaded()) {
        ImGui::Spacing();
        ImGui::TextUnformatted("No calibration file loaded.");
        ImGui::Spacing();
        if (!status_msg_.empty()) {
            ImVec4 col = status_is_error_ ? ImVec4(0.86f, 0.30f, 0.30f, 1.0f)
                                          : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
            ImGui::PushStyleColor(ImGuiCol_Text, col);
            ImGui::TextWrapped("%s", status_msg_.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::Spacing();
        if (ImGui::Button("Open .root / .json / .itkbin...")) {
            open_file_via_dialog();
        }
        ImGui::SameLine();
        if (ImGui::Button("Open JSON Sweep Folder...")) {
            open_json_folder_via_dialog();
        }
        ImGui::EndChild();
        return;
    }

    const auto& info = dataset_.info();
    const int n_cols = info.n_cols;
    const int n_rows = info.n_rows;
    const int max_c = n_cols - 1;
    const int max_r = n_rows - 1;

    const ImVec4 active_accent = dark_mode_ ? ImVec4(0.176f, 0.427f, 0.639f, 1.0f)
                                            : ImVec4(0.106f, 0.369f, 0.620f, 1.0f);

    // ---- Row 1: Layer Selector + Dead Overlay / Labels ----
    int layer_int = static_cast<int>(map_layer_);
    if (ImGui::RadioButton("ToT Map", &layer_int, 0)) {
        map_layer_ = MapLayer::ToT;
        dirty_texture_ = true;
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("Turn-on Q", &layer_int, 1)) {
        map_layer_ = MapLayer::LeastCharge;
        dirty_texture_ = true;
    }
    draw_help_tooltip("Minimum injected charge at which each pixel first registers ToT > 0 (not an S-curve 50% threshold fit).");
    ImGui::SameLine();
    if (ImGui::RadioButton("Always-Dead", &layer_int, 2)) {
        map_layer_ = MapLayer::DeadPixels;
        dirty_texture_ = true;
    }
    draw_help_tooltip("Highlights permanently dead pixels (ToT = 0 across all injected charges).");

    if (map_layer_ != MapLayer::DeadPixels) {
        const float dead_chk_w = 108.0f * dpi_scale_;
        const float rem1 = (ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) - ImGui::GetItemRectMax().x;
        if (rem1 >= dead_chk_w) {
            ImGui::SameLine();
        }
        ImGui::Checkbox("Dead Overlay", &show_dead_overlay_);
        draw_help_tooltip("Draw always-dead pixel markers on top of the current map layer.");
    }
    if (map_layer_ == MapLayer::DeadPixels || show_dead_overlay_) {
        const float lbl_chk_w = 70.0f * dpi_scale_;
        const float rem2 = (ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) - ImGui::GetItemRectMax().x;
        if (rem2 >= lbl_chk_w) {
            ImGui::SameLine();
        }
        ImGui::Checkbox("Labels", &show_dead_labels_);
        draw_help_tooltip("Show (Col,Row) coordinate callouts next to always-dead pixels.");
    }

    // ---- Row 2: Map Tools, Colormap, Axes, Scale, Reset ----
    auto tool_btn = [&](const char* label, MapTool tool, const char* tip) {
        bool active = (map_tool_ == tool);
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, active_accent);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        if (ImGui::SmallButton(label)) {
            map_tool_ = tool;
        }
        if (active) ImGui::PopStyleColor(2);
        draw_help_tooltip(tip);
    };

    tool_btn("Draw Box", MapTool::DrawRegion, "Left-drag to draw an ROI box. Click [x] on a box tag or right-click to remove.");
    ImGui::SameLine(0.0f, 3.0f);
    tool_btn("Pick Pixel", MapTool::PickPixel, "Left-click any pixel on the map to pin it.");
    ImGui::SameLine(0.0f, 3.0f);
    tool_btn("Pan", MapTool::PanZoom, "Left-drag (or right-drag in any mode) to pan; scroll wheel zooms.");

    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();

    ImGui::SetNextItemWidth(88.0f * dpi_scale_);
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

    ImGui::SameLine(0.0f, 4.0f);
    if (ImGui::SmallButton(swap_axes_ ? "X:Col Y:Row" : "X:Row Y:Col")) {
        swap_axes_ = !swap_axes_;
        reset_map_view();
        dirty_texture_ = true;
    }
    draw_help_tooltip("Swap horizontal/vertical axes. Default: X = Col [0..399], Y = Row [0..383].");

    if (map_layer_ == MapLayer::ToT) {
        const float scale_btn_w = 88.0f * dpi_scale_;
        const float rem_s = (ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) - ImGui::GetItemRectMax().x;
        if (rem_s >= scale_btn_w) ImGui::SameLine(0.0f, 4.0f * dpi_scale_);
        if (ImGui::SmallButton(fixed_scale_ ? "0-15 BC" : "Auto Scale")) {
            fixed_scale_ = !fixed_scale_;
            dirty_texture_ = true;
        }
    }

    {
        const float rst_btn_w = 54.0f * dpi_scale_;
        const float rem_r = (ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) - ImGui::GetItemRectMax().x;
        if (rem_r >= rst_btn_w) ImGui::SameLine(0.0f, 4.0f * dpi_scale_);
    }
    if (ImGui::SmallButton("Reset")) {
        reset_map_view();
    }

    // ---- Interactive GPU 2D Chip Canvas ----
    const float regions_strip_h = 40.0f * dpi_scale_;
    ImVec2 avail = ImGui::GetContentRegionAvail();
    float canvas_total_w = (std::max)(220.0f * dpi_scale_, avail.x);
    float canvas_total_h = (std::max)(200.0f * dpi_scale_, avail.y - regions_strip_h - 4.0f * dpi_scale_);

    const float margin_left   = 50.0f * dpi_scale_;
    const float margin_bottom = 38.0f * dpi_scale_;
    const float margin_top    = 18.0f * dpi_scale_;
    const float margin_right  = 72.0f * dpi_scale_;

    float plot_avail_w = (std::max)(100.0f * dpi_scale_, canvas_total_w - margin_left - margin_right);
    float plot_avail_h = (std::max)(100.0f * dpi_scale_, canvas_total_h - margin_top - margin_bottom);

    const double dim_x = swap_axes_ ? static_cast<double>(n_cols) : static_cast<double>(n_rows);
    const double dim_y = swap_axes_ ? static_cast<double>(n_rows) : static_cast<double>(n_cols);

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
    ImVec2 p0(std::floor(block_origin.x + margin_left + pad_x),
              std::floor(block_origin.y + margin_top + pad_y));
    ImVec2 p1(std::floor(p0.x + (std::max)(1.0f, plot_w)),
              std::floor(p0.y + (std::max)(1.0f, plot_h)));
    plot_w = (std::max)(1.0f, p1.x - p0.x);
    plot_h = (std::max)(1.0f, p1.y - p0.y);

    ImDrawList* dl = ImGui::GetWindowDrawList();

    ImGui::SetCursorScreenPos(p0);
    ImGui::InvisibleButton("##ChipMapCanvas", ImVec2(plot_w, plot_h),
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    const bool is_hovered = ImGui::IsItemHovered();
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
        const double min_w = (std::min)(8.0, dim_x);
        const double min_h = (std::min)(8.0, dim_y);
        double w = view_x1_ - view_x0_;
        double h = view_y1_ - view_y0_;
        if (w > dim_x) w = dim_x;
        if (h > dim_y) h = dim_y;
        if (w < min_w) w = min_w;
        if (h < min_h) h = min_h;
        if (view_x0_ < 0.0) { view_x0_ = 0.0; view_x1_ = w; }
        if (view_x1_ > dim_x) { view_x1_ = dim_x; view_x0_ = dim_x - w; }
        if (view_y0_ < 0.0) { view_y0_ = 0.0; view_y1_ = h; }
        if (view_y1_ > dim_y) { view_y1_ = dim_y; view_y0_ = dim_y - h; }
    };

    // Precompute screen-space label tag & [x] button hit rects for all visible regions
    struct RegionTagLayout {
        int reg_idx = -1;
        int reg_id = -1;
        ImVec2 box_tl, box_br;
        bool has_tag = false;
        ImVec2 tag_tl, tag_br;
        ImVec2 xbtn_tl, xbtn_br;
        ImVec2 text_pos;
    };
    std::vector<RegionTagLayout> tag_layouts;
    tag_layouts.reserve(regions_.size());

    for (int i = 0; i < static_cast<int>(regions_.size()); ++i) {
        const auto& reg = regions_[i];
        if (!reg.visible) continue;
        double x0 = swap_axes_ ? reg.col_min : reg.row_min;
        double x1 = swap_axes_ ? (reg.col_max + 1) : (reg.row_max + 1);
        double y0 = swap_axes_ ? reg.row_min : reg.col_min;
        double y1 = swap_axes_ ? (reg.row_max + 1) : (reg.col_max + 1);

        RegionTagLayout lay;
        lay.reg_idx = i;
        lay.reg_id = reg.id;
        lay.box_tl = data_to_screen(x0, y1);
        lay.box_br = data_to_screen(x1, y0);

        if (lay.box_br.x >= p0.x && lay.box_tl.x <= p1.x &&
            lay.box_br.y >= p0.y && lay.box_tl.y <= p1.y &&
            (lay.box_br.x - lay.box_tl.x) > 16.0f * dpi_scale_ &&
            (lay.box_br.y - lay.box_tl.y) > 14.0f * dpi_scale_) {
            ImVec2 tsz = ImGui::CalcTextSize(reg.name.c_str());
            float tag_h = (std::max)(tsz.y + 4.0f * dpi_scale_, 17.0f * dpi_scale_);
            float xbtn_w = 15.0f * dpi_scale_;
            float tag_w = (6.0f + 6.0f + 3.0f) * dpi_scale_ + tsz.x + xbtn_w;

            float tx = (std::max)(p0.x + 3.0f * dpi_scale_, lay.box_tl.x + 3.0f * dpi_scale_);
            float ty = (std::max)(p0.y + 3.0f * dpi_scale_, lay.box_tl.y + 3.0f * dpi_scale_);
            if (tx + tag_w > p1.x - 3.0f * dpi_scale_) {
                tx = (std::max)(p0.x + 3.0f * dpi_scale_, p1.x - 3.0f * dpi_scale_ - tag_w);
            }
            if (ty + tag_h > p1.y - 3.0f * dpi_scale_) {
                ty = (std::max)(p0.y + 3.0f * dpi_scale_, p1.y - 3.0f * dpi_scale_ - tag_h);
            }

            lay.has_tag  = true;
            lay.tag_tl   = ImVec2(tx, ty);
            lay.tag_br   = ImVec2(tx + tag_w, ty + tag_h);
            lay.text_pos = ImVec2(tx + 6.0f * dpi_scale_, ty + (tag_h - tsz.y) * 0.5f);
            lay.xbtn_tl  = ImVec2(lay.tag_br.x - xbtn_w - 2.0f * dpi_scale_, ty + 2.0f * dpi_scale_);
            lay.xbtn_br  = ImVec2(lay.tag_br.x - 2.0f * dpi_scale_, lay.tag_br.y - 2.0f * dpi_scale_);
        }
        tag_layouts.push_back(lay);
    }

    // Hit-test region [x] buttons and tags BEFORE DrawRegion / PickPixel click handling
    int hovered_xbtn_reg_id = -1;
    int hovered_tag_reg_id  = -1;
    int click_remove_reg_idx = -1;
    bool click_consumed_by_tag = false;

    if (is_hovered && !is_dragging_box_ && !lmb_panning_ && !rmb_dragged_) {
        for (int k = static_cast<int>(tag_layouts.size()) - 1; k >= 0; --k) {
            const auto& lay = tag_layouts[k];
            if (!lay.has_tag) continue;
            if (pt_in_rect(io.MousePos, lay.xbtn_tl, lay.xbtn_br) && pt_in_rect(io.MousePos, p0, p1)) {
                hovered_xbtn_reg_id = lay.reg_id;
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    click_remove_reg_idx = lay.reg_idx;
                    click_consumed_by_tag = true;
                }
                break;
            }
            if (pt_in_rect(io.MousePos, lay.tag_tl, lay.tag_br) && pt_in_rect(io.MousePos, p0, p1)) {
                hovered_tag_reg_id = lay.reg_id;
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    selected_region_id_ = lay.reg_id;
                    click_consumed_by_tag = true;
                }
                break;
            }
        }
    }

    // Mouse hover coordinates
    hover_valid_ = false;
    if (is_hovered || is_dragging_box_ || lmb_panning_ || rmb_dragged_) {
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
        const double min_w = (std::min)(8.0, dim_x);
        const double min_h = (std::min)(8.0, dim_y);
        double new_w = std::clamp(cur_w * factor, min_w, dim_x);
        double new_h = std::clamp(cur_h * factor, min_h, dim_y);
        double fx = (mx - view_x0_) / cur_w;
        double fy = (my - view_y0_) / cur_h;
        view_x0_ = mx - fx * new_w;
        view_x1_ = view_x0_ + new_w;
        view_y0_ = my - fy * new_h;
        view_y1_ = view_y0_ + new_h;
        clamp_view();
    }

    // Double-click resets zoom/pan (when not clicking a tag or in PickPixel mode)
    if (is_hovered && !click_consumed_by_tag &&
        ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && map_tool_ != MapTool::PickPixel) {
        reset_map_view();
    }

    // Left-drag pan in PanZoom mode
    if (is_hovered && !click_consumed_by_tag && map_tool_ == MapTool::PanZoom &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        lmb_panning_ = true;
        pan_last_mouse_ = io.MousePos;
    }
    if (lmb_panning_) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            ImVec2 delta(io.MousePos.x - pan_last_mouse_.x, io.MousePos.y - pan_last_mouse_.y);
            pan_last_mouse_ = io.MousePos;
            double ddx = -static_cast<double>(delta.x) / plot_w * (view_x1_ - view_x0_);
            double ddy =  static_cast<double>(delta.y) / plot_h * (view_y1_ - view_y0_);
            view_x0_ += ddx; view_x1_ += ddx;
            view_y0_ += ddy; view_y1_ += ddy;
            clamp_view();
        } else {
            lmb_panning_ = false;
        }
    }

    // Right button: distinguish short right-click (< 4 px travel -> context menu) vs right-drag pan (>= 4 px)
    if (is_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        rmb_down_on_canvas_ = true;
        rmb_dragged_ = false;
        rmb_press_pos_ = io.MousePos;
        pan_last_mouse_ = io.MousePos;
    }
    if (rmb_down_on_canvas_) {
        if (ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
            float dx_p = io.MousePos.x - rmb_press_pos_.x;
            float dy_p = io.MousePos.y - rmb_press_pos_.y;
            if (!rmb_dragged_ && std::hypot(dx_p, dy_p) >= 4.0f) {
                rmb_dragged_ = true;
                pan_last_mouse_ = rmb_press_pos_;
            }
            if (rmb_dragged_) {
                ImVec2 delta(io.MousePos.x - pan_last_mouse_.x, io.MousePos.y - pan_last_mouse_.y);
                pan_last_mouse_ = io.MousePos;
                double ddx = -static_cast<double>(delta.x) / plot_w * (view_x1_ - view_x0_);
                double ddy =  static_cast<double>(delta.y) / plot_h * (view_y1_ - view_y0_);
                view_x0_ += ddx; view_x1_ += ddx;
                view_y0_ += ddy; view_y1_ += ddy;
                clamp_view();
            }
        } else {
            // Right button released!
            rmb_down_on_canvas_ = false;
            if (!rmb_dragged_) {
                double dx = 0.0, dy = 0.0;
                screen_to_data(rmb_press_pos_, dx, dy);
                int c = swap_axes_ ? static_cast<int>(std::floor(dx)) : static_cast<int>(std::floor(dy));
                int r = swap_axes_ ? static_cast<int>(std::floor(dy)) : static_cast<int>(std::floor(dx));
                ctx_menu_has_pixel_ = (c >= 0 && c < n_cols && r >= 0 && r < n_rows);
                ctx_menu_col_ = std::clamp(c, 0, max_c);
                ctx_menu_row_ = std::clamp(r, 0, max_r);

                // Pick smallest containing visible region if overlapping
                ctx_menu_region_id_ = -1;
                long long best_area = (std::numeric_limits<long long>::max)();
                if (ctx_menu_has_pixel_) {
                    for (const auto& reg : regions_) {
                        if (!reg.visible) continue;
                        if (ctx_menu_col_ >= reg.col_min && ctx_menu_col_ <= reg.col_max &&
                            ctx_menu_row_ >= reg.row_min && ctx_menu_row_ <= reg.row_max) {
                            long long area = static_cast<long long>(reg.col_max - reg.col_min + 1) *
                                             static_cast<long long>(reg.row_max - reg.row_min + 1);
                            if (area <= best_area) {
                                best_area = area;
                                ctx_menu_region_id_ = reg.id;
                            }
                        }
                    }
                }
                ImGui::OpenPopup("##MapRegionCtx");
            }
            rmb_dragged_ = false;
        }
    }

    // Left-drag in DrawRegion mode => Draw new rectangular ROI (suppressed if tag/[x] consumed click)
    if (map_tool_ == MapTool::DrawRegion && !lmb_panning_ && !rmb_dragged_) {
        if (is_hovered && !click_consumed_by_tag && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && hover_valid_) {
            is_dragging_box_ = true;
            drag_start_col_ = drag_curr_col_ = hover_col_;
            drag_start_row_ = drag_curr_row_ = hover_row_;
        }
        if (is_dragging_box_) {
            double dx = 0.0, dy = 0.0;
            screen_to_data(io.MousePos, dx, dy);
            int c = swap_axes_ ? static_cast<int>(std::floor(dx)) : static_cast<int>(std::floor(dy));
            int r = swap_axes_ ? static_cast<int>(std::floor(dy)) : static_cast<int>(std::floor(dx));
            drag_curr_col_ = std::clamp(c, 0, max_c);
            drag_curr_row_ = std::clamp(r, 0, max_r);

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
    if (map_tool_ == MapTool::PickPixel && is_hovered && !click_consumed_by_tag && hover_valid_ &&
        ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        pin_pixel(hover_col_, hover_row_);
        char msg[80];
        std::snprintf(msg, sizeof(msg), "Pinned pixel (%d, %d) [ID %d]",
                      hover_col_, hover_row_, hover_col_ * n_rows + hover_row_);
        set_status(msg, false);
    }

    // ---- Draw GPU Chip Texture (Nearest-neighbor for pixel-crisp zoom) ----
    ImU32 canvas_bg = dark_mode_ ? IM_COL32(20, 20, 22, 255) : IM_COL32(236, 236, 238, 255);
    dl->AddRectFilled(p0, p1, canvas_bg);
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

    // ---- Clipped Overlays inside [p0, p1] ----
    dl->PushClipRect(p0, p1, true);

    double px_per_x = plot_w / (view_x1_ - view_x0_);
    double px_per_y = plot_h / (view_y1_ - view_y0_);

    // Subtle pixel grid when zoomed in >= 10 screen px per detector pixel
    if (px_per_x >= 10.0 && px_per_y >= 10.0) {
        ImU32 grid_col = dark_mode_ ? IM_COL32(255, 255, 255, 34) : IM_COL32(0, 0, 0, 30);
        int x_start = static_cast<int>(std::ceil(view_x0_));
        int x_end   = static_cast<int>(std::floor(view_x1_));
        for (int gx = x_start; gx <= x_end; ++gx) {
            dl->AddLine(data_to_screen(gx, view_y0_), data_to_screen(gx, view_y1_), grid_col, 1.0f);
        }
        int y_start = static_cast<int>(std::ceil(view_y0_));
        int y_end   = static_cast<int>(std::floor(view_y1_));
        for (int gy = y_start; gy <= y_end; ++gy) {
            dl->AddLine(data_to_screen(view_x0_, gy), data_to_screen(view_x1_, gy), grid_col, 1.0f);
        }
    }

    // ---- High-Visibility Always-Dead Vector Markers ----
    if (map_layer_ == MapLayer::DeadPixels || show_dead_overlay_) {
        const auto& dead = dataset_.dead_pixels();
        const int total_dead = static_cast<int>(dead.size());
        const bool sparse_dead = (total_dead <= 100);
        const float min_half = (sparse_dead ? 3.5f : 1.5f) * dpi_scale_;
        const float cell_half = 0.5f * static_cast<float>((std::min)(px_per_x, px_per_y));
        const float half = (std::max)(min_half, cell_half);
        const bool draw_outline = sparse_dead || (half >= 2.5f * dpi_scale_) || (total_dead <= 400);

        const ImU32 dead_fill   = IM_COL32(217, 43, 43, 255); // #D92B2B
        const ImU32 dead_border = IM_COL32(18, 18, 20, 235);
        const ImU32 lbl_bg      = dark_mode_ ? IM_COL32(24, 24, 26, 220) : IM_COL32(252, 252, 252, 230);
        const ImU32 lbl_fg      = dark_mode_ ? IM_COL32(240, 120, 120, 255) : IM_COL32(175, 24, 24, 255);

        int labels_drawn = 0;
        const int max_labels = 120;

        for (const auto& dp : dead) {
            double cx = swap_axes_ ? (dp.col + 0.5) : (dp.row + 0.5);
            double cy = swap_axes_ ? (dp.row + 0.5) : (dp.col + 0.5);
            if (cx < view_x0_ - 2.0 || cx > view_x1_ + 2.0 ||
                cy < view_y0_ - 2.0 || cy > view_y1_ + 2.0) {
                continue;
            }
            ImVec2 sp = data_to_screen(cx, cy);
            ImVec2 r0(std::floor(sp.x - half), std::floor(sp.y - half));
            ImVec2 r1(std::ceil(sp.x + half),  std::ceil(sp.y + half));
            dl->AddRectFilled(r0, r1, dead_fill);
            if (draw_outline) {
                dl->AddRect(r0, r1, dead_border, 0.0f, 0, 1.0f);
            }

            if (show_dead_labels_ && labels_drawn < max_labels) {
                char dtag[28];
                std::snprintf(dtag, sizeof(dtag), "(%d,%d)", dp.col, dp.row);
                ImVec2 tsz = ImGui::CalcTextSize(dtag);
                ImVec2 tp(r1.x + 3.0f * dpi_scale_, sp.y - tsz.y * 0.5f);
                if (tp.x + tsz.x + 4.0f * dpi_scale_ > p1.x) {
                    tp.x = r0.x - tsz.x - 5.0f * dpi_scale_;
                }
                dl->AddRectFilled(ImVec2(tp.x - 2.0f * dpi_scale_, tp.y - 1.0f * dpi_scale_),
                                  ImVec2(tp.x + tsz.x + 2.0f * dpi_scale_, tp.y + tsz.y + 1.0f * dpi_scale_),
                                  lbl_bg, 2.0f * dpi_scale_);
                dl->AddText(tp, lbl_fg, dtag);
                ++labels_drawn;
            }
        }
    }

    // ---- Draw Visible Region Overlays + Crisp Label Tags with Direct [x] Remove Button ----
    for (const auto& lay : tag_layouts) {
        if (lay.reg_idx < 0 || lay.reg_idx >= static_cast<int>(regions_.size())) continue;
        const auto& reg = regions_[lay.reg_idx];
        bool is_sel = (reg.id == selected_region_id_);

        dl->AddRectFilled(lay.box_tl, lay.box_br, to_imu32(reg.color, is_sel ? 0.16f : 0.11f));
        dl->AddRect(lay.box_tl, lay.box_br, to_imu32(reg.color, 0.95f), 0.0f, 0, is_sel ? 2.2f : 1.6f);

        if (lay.has_tag) {
            ImU32 tag_bg = dark_mode_ ? IM_COL32(28, 28, 30, 232) : IM_COL32(250, 250, 250, 238);
            ImU32 tag_fg = dark_mode_ ? IM_COL32(228, 228, 228, 255) : IM_COL32(26, 26, 26, 255);
            ImU32 tag_bd = (hovered_tag_reg_id == reg.id || is_sel)
                               ? to_imu32(reg.color, 1.0f)
                               : (dark_mode_ ? IM_COL32(72, 72, 78, 230) : IM_COL32(175, 175, 180, 230));

            dl->AddRectFilled(lay.tag_tl, lay.tag_br, tag_bg, 2.0f * dpi_scale_);
            dl->AddRectFilled(lay.tag_tl, ImVec2(lay.tag_tl.x + 3.0f * dpi_scale_, lay.tag_br.y), to_imu32(reg.color, 1.0f));
            dl->AddRect(lay.tag_tl, lay.tag_br, tag_bd, 2.0f * dpi_scale_, 0, 1.0f);
            dl->AddText(lay.text_pos, tag_fg, reg.name.c_str());

            // Direct [x] remove button inside the tag
            bool x_hov = (hovered_xbtn_reg_id == reg.id);
            ImU32 x_bg = x_hov ? IM_COL32(198, 45, 45, 255)
                               : (dark_mode_ ? IM_COL32(48, 48, 52, 220) : IM_COL32(228, 228, 232, 220));
            ImU32 x_fg = x_hov ? IM_COL32(255, 255, 255, 255)
                               : (dark_mode_ ? IM_COL32(190, 190, 195, 255) : IM_COL32(70, 70, 75, 255));
            dl->AddRectFilled(lay.xbtn_tl, lay.xbtn_br, x_bg, 2.0f * dpi_scale_);
            float xm = 0.5f * (lay.xbtn_tl.x + lay.xbtn_br.x);
            float ym = 0.5f * (lay.xbtn_tl.y + lay.xbtn_br.y);
            float xr = 3.2f * dpi_scale_;
            dl->AddLine(ImVec2(xm - xr, ym - xr), ImVec2(xm + xr, ym + xr), x_fg, 1.4f * dpi_scale_);
            dl->AddLine(ImVec2(xm + xr, ym - xr), ImVec2(xm - xr, ym + xr), x_fg, 1.4f * dpi_scale_);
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
        dl->AddRectFilled(tl, br, IM_COL32(45, 109, 163, 55));
        dl->AddRect(tl, br, IM_COL32(255, 255, 255, 235), 0.0f, 0, 1.6f);

        char badge[80];
        std::snprintf(badge, sizeof(badge), "C %d..%d, R %d..%d (%d px)",
                      c0, c1, r0, r1, (c1 - c0 + 1) * (r1 - r0 + 1));
        ImVec2 bsz = ImGui::CalcTextSize(badge);
        ImVec2 bpos(tl.x + 4.0f, (std::max)(p0.y + 4.0f, tl.y - bsz.y - 6.0f));
        dl->AddRectFilled(ImVec2(bpos.x - 3.0f, bpos.y - 2.0f),
                          ImVec2(bpos.x + bsz.x + 4.0f, bpos.y + bsz.y + 2.0f),
                          IM_COL32(26, 26, 28, 230), 2.0f);
        dl->AddText(bpos, IM_COL32(240, 240, 240, 255), badge);
    }

    // Draw Pinned Pixels crosshairs + compact tags
    for (const auto& pin : pinned_pixels_) {
        double cx = swap_axes_ ? (pin.col + 0.5) : (pin.row + 0.5);
        double cy = swap_axes_ ? (pin.row + 0.5) : (pin.col + 0.5);
        ImVec2 sp = data_to_screen(cx, cy);
        ImU32 pcol = to_imu32(pin.color, 1.0f);
        const float arm9 = 9.0f * dpi_scale_;
        const float arm8 = 8.0f * dpi_scale_;
        dl->AddLine(ImVec2(sp.x - arm9, sp.y), ImVec2(sp.x + arm9, sp.y), IM_COL32(0, 0, 0, 210), 2.8f * dpi_scale_);
        dl->AddLine(ImVec2(sp.x, sp.y - arm9), ImVec2(sp.x, sp.y + arm9), IM_COL32(0, 0, 0, 210), 2.8f * dpi_scale_);
        dl->AddLine(ImVec2(sp.x - arm8, sp.y), ImVec2(sp.x + arm8, sp.y), pcol, 1.6f * dpi_scale_);
        dl->AddLine(ImVec2(sp.x, sp.y - arm8), ImVec2(sp.x, sp.y + arm8), pcol, 1.6f * dpi_scale_);
        dl->AddCircle(sp, 5.0f * dpi_scale_, pcol, 16, 1.5f * dpi_scale_);

        char tag[32];
        std::snprintf(tag, sizeof(tag), "(%d,%d)", pin.col, pin.row);
        ImVec2 tsz = ImGui::CalcTextSize(tag);
        ImVec2 tp(sp.x + arm8, sp.y - tsz.y * 0.5f);
        ImU32 bg = dark_mode_ ? IM_COL32(26, 26, 28, 225) : IM_COL32(252, 252, 252, 232);
        dl->AddRectFilled(ImVec2(tp.x - 2.0f * dpi_scale_, tp.y - 1.0f * dpi_scale_),
                          ImVec2(tp.x + tsz.x + 3.0f * dpi_scale_, tp.y + tsz.y + 1.0f * dpi_scale_),
                          bg, 2.0f * dpi_scale_);
        dl->AddText(tp, pcol, tag);
    }

    // Highlighted jump target crosshair (from "Go" or Always-Dead table click)
    if (has_highlight_pixel_) {
        double cx = swap_axes_ ? (highlight_col_ + 0.5) : (highlight_row_ + 0.5);
        double cy = swap_axes_ ? (highlight_row_ + 0.5) : (highlight_col_ + 0.5);
        ImVec2 sp = data_to_screen(cx, cy);
        ImU32 hcol = dark_mode_ ? IM_COL32(255, 220, 90, 240) : IM_COL32(27, 94, 158, 240);
        dl->AddCircle(sp, 11.0f * dpi_scale_, IM_COL32(0, 0, 0, 200), 20, 3.0f * dpi_scale_);
        dl->AddCircle(sp, 11.0f * dpi_scale_, hcol, 20, 1.8f * dpi_scale_);
    }

    // Hover pixel cursor
    if (hover_valid_ && !is_dragging_box_ && !lmb_panning_ && !rmb_dragged_ && hovered_xbtn_reg_id < 0) {
        double hx0 = swap_axes_ ? hover_col_ : hover_row_;
        double hy0 = swap_axes_ ? hover_row_ : hover_col_;
        ImVec2 htl = data_to_screen(hx0, hy0 + 1.0);
        ImVec2 hbr = data_to_screen(hx0 + 1.0, hy0);
        ImU32 hcol = dark_mode_ ? IM_COL32(255, 255, 255, 220) : IM_COL32(20, 20, 20, 220);
        if (hbr.x - htl.x < 4.0f) {
            ImVec2 mid(0.5f * (htl.x + hbr.x), 0.5f * (htl.y + hbr.y));
            dl->AddCircle(mid, 3.8f, hcol, 12, 1.3f);
        } else {
            dl->AddRect(htl, hbr, hcol, 0.0f, 0, 1.4f);
        }
    }

    dl->PopClipRect();

    // Perform deferred direct-[x] region removal cleanly after drawing this frame
    if (click_remove_reg_idx >= 0) {
        remove_region_by_index(click_remove_reg_idx);
    }

    // ---- Native Right-Click Context Menu on 2D Chip Map ----
    if (ImGui::BeginPopup("##MapRegionCtx")) {
        int ridx = find_region_index_by_id(ctx_menu_region_id_);
        if (ridx >= 0) {
            const auto& reg = regions_[ridx];
            std::string rm_lbl  = "Remove \"" + reg.name + "\"";
            std::string vis_lbl = std::string(reg.visible ? "Hide \"" : "Show \"") + reg.name + "\"";
            std::string zm_lbl  = "Zoom to \"" + reg.name + "\"";

            if (ImGui::MenuItem(rm_lbl.c_str())) {
                remove_region_by_index(ridx);
            }
            if (ImGui::MenuItem(vis_lbl.c_str())) {
                regions_[ridx].visible = !regions_[ridx].visible;
                mark_regions_dirty();
            }
            if (ImGui::MenuItem(zm_lbl.c_str())) {
                zoom_to_region(regions_[ridx]);
            }
            ImGui::Separator();
        }
        if (ctx_menu_has_pixel_) {
            char pin_lbl[64];
            std::snprintf(pin_lbl, sizeof(pin_lbl), "Pin Pixel (%d, %d)", ctx_menu_col_, ctx_menu_row_);
            if (ImGui::MenuItem(pin_lbl)) {
                pin_pixel(ctx_menu_col_, ctx_menu_row_);
                char msg[80];
                std::snprintf(msg, sizeof(msg), "Pinned pixel (%d, %d)", ctx_menu_col_, ctx_menu_row_);
                set_status(msg, false);
            }
        }
        if (ImGui::MenuItem("Clear All Regions", nullptr, false, !regions_.empty())) {
            regions_.clear();
            selected_region_id_ = -1;
            mark_regions_dirty();
            set_status("Cleared all regions.", false);
        }
        if (ImGui::MenuItem("Reset View")) {
            reset_map_view();
        }
        ImGui::EndPopup();
    }

    // Crisp border & axes
    ImU32 border_col = dark_mode_ ? IM_COL32(85, 85, 92, 255) : IM_COL32(140, 140, 146, 255);
    ImU32 text_col   = dark_mode_ ? IM_COL32(200, 200, 200, 255) : IM_COL32(36, 36, 36, 255);
    dl->AddRect(p0, p1, border_col, 0.0f, 0, 1.0f);

    const float tick_len = 4.0f * dpi_scale_;
    const float line_h = ImGui::GetTextLineHeight();
    const int n_ticks = 5;
    for (int i = 0; i <= n_ticks; ++i) {
        double t = static_cast<double>(i) / n_ticks;
        double xv = view_x0_ + t * (view_x1_ - view_x0_);
        float sx = p0.x + static_cast<float>(t) * plot_w;
        dl->AddLine(ImVec2(sx, p1.y), ImVec2(sx, p1.y + tick_len), border_col, 1.0f);
        char lbl[24];
        std::snprintf(lbl, sizeof(lbl), "%.0f", xv);
        ImVec2 sz = ImGui::CalcTextSize(lbl);
        dl->AddText(ImVec2(sx - sz.x * 0.5f, p1.y + 5.0f * dpi_scale_), text_col, lbl);

        double yv = view_y0_ + t * (view_y1_ - view_y0_);
        float sy = p1.y - static_cast<float>(t) * plot_h;
        dl->AddLine(ImVec2(p0.x - tick_len, sy), ImVec2(p0.x, sy), border_col, 1.0f);
        std::snprintf(lbl, sizeof(lbl), "%.0f", yv);
        sz = ImGui::CalcTextSize(lbl);
        dl->AddText(ImVec2(p0.x - sz.x - 6.0f * dpi_scale_, sy - sz.y * 0.5f), text_col, lbl);
    }

    char x_axis_lbl[48];
    if (swap_axes_) {
        std::snprintf(x_axis_lbl, sizeof(x_axis_lbl), "Column [0..%d]", max_c);
    } else {
        std::snprintf(x_axis_lbl, sizeof(x_axis_lbl), "Row [0..%d]", max_r);
    }
    const char* y_axis_lbl = swap_axes_ ? "Row" : "Col";
    ImVec2 xsz = ImGui::CalcTextSize(x_axis_lbl);
    dl->AddText(ImVec2(p0.x + (plot_w - xsz.x) * 0.5f, p1.y + 5.0f * dpi_scale_ + line_h + 2.0f * dpi_scale_),
                text_col, x_axis_lbl);
    dl->AddText(ImVec2(block_origin.x + 4.0f * dpi_scale_, p0.y - 2.0f * dpi_scale_), text_col, y_axis_lbl);

    // ---- Vertical Colorbar / Dead Legend ----
    float cb_x0 = p1.x + 10.0f * dpi_scale_;
    float cb_x1 = cb_x0 + 14.0f * dpi_scale_;
    if (map_layer_ != MapLayer::DeadPixels) {
        const ColormapLUT& lut = get_colormap_lut(colormap_);
        const int segs = 64;
        for (int s = 0; s < segs; ++s) {
            float t0 = static_cast<float>(s) / segs;
            float t1 = static_cast<float>(s + 1) / segs;
            int idx0 = std::clamp(static_cast<int>(t0 * 255.0f), 0, 255);
            int idx1 = std::clamp(static_cast<int>(t1 * 255.0f), 0, 255);
            float y_bot = p1.y - t0 * plot_h;
            float y_top = p1.y - t1 * plot_h;
            dl->AddRectFilledMultiColor(ImVec2(cb_x0, y_top), ImVec2(cb_x1, y_bot),
                                        lut.rgba[idx1], lut.rgba[idx1], lut.rgba[idx0], lut.rgba[idx0]);
        }
        dl->AddRect(ImVec2(cb_x0, p0.y), ImVec2(cb_x1, p1.y), border_col, 0.0f, 0, 1.0f);

        char lb_max[24], lb_mid[24], lb_min[24];
        if (map_layer_ == MapLayer::ToT) {
            std::snprintf(lb_max, sizeof(lb_max), "%.1f", tex_vmax_);
            std::snprintf(lb_mid, sizeof(lb_mid), "%.1f", 0.5f * (tex_vmin_ + tex_vmax_));
            std::snprintf(lb_min, sizeof(lb_min), "%.1f", tex_vmin_);
            dl->AddText(ImVec2(cb_x0 - 2.0f * dpi_scale_, p0.y - line_h - 2.0f * dpi_scale_), text_col, "ToT");
        } else {
            std::snprintf(lb_max, sizeof(lb_max), "%s", format_charge_short(tex_vmax_).c_str());
            std::snprintf(lb_mid, sizeof(lb_mid), "%s", format_charge_short(0.5f * (tex_vmin_ + tex_vmax_)).c_str());
            std::snprintf(lb_min, sizeof(lb_min), "%s", format_charge_short(tex_vmin_).c_str());
            dl->AddText(ImVec2(cb_x0 - 4.0f * dpi_scale_, p0.y - line_h - 2.0f * dpi_scale_), text_col, "Q_on");
        }
        dl->AddText(ImVec2(cb_x1 + 4.0f * dpi_scale_, p0.y - 2.0f * dpi_scale_), text_col, lb_max);
        dl->AddText(ImVec2(cb_x1 + 4.0f * dpi_scale_, 0.5f * (p0.y + p1.y) - 0.5f * line_h), text_col, lb_mid);
        dl->AddText(ImVec2(cb_x1 + 4.0f * dpi_scale_, p1.y - line_h + 1.0f * dpi_scale_), text_col, lb_min);
    } else {
        const float sq_sz = 14.0f * dpi_scale_;
        dl->AddRectFilled(ImVec2(cb_x0, p0.y + 4.0f * dpi_scale_),
                          ImVec2(cb_x1, p0.y + 4.0f * dpi_scale_ + sq_sz), IM_COL32(217, 43, 43, 255));
        dl->AddRect(ImVec2(cb_x0, p0.y + 4.0f * dpi_scale_),
                    ImVec2(cb_x1, p0.y + 4.0f * dpi_scale_ + sq_sz), IM_COL32(18, 18, 20, 235));
        dl->AddText(ImVec2(cb_x1 + 4.0f * dpi_scale_, p0.y + 3.0f * dpi_scale_), text_col, "Dead");

        ImU32 alive_c = dark_mode_ ? IM_COL32(26, 27, 30, 255) : IM_COL32(244, 245, 247, 255);
        dl->AddRectFilled(ImVec2(cb_x0, p0.y + 24.0f * dpi_scale_),
                          ImVec2(cb_x1, p0.y + 24.0f * dpi_scale_ + sq_sz), alive_c);
        dl->AddRect(ImVec2(cb_x0, p0.y + 24.0f * dpi_scale_),
                    ImVec2(cb_x1, p0.y + 24.0f * dpi_scale_ + sq_sz), border_col);
        dl->AddText(ImVec2(cb_x1 + 4.0f * dpi_scale_, p0.y + 23.0f * dpi_scale_), text_col, "Alive");

        char nbuf[32];
        std::snprintf(nbuf, sizeof(nbuf), "N=%d", info.total_dead_pixels);
        dl->AddText(ImVec2(cb_x0, p0.y + 46.0f * dpi_scale_), text_col, nbuf);
    }

    // ---- Compact Active Regions Strip Directly Below the 2D Map ----
    ImGui::SetCursorScreenPos(ImVec2(block_origin.x, block_origin.y + canvas_total_h + 2.0f * dpi_scale_));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4.0f * dpi_scale_, 3.0f * dpi_scale_));
    ImGui::BeginChild("##ActiveRegionsStrip", ImVec2(0.0f, regions_strip_h), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_HorizontalScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();

    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("ROIs:");
    ImGui::SameLine(0.0f, 4.0f * dpi_scale_);

    if (regions_.empty()) {
        ImGui::TextDisabled("None (drag on map to draw a box)");
    } else {
        int strip_del_idx = -1;
        for (int i = 0; i < static_cast<int>(regions_.size()); ++i) {
            auto& reg = regions_[i];
            bool is_sel = (reg.id == selected_region_id_);
            ImGui::PushID(20000 + reg.id);

            // Swatch button toggles visibility
            ImVec4 sw_col = to_imvec4(reg.color, reg.visible ? 1.0f : 0.25f);
            ImGui::PushStyleColor(ImGuiCol_Button, sw_col);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, to_imvec4(reg.color, 0.85f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, sw_col);
            if (ImGui::Button("##sw", ImVec2(12.0f * dpi_scale_, 18.0f * dpi_scale_))) {
                reg.visible = !reg.visible;
                mark_regions_dirty();
            }
            ImGui::PopStyleColor(3);
            draw_help_tooltip(reg.visible ? "Click to hide region" : "Click to show region");

            ImGui::SameLine(0.0f, 2.0f * dpi_scale_);
            char chip_txt[112];
            const std::string ctok = "C" + std::to_string(reg.col_min);
            const std::string rtok = "R" + std::to_string(reg.row_min);
            if (reg.name.find(ctok) != std::string::npos || reg.name.find(rtok) != std::string::npos) {
                std::snprintf(chip_txt, sizeof(chip_txt), "%s##rc", reg.name.c_str());
            } else {
                std::snprintf(chip_txt, sizeof(chip_txt), "%s (C%d-%d, R%d-%d)##rc",
                              reg.name.c_str(), reg.col_min, reg.col_max, reg.row_min, reg.row_max);
            }
            if (is_sel) {
                ImGui::PushStyleColor(ImGuiCol_Button, active_accent);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
            } else if (!reg.visible) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            }
            if (ImGui::SmallButton(chip_txt)) {
                selected_region_id_ = reg.id;
            }
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                zoom_to_region(reg);
            }
            if (is_sel) {
                ImGui::PopStyleColor(2);
            } else if (!reg.visible) {
                ImGui::PopStyleColor(1);
            }
            draw_help_tooltip("Click to select (Delete to remove); double-click to zoom.");

            ImGui::SameLine(0.0f, 1.0f);
            if (ImGui::SmallButton("x##rx")) {
                strip_del_idx = i;
            }
            draw_help_tooltip("Remove this region");

            ImGui::SameLine(0.0f, 6.0f);
            ImGui::PopID();
        }

        if (ImGui::SmallButton("Clear##ClrRegsStrip")) {
            regions_.clear();
            selected_region_id_ = -1;
            mark_regions_dirty();
            set_status("Cleared all regions.", false);
        }

        if (strip_del_idx >= 0) {
            remove_region_by_index(strip_del_idx);
        }
    }

    ImGui::EndChild();
    ImGui::EndChild();
}

void MasterboardApp::render_status_bar() {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f * dpi_scale_, 3.0f * dpi_scale_));
    ImGui::BeginChild("##BottomStatusBar", ImVec2(0.0f, 24.0f * dpi_scale_), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();

    push_mono_font();

    const float total_w = ImGui::GetContentRegionAvail().x;

    // ---- Left: Hovered Pixel Telemetry ----
    if (dataset_.is_loaded() && hover_valid_) {
        const auto& info = dataset_.info();
        int pid = hover_col_ * info.n_rows + hover_row_;
        float tot = dataset_.pixel_tot(hover_col_, hover_row_, charge_idx_, data_mode_);
        float lq  = dataset_.pixel_least_charge(hover_col_, hover_row_);
        bool dead = dataset_.pixel_is_dead(hover_col_, hover_row_);

        const char* st_str = dead ? "DEAD"
                                  : ((!is_finite_f(tot) || tot < 0.0f) ? "Omitted"
                                                                       : (tot > 0.0f ? "Active" : "ToT=0"));
        char tot_s[24], lq_s[24];
        if (is_finite_f(tot) && tot >= 0.0f) std::snprintf(tot_s, sizeof(tot_s), "%.2f BC", tot);
        else std::snprintf(tot_s, sizeof(tot_s), "NaN");
        if (is_finite_f(lq) && lq >= 0.0f) std::snprintf(lq_s, sizeof(lq_s), "%s", format_charge_short(lq).c_str());
        else std::snprintf(lq_s, sizeof(lq_s), "Never");

        ImGui::Text("(%3d,%3d) ID:%6d | ToT:%7s | Q_on:%5s |",
                    hover_col_, hover_row_, pid, tot_s, lq_s);
        ImGui::SameLine(0.0f, 4.0f);
        ImVec4 st_col = dead ? ImVec4(0.86f, 0.25f, 0.25f, 1.0f)
                             : (is_finite_f(tot) && tot > 0.0f
                                    ? (dark_mode_ ? ImVec4(0.36f, 0.76f, 0.50f, 1.0f) : ImVec4(0.10f, 0.50f, 0.26f, 1.0f))
                                    : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextColored(st_col, "%s", st_str);
    } else {
        ImGui::TextDisabled("Hover map for pixel telemetry | Right-click: menu | Right-drag: pan | Wheel: zoom");
    }
    float left_end_x = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;

    // ---- Center: Whole-Chip Summary ----
    if (dataset_.is_loaded()) {
        const auto& info = dataset_.info();
        const auto& cs = cached_chip_summary_.summary;
        char mid_buf[140];
        if (cs.has_value) {
            std::snprintf(mid_buf, sizeof(mid_buf),
                          "Chip: %.3f +/- %.3f BC | Med %.2f | Active %.1f%% | Dead %d",
                          cs.mean, cs.std_dev, cs.median, cs.hit_eff_pct, info.total_dead_pixels);
        } else {
            std::snprintf(mid_buf, sizeof(mid_buf),
                          "Chip: -- | Active %.1f%% | Dead %d",
                          cs.hit_eff_pct, info.total_dead_pixels);
        }
        float mid_w = ImGui::CalcTextSize(mid_buf).x;
        float mid_x = (std::max)(left_end_x + 14.0f * dpi_scale_, (total_w - mid_w) * 0.5f);
        if (mid_x + mid_w < total_w - 180.0f * dpi_scale_) {
            ImGui::SameLine(mid_x);
            ImGui::TextUnformatted(mid_buf);
            left_end_x = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
        }
    }

    // ---- Right: Status / Error or Active Dataset Meta ----
    std::string right_txt;
    ImVec4 right_col = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
    if (!status_msg_.empty() && (status_is_error_ || status_timer_ > 0.0)) {
        right_txt = status_is_error_ ? ("ERR: " + status_msg_) : status_msg_;
        if (right_txt.size() > 54) {
            right_txt = right_txt.substr(0, 51) + "...";
        }
        right_col = status_is_error_
                        ? ImVec4(0.88f, 0.28f, 0.28f, 1.0f)
                        : (dark_mode_ ? ImVec4(0.65f, 0.78f, 0.90f, 1.0f) : ImVec4(0.11f, 0.37f, 0.62f, 1.0f));
    } else if (dataset_.is_loaded()) {
        const auto& info = dataset_.info();
        const char* fmt_tag = info.is_json_source
                                  ? (info.is_json_sweep ? "[JSON Sweep]" : "[JSON 1Q]")
                                  : "[ROOT]";
        char rbuf[240];
        if (gpu_active_ && !hooks_.gpu_label.empty()) {
            std::snprintf(rbuf, sizeof(rbuf), "%s %s | DX11 (%.2f ms) | Load %.1f ms",
                          fmt_tag, info.filename.c_str(), last_gpu_ms_, info.load_time_ms);
        } else {
            std::snprintf(rbuf, sizeof(rbuf), "%s %s | %s (%.1f ms)",
                          fmt_tag, info.filename.c_str(), info.engine_used.c_str(), info.load_time_ms);
        }
        right_txt = rbuf;
    } else {
        right_txt = "No dataset";
    }

    float rw = ImGui::CalcTextSize(right_txt.c_str()).x;
    float rx = total_w - rw - 4.0f * dpi_scale_;
    if (rx > left_end_x + 10.0f * dpi_scale_) {
        ImGui::SameLine(rx);
        ImGui::TextColored(right_col, "%s", right_txt.c_str());
        if (!status_msg_.empty()) {
            if (ImGui::IsItemHovered()) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImGui::SetTooltip("%s\n(Click for full detail)", status_msg_.c_str());
            }
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                ImGui::OpenPopup("##StatusDetailPopup");
            }
        }
    }

    pop_mono_font();

    if (ImGui::BeginPopup("##StatusDetailPopup")) {
        ImGui::PushTextWrapPos(420.0f * dpi_scale_);
        ImGui::TextUnformatted(status_msg_.c_str());
        ImGui::PopTextWrapPos();
        ImGui::Separator();
        if (ImGui::SmallButton("Copy")) {
            ImGui::SetClipboardText(status_msg_.c_str());
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Close")) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    ImGui::EndChild();
}

void MasterboardApp::render_right_workbench(float panel_width, float panel_height) {
    ImGui::BeginChild("##RightWorkbench", ImVec2(panel_width, panel_height), ImGuiChildFlags_Borders);

    if (!dataset_.is_loaded()) {
        ImGui::TextDisabled("Open a calibration .root or .itkbin file to inspect regions, pixels, and dead-pixel maps.");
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
        if (ImGui::BeginTabItem("Always-Dead")) {
            render_tab_always_dead();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Profiles")) {
            render_tab_profiles();
            ImGui::EndTabItem();
        }
        {
            ImGuiTabItemFlags pub_flags = request_focus_pub_tab_ ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
            request_focus_pub_tab_ = false;
            if (ImGui::BeginTabItem("Export", nullptr, pub_flags)) {
                render_tab_publication_export();
                ImGui::EndTabItem();
            }
        }
        ImGui::EndTabBar();
    }

    ImGui::EndChild();
}

void MasterboardApp::render_tab_regions_compare() {
    const auto& info = dataset_.info();
    const int max_c = info.n_cols - 1;
    const int max_r = info.n_rows - 1;
    const ImVec4 active_accent = dark_mode_ ? ImVec4(0.176f, 0.427f, 0.639f, 1.0f)
                                            : ImVec4(0.106f, 0.369f, 0.620f, 1.0f);

    // ---- Presets & Custom ROI Bar ----
    ImGui::TextDisabled("Presets:");
    ImGui::SameLine();
    if (ImGui::SmallButton("Whole Chip")) apply_preset_whole_chip();
    ImGui::SameLine(0.0f, 4.0f);
    if (ImGui::SmallButton("Left / Right Halves")) apply_preset_lr_halves();
    ImGui::SameLine(0.0f, 4.0f);
    if (ImGui::SmallButton("Top / Bottom Halves")) apply_preset_tb_halves();
    ImGui::SameLine(0.0f, 4.0f);
    if (ImGui::SmallButton("Quadrants (2x2)")) apply_preset_quadrants();
    const float custom_roi_row_w = (120.0f + 78.0f + 16.0f) * dpi_scale_;
    const float remain_x = (ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) - ImGui::GetItemRectMax().x;
    if (remain_x >= custom_roi_row_w) {
        ImGui::SameLine(0.0f, 8.0f * dpi_scale_);
    }
    if (ImGui::SmallButton("+ Custom ROI...")) {
        ImGui::OpenPopup("##CustomROIPopup");
    }
    ImGui::SameLine(0.0f, 4.0f);
    if (ImGui::SmallButton("Clear All")) {
        regions_.clear();
        selected_region_id_ = -1;
        mark_regions_dirty();
    }

    if (ImGui::BeginPopup("##CustomROIPopup")) {
        ImGui::TextDisabled("Define Custom Rectangular ROI");
        ImGui::SetNextItemWidth(160.0f * dpi_scale_);
        ImGui::InputText("Name##NewRegName", new_reg_name_, sizeof(new_reg_name_));
        push_mono_font();
        ImGui::SetNextItemWidth(68.0f * dpi_scale_);
        ImGui::DragInt("##NewC0", &new_col_min_, 1.0f, 0, max_c, "C0 %d", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SameLine(0.0f, 4.0f);
        ImGui::SetNextItemWidth(68.0f * dpi_scale_);
        ImGui::DragInt("##NewC1", &new_col_max_, 1.0f, 0, max_c, "C1 %d", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SetNextItemWidth(68.0f * dpi_scale_);
        ImGui::DragInt("##NewR0", &new_row_min_, 1.0f, 0, max_r, "R0 %d", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SameLine(0.0f, 4.0f);
        ImGui::SetNextItemWidth(68.0f * dpi_scale_);
        ImGui::DragInt("##NewR1", &new_row_max_, 1.0f, 0, max_r, "R1 %d", ImGuiSliderFlags_AlwaysClamp);
        pop_mono_font();
        ImGui::ColorEdit4("Color##NewRegCol", new_reg_color_, ImGuiColorEditFlags_NoInputs);
        if (ImGui::Button("Add Region", ImVec2(110.0f * dpi_scale_, 0.0f))) {
            add_region(new_reg_name_, new_col_min_, new_col_max_, new_row_min_, new_row_max_, new_reg_color_);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    // ---- Active Regions Editable Table ----
    if (!regions_.empty()) {
        float list_h = (std::min)(130.0f, 26.0f + regions_.size() * 25.0f) * dpi_scale_;
        if (ImGui::BeginTable("##ActiveRegionsTbl", 7,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, list_h))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Vis",    ImGuiTableColumnFlags_WidthFixed, 26.0f * dpi_scale_);
            ImGui::TableSetupColumn("Clr",    ImGuiTableColumnFlags_WidthFixed, 24.0f * dpi_scale_);
            ImGui::TableSetupColumn("Region", ImGuiTableColumnFlags_WidthStretch, 1.3f);
            ImGui::TableSetupColumn("Cols",   ImGuiTableColumnFlags_WidthFixed, 108.0f * dpi_scale_);
            ImGui::TableSetupColumn("Rows",   ImGuiTableColumnFlags_WidthFixed, 108.0f * dpi_scale_);
            ImGui::TableSetupColumn("Pixels", ImGuiTableColumnFlags_WidthFixed, 60.0f * dpi_scale_);
            ImGui::TableSetupColumn("Del",    ImGuiTableColumnFlags_WidthFixed, 28.0f * dpi_scale_);
            ImGui::TableHeadersRow();

            int delete_idx = -1;
            for (int i = 0; i < static_cast<int>(regions_.size()); ++i) {
                auto& reg = regions_[i];
                ImGui::PushID(reg.id);
                ImGui::TableNextRow();
                if (reg.id == selected_region_id_) {
                    ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                           dark_mode_ ? IM_COL32(45, 109, 163, 45) : IM_COL32(27, 94, 158, 30));
                }

                ImGui::TableNextColumn();
                if (ImGui::Checkbox("##vis", &reg.visible)) {
                    mark_regions_dirty();
                }

                ImGui::TableNextColumn();
                if (ImGui::ColorEdit4("##clr", reg.color, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel)) {
                    mark_regions_dirty();
                }

                ImGui::TableNextColumn();
                char name_buf[64];
                std::snprintf(name_buf, sizeof(name_buf), "%s", reg.name.c_str());
                ImGui::SetNextItemWidth(-1.0f);
                if (ImGui::InputText("##rn", name_buf, sizeof(name_buf))) {
                    reg.name = name_buf;
                    mark_regions_dirty();
                }
                if (ImGui::IsItemActivated()) selected_region_id_ = reg.id;

                ImGui::TableNextColumn();
                push_mono_font();
                ImGui::SetNextItemWidth(48.0f * dpi_scale_);
                bool c_changed = ImGui::DragInt("##c0", &reg.col_min, 1.0f, 0, max_c, "%d", ImGuiSliderFlags_AlwaysClamp);
                ImGui::SameLine(0.0f, 2.0f);
                ImGui::SetNextItemWidth(48.0f * dpi_scale_);
                c_changed |= ImGui::DragInt("##c1", &reg.col_max, 1.0f, 0, max_c, "%d", ImGuiSliderFlags_AlwaysClamp);
                if (c_changed) {
                    if (reg.col_min > reg.col_max) std::swap(reg.col_min, reg.col_max);
                    mark_regions_dirty();
                }

                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(48.0f * dpi_scale_);
                bool r_changed = ImGui::DragInt("##r0", &reg.row_min, 1.0f, 0, max_r, "%d", ImGuiSliderFlags_AlwaysClamp);
                ImGui::SameLine(0.0f, 2.0f);
                ImGui::SetNextItemWidth(48.0f * dpi_scale_);
                r_changed |= ImGui::DragInt("##r1", &reg.row_max, 1.0f, 0, max_r, "%d", ImGuiSliderFlags_AlwaysClamp);
                if (r_changed) {
                    if (reg.row_min > reg.row_max) std::swap(reg.row_min, reg.row_max);
                    mark_regions_dirty();
                }

                ImGui::TableNextColumn();
                int npx = (reg.col_max - reg.col_min + 1) * (reg.row_max - reg.row_min + 1);
                ImGui::Text("%d", npx);
                pop_mono_font();

                ImGui::TableNextColumn();
                if (ImGui::SmallButton("x")) {
                    delete_idx = i;
                }

                ImGui::PopID();
            }

            if (delete_idx >= 0) {
                remove_region_by_index(delete_idx);
            }
            ImGui::EndTable();
        }
    } else {
        ImGui::TextDisabled("No regions defined. Drag a rectangle on the 2D chip map or select a preset.");
    }

    // ---- Specific Charges Selector ----
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Comparison Charges:");
    ImGui::SameLine();

    const double preset_qs[] = {1500.0, 3000.0, 6000.0, 9000.0, 15000.0, 30000.0};
    std::vector<int> shown_qidx;
    for (int pi = 0; pi < 6; ++pi) {
        const double pq = preset_qs[pi];
        int qidx = find_nearest_charge_idx(pq);
        if (std::find(shown_qidx.begin(), shown_qidx.end(), qidx) != shown_qidx.end()) continue;
        shown_qidx.push_back(qidx);
        auto it = std::find(selected_charges_.begin(), selected_charges_.end(), qidx);
        bool selected = (it != selected_charges_.end());
        if (selected) {
            ImGui::PushStyleColor(ImGuiCol_Button, active_accent);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        std::string lbl = format_charge_short(info.charges[qidx]) + "##sc" + std::to_string(pi);
        if (ImGui::SmallButton(lbl.c_str())) {
            if (selected) {
                selected_charges_.erase(it);
            } else {
                selected_charges_.push_back(qidx);
                std::sort(selected_charges_.begin(), selected_charges_.end());
            }
            ++hist_scale_gen_;
            mark_charge_dirty();
        }
        if (selected) ImGui::PopStyleColor(2);
        ImGui::SameLine(0.0f, 3.0f);
    }

    if (std::find(selected_charges_.begin(), selected_charges_.end(), charge_idx_) == selected_charges_.end()) {
        std::string pin_lbl = "+ " + format_charge_short(info.charges[charge_idx_]);
        if (ImGui::SmallButton(pin_lbl.c_str())) {
            selected_charges_.push_back(charge_idx_);
            std::sort(selected_charges_.begin(), selected_charges_.end());
            ++hist_scale_gen_;
            mark_charge_dirty();
        }
        ImGui::SameLine();
    }
    ImGui::NewLine();

    const bool reset_tab0 = (applied_plot_gen_[0] != plot_reset_gen_);
    const ImPlotCond plot_cond = reset_tab0 ? ImPlotCond_Always : ImPlotCond_Once;
    const double q_max_axis = (info.n_charges == 1 && !info.charges.empty())
                                  ? (std::max)(12000.0, info.charges.back() * 1.5)
                                  : ((!info.charges.empty() && info.charges.back() > 0.0)
                                         ? (info.charges.back() * 1.03)
                                         : 34000.0);

    // ---- ImPlot 1: Mean ToT vs Injected Charge (Empirical) ----
    ImGui::Checkbox("+/-1 sigma (RMS) band", &show_sigma_band_);
    draw_help_tooltip("Shaded band shows +/- 1 sample standard deviation (pixel-to-pixel RMS spread), not standard error of the mean.");
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset Scales##Tab0")) {
        ++plot_reset_gen_;
    }

    double mean_ymax = 15.8;
    if (reset_tab0) {
        double dmax = 0.0;
        for (const auto& rr : cached_reg_bundle_.regions) {
            for (const auto& pt : rr.full_curve) {
                if (pt.has_value) {
                    double hi = pt.mean + (show_sigma_band_ ? pt.std_dev : 0.0);
                    if (hi > dmax) dmax = hi;
                }
            }
        }
        mean_ymax = (std::max)(15.8, dmax * 1.05);
    }

    if (ImPlot::BeginPlot("Mean ToT vs Injected Charge", ImVec2(-1.0f, 340.0f * plot_height_scale_ * dpi_scale_))) {
        ImPlot::SetupAxes("Injected Charge [e-]", "Mean ToT [BC]");
        ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, q_max_axis, plot_cond);
        ImPlot::SetupAxisLimits(ImAxis_Y1, 0.0, mean_ymax, plot_cond);
        ImPlot::SetupLegend(ImPlotLocation_NorthWest, ImPlotLegendFlags_None);

        double cur_q = info.charges[charge_idx_];
        ImPlotSpec vspec;
        vspec.LineColor = dark_mode_ ? ImVec4(0.85f, 0.72f, 0.25f, 0.80f) : ImVec4(0.65f, 0.45f, 0.05f, 0.80f);
        vspec.LineWeight = 1.3f;
        vspec.Flags = ImPlotItemFlags_NoLegend | ImPlotItemFlags_NoFit;
        ImPlot::PlotInfLines("##CurrentQ", &cur_q, 1, vspec);
        ImPlot::TagX(cur_q, vspec.LineColor, "%s", format_charge_short(cur_q).c_str());

        for (const auto& rr : cached_reg_bundle_.regions) {
            const int n = static_cast<int>(rr.full_curve.size());
            if (n <= 0) continue;
            std::vector<double> xs(n), ys(n), y_lo(n), y_hi(n);
            for (int i = 0; i < n; ++i) {
                xs[i] = rr.full_curve[i].charge;
                if (rr.full_curve[i].has_value) {
                    ys[i]   = rr.full_curve[i].mean;
                    y_lo[i] = (std::max)(0.0, rr.full_curve[i].mean - rr.full_curve[i].std_dev);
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
                sspec.FillAlpha = 0.15f;
                sspec.Flags = ImPlotItemFlags_NoLegend;
                std::string sid = rr.region.name + "##band" + std::to_string(rr.region.id);
                int seg_start = -1;
                for (int i = 0; i <= n; ++i) {
                    const bool ok = (i < n && std::isfinite(y_lo[i]) && std::isfinite(y_hi[i]));
                    if (ok && seg_start < 0) {
                        seg_start = i;
                    } else if (!ok && seg_start >= 0) {
                        const int seg_len = i - seg_start;
                        if (seg_len >= 2) {
                            ImPlot::PlotShaded(sid.c_str(), xs.data() + seg_start,
                                               y_lo.data() + seg_start, y_hi.data() + seg_start,
                                               seg_len, sspec);
                        }
                        seg_start = -1;
                    }
                }
            }
            ImPlotSpec lspec;
            lspec.LineColor = col;
            lspec.LineWeight = 1.8f;
            lspec.Marker = ImPlotMarker_Circle;
            lspec.MarkerSize = (n == 1) ? 6.0f : 2.8f;
            lspec.Flags = ImPlotLineFlags_None;
            std::string lid = rr.region.name + "##reg" + std::to_string(rr.region.id);
            if (n == 1 && rr.full_curve[0].has_value) {
                if (show_sigma_band_ && rr.full_curve[0].std_dev > 0.0) {
                    double sd = rr.full_curve[0].std_dev;
                    ImPlotSpec espec;
                    espec.LineColor = col;
                    espec.LineWeight = 1.6f;
                    espec.Flags = ImPlotItemFlags_NoLegend;
                    std::string eid = "##eb" + std::to_string(rr.region.id);
                    ImPlot::PlotErrorBars(eid.c_str(), xs.data(), ys.data(), &sd, 1, espec);
                }
                lspec.MarkerFillColor = col;
                ImPlot::PlotScatter(lid.c_str(), xs.data(), ys.data(), 1, lspec);
            } else {
                ImPlot::PlotLine(lid.c_str(), xs.data(), ys.data(), n, lspec);
            }
        }

        ImPlot::EndPlot();
    }

    // ---- ImPlot 2: Overlaid 0.1-BC ToT Distribution at Current Charge ----
    if (ImGui::Checkbox("Probability Density [1 / BC]", &hist_as_density_)) {
        ++hist_scale_gen_;
    }
    draw_help_tooltip("Probability density integrates to 1.0 over ToT: sum(density * 0.1 BC) = 1.\n"
                      "Because bin width is 0.1 BC, sharp peaks can exceed 1.0 (up to 10.0 [1/BC]).\n"
                      "Uncheck to view raw pixel counts per 0.1 BC bin.");
    ImGui::SameLine();
    ImGui::TextDisabled("Q = %s", format_charge(info.charges[charge_idx_]).c_str());

    int cur_slot = -1;
    for (int k = 0; k < static_cast<int>(cached_reg_bundle_.charge_indices.size()); ++k) {
        if (cached_reg_bundle_.charge_indices[k] == charge_idx_) {
            cur_slot = k;
            break;
        }
    }

    int hist0_overflow = 0;
    if (cur_slot >= 0) {
        for (const auto& rr : cached_reg_bundle_.regions) {
            if (cur_slot < static_cast<int>(rr.at_charges.size())) {
                hist0_overflow = (std::max)(hist0_overflow, rr.at_charges[cur_slot].hist_overflow);
            }
        }
    }
    if (hist0_overflow > 0) {
        ImGui::SameLine();
        ImVec4 warn_c = dark_mode_ ? ImVec4(0.92f, 0.70f, 0.25f, 1.0f) : ImVec4(0.72f, 0.44f, 0.04f, 1.0f);
        ImGui::TextColored(warn_c, "| Overflow: %d px >= 16 BC", hist0_overflow);
        draw_help_tooltip("Pixels with ToT >= 16.0 BC are included in Mean/Std/Max but fall outside the 0..16 BC histogram axis.");
    }

    const bool reset_hist0 = reset_tab0 || (applied_hist_gen_[0] != hist_scale_gen_) || (last_hist_q_ != charge_idx_);
    const ImPlotCond hist0_y_cond = reset_hist0 ? ImPlotCond_Always : ImPlotCond_Once;
    double hist0_ymax = hist_as_density_ ? 1.0 : 100.0;
    if (reset_hist0 && cur_slot >= 0) {
        std::vector<double> all_bins;
        all_bins.reserve(cached_reg_bundle_.regions.size() * HIST_BINS);
        for (const auto& rr : cached_reg_bundle_.regions) {
            if (cur_slot >= static_cast<int>(rr.at_charges.size())) continue;
            const auto& dcs = rr.at_charges[cur_slot];
            if (hist_as_density_) {
                all_bins.insert(all_bins.end(), dcs.hist_density.begin(), dcs.hist_density.end());
            } else {
                for (int c : dcs.hist_counts) all_bins.push_back(static_cast<double>(c));
            }
        }
        hist0_ymax = compute_robust_hist_ymax(all_bins, hist_as_density_ ? 0.5 : 10.0);
    }

    if (ImPlot::BeginPlot("ToT Distribution @ Active Charge (0.1 BC Bins)", ImVec2(-1.0f, 290.0f * plot_height_scale_ * dpi_scale_))) {
        ImPlot::SetupAxes("ToT [BC]", hist_as_density_ ? "Density [1/BC]" : "Count");
        ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, 16.0, plot_cond);
        ImPlot::SetupAxisLimits(ImAxis_Y1, 0.0, hist0_ymax, hist0_y_cond);
        ImPlot::SetupLegend(ImPlotLocation_NorthEast, ImPlotLegendFlags_None);

        const auto& xs = hist_bin_edges();
        if (cur_slot >= 0) {
            for (const auto& rr : cached_reg_bundle_.regions) {
                if (cur_slot >= static_cast<int>(rr.at_charges.size())) continue;
                const auto& dcs = rr.at_charges[cur_slot];
                ImVec4 col = to_imvec4(rr.region.color, 1.0f);
                ImPlotSpec hspec;
                hspec.LineColor = col;
                hspec.LineWeight = 1.6f;
                hspec.FillColor = col;
                hspec.FillAlpha = 0.20f;
                hspec.Flags = ImPlotStairsFlags_Shaded;
                std::string hid = rr.region.name + "##hist" + std::to_string(rr.region.id);
                if (hist_as_density_ && static_cast<int>(dcs.hist_density.size()) == HIST_BINS) {
                    std::vector<double> vals(HIST_BINS + 1);
                    std::copy(dcs.hist_density.begin(), dcs.hist_density.end(), vals.begin());
                    vals[HIST_BINS] = dcs.hist_density.back();
                    ImPlot::PlotStairs(hid.c_str(), xs.data(), vals.data(), HIST_BINS + 1, hspec);
                } else if (static_cast<int>(dcs.hist_counts.size()) == HIST_BINS) {
                    std::vector<double> cnts(HIST_BINS + 1);
                    for (int b = 0; b < HIST_BINS; ++b) cnts[b] = static_cast<double>(dcs.hist_counts[b]);
                    cnts[HIST_BINS] = cnts[HIST_BINS - 1];
                    ImPlot::PlotStairs(hid.c_str(), xs.data(), cnts.data(), HIST_BINS + 1, hspec);
                }
            }
        }
        ImPlot::EndPlot();
    }
    if (reset_hist0) {
        applied_hist_gen_[0] = hist_scale_gen_;
        last_hist_q_ = charge_idx_;
    }

    // ---- ImPlot 3: Pairwise Delta <ToT> Curve ----
    if (cached_reg_bundle_.regions.size() >= 2) {
        const auto& regs = cached_reg_bundle_.regions;
        int nr = static_cast<int>(regs.size());
        int idx_a = 0, idx_b = 1;
        resolve_diff_pair_indices(idx_a, idx_b);
        const int prev_diff_a = diff_reg_a_id_;
        const int prev_diff_b = diff_reg_b_id_;
        diff_reg_a_id_ = regs[idx_a].region.id;
        diff_reg_b_id_ = regs[idx_b].region.id;
        if (prev_diff_a != diff_reg_a_id_ || prev_diff_b != diff_reg_b_id_) {
            ++diff_scale_gen_;
        }

        const auto& ca = regs[idx_a].full_curve;
        const auto& cb = regs[idx_b].full_curve;
        int n = static_cast<int>((std::min)(ca.size(), cb.size()));
        std::vector<double> xs(n), ds(n), se_vals(n, std::numeric_limits<double>::quiet_NaN());
        std::vector<double> err_xs, err_ys, err_se, range_vals;
        err_xs.reserve(n);
        err_ys.reserve(n);
        err_se.reserve(n);
        range_vals.reserve(n * 2);

        bool any_overlapping = false;
        bool cur_valid = false, cur_se_valid = false, cur_overlap = false;
        double cur_delta = 0.0, cur_se = 0.0, cur_sa = 0.0, cur_sb = 0.0;
        double cur_mean_a = 0.0, cur_mean_b = 0.0;
        int cur_na = 0, cur_nb = 0;

        for (int i = 0; i < n; ++i) {
            xs[i] = ca[i].charge;
            if (ca[i].has_value && cb[i].has_value) {
                const double d = cb[i].mean - ca[i].mean;
                ds[i] = d;
                double se = 0.0;
                bool se_ok = false;
                bool overlap = false;
                dataset_.compute_pairwise_delta_se(
                    regs[idx_a].region, regs[idx_b].region, i, data_mode_, include_zero_,
                    ca[i], cb[i], se, se_ok, overlap);
                if (overlap) any_overlapping = true;
                if (se_ok) {
                    se_vals[i] = se;
                }
                const double se_pad = se_ok ? se : 0.0;
                range_vals.push_back(d - se_pad);
                range_vals.push_back(d + se_pad);
                if (se_ok && se > 0.0) {
                    err_xs.push_back(xs[i]);
                    err_ys.push_back(d);
                    err_se.push_back(se);
                }
                if (i == charge_idx_) {
                    cur_valid = true;
                    cur_delta = d;
                    cur_se = se;
                    cur_se_valid = se_ok;
                    cur_overlap = overlap;
                    cur_mean_a = ca[i].mean;
                    cur_mean_b = cb[i].mean;
                    cur_sa = ca[i].std_dev;
                    cur_sb = cb[i].std_dev;
                    cur_na = ca[i].valid_count;
                    cur_nb = cb[i].valid_count;
                }
            } else {
                ds[i] = std::numeric_limits<double>::quiet_NaN();
            }
        }

        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Delta:");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(140.0f * dpi_scale_);
        if (ImGui::BeginCombo("##DiffB", regs[idx_b].region.name.c_str())) {
            for (int i = 0; i < nr; ++i) {
                ImGui::PushID(i);
                if (ImGui::Selectable(regs[i].region.name.c_str(), i == idx_b)) {
                    diff_reg_b_id_ = regs[i].region.id;
                    if (diff_reg_b_id_ == diff_reg_a_id_ && nr >= 2) {
                        diff_reg_a_id_ = regs[(i + 1) % nr].region.id;
                    }
                    ++diff_scale_gen_;
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("-");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(140.0f * dpi_scale_);
        if (ImGui::BeginCombo("##DiffA", regs[idx_a].region.name.c_str())) {
            for (int i = 0; i < nr; ++i) {
                ImGui::PushID(i);
                if (ImGui::Selectable(regs[i].region.name.c_str(), i == idx_a)) {
                    diff_reg_a_id_ = regs[i].region.id;
                    if (diff_reg_a_id_ == diff_reg_b_id_ && nr >= 2) {
                        diff_reg_b_id_ = regs[(i + 1) % nr].region.id;
                    }
                    ++diff_scale_gen_;
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }

        // Controls & live Delta +/- Stat. SE readout
        ImGui::Checkbox("+/-1 Stat. SE bars", &show_delta_se_bars_);
        draw_help_tooltip("Draw +/-1 statistical Standard Error bars on the Delta curve.");
        {
            const float rem_d = (ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) - ImGui::GetItemRectMax().x;
            if (rem_d >= 290.0f * dpi_scale_) {
                ImGui::SameLine(0.0f, 10.0f * dpi_scale_);
            }
        }
        push_mono_font();
        ImGui::AlignTextToFramePadding();
        if (cur_valid) {
            ImVec4 dc = cur_delta >= 0.0
                ? (dark_mode_ ? ImVec4(0.36f, 0.76f, 0.50f, 1.0f) : ImVec4(0.10f, 0.50f, 0.26f, 1.0f))
                : (dark_mode_ ? ImVec4(0.88f, 0.40f, 0.38f, 1.0f) : ImVec4(0.72f, 0.16f, 0.16f, 1.0f));
            if (cur_se_valid) {
                ImGui::TextColored(dc, "Delta @ Q = %+.4f", cur_delta);
                ImGui::SameLine(0.0f, 4.0f);
                ImGui::Text("+/- %.4f BC (Stat. SE%s)", cur_se, cur_overlap ? ", overlap" : "");
            } else {
                ImGui::TextColored(dc, "Delta @ Q = %+.4f BC", cur_delta);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::Text("Q = %s", format_charge(info.charges[charge_idx_]).c_str());
                ImGui::Text("Mean A: %.4f +/- %.4f BC (N=%d)", cur_mean_a, cur_sa, cur_na);
                ImGui::Text("Mean B: %.4f +/- %.4f BC (N=%d)", cur_mean_b, cur_sb, cur_nb);
                if (cur_se_valid) {
                    ImGui::Text("Stat. SE = %.5f BC%s", cur_se,
                                cur_overlap ? " (overlapping regions, cov-adjusted)" : "");
                }
                ImGui::EndTooltip();
            }
        } else {
            ImGui::TextDisabled("Delta @ Q = --");
        }
        pop_mono_font();

        const bool reset_diff = reset_tab0 || (applied_diff_gen_ != diff_scale_gen_);
        const ImPlotCond diff_y_cond = reset_diff ? ImPlotCond_Always : ImPlotCond_Once;
        double diff_ylo = -1.0, diff_yhi = 1.0;
        if (reset_diff) {
            compute_robust_y_range(range_vals, false, diff_ylo, diff_yhi, 0.25);
        }

        auto draw_delta_hover_tooltip = [&]() {
            if (!ImPlot::IsPlotHovered() || n <= 0) return;
            const double mx = ImPlot::GetPlotMousePos().x;
            int best_i = -1;
            double best_dist = (std::numeric_limits<double>::max)();
            for (int i = 0; i < n; ++i) {
                if (!std::isfinite(ds[i])) continue;
                const double dist = std::fabs(xs[i] - mx);
                if (dist < best_dist) {
                    best_dist = dist;
                    best_i = i;
                }
            }
            if (best_i >= 0) {
                const auto& pa = ca[best_i];
                const auto& pb = cb[best_i];
                const double d = ds[best_i];
                const double se = std::isfinite(se_vals[best_i]) ? se_vals[best_i] : 0.0;
                ImGui::BeginTooltip();
                ImGui::Text("Q = %s", format_charge(xs[best_i]).c_str());
                if (std::isfinite(se_vals[best_i])) {
                    ImGui::Text("Delta (B - A) = %+.4f +/- %.4f BC (Stat. SE)", d, se);
                } else {
                    ImGui::Text("Delta (B - A) = %+.4f BC", d);
                }
                ImGui::Text("A: %.4f BC (N=%d) | B: %.4f BC (N=%d)",
                            pa.mean, pa.valid_count, pb.mean, pb.valid_count);
                if (any_overlapping) {
                    ImGui::TextDisabled("Overlapping regions (cov-adjusted SE)");
                }
                ImGui::EndTooltip();
            }
        };

        if (ImPlot::BeginPlot("Delta Mean ToT (B - A)", ImVec2(-1.0f, 320.0f * plot_height_scale_ * dpi_scale_))) {
            ImPlot::SetupAxes("Injected Charge [e-]", "Delta <ToT> [BC]");
            ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, q_max_axis, plot_cond);
            ImPlot::SetupAxisLimits(ImAxis_Y1, diff_ylo, diff_yhi, diff_y_cond);
            ImPlot::SetupLegend(ImPlotLocation_SouthEast, ImPlotLegendFlags_None);

            double zero_y = 0.0;
            ImPlotSpec zspec;
            zspec.LineColor = ImVec4(0.55f, 0.55f, 0.58f, 0.60f);
            zspec.LineWeight = 1.0f;
            zspec.Flags = ImPlotInfLinesFlags_Horizontal | ImPlotItemFlags_NoLegend | ImPlotItemFlags_NoFit;
            ImPlot::PlotInfLines("##ZeroRef", &zero_y, 1, zspec);

            double cur_q = info.charges[charge_idx_];
            ImPlotSpec vspec;
            vspec.LineColor = dark_mode_ ? ImVec4(0.85f, 0.72f, 0.25f, 0.75f) : ImVec4(0.65f, 0.45f, 0.05f, 0.75f);
            vspec.LineWeight = 1.2f;
            vspec.Flags = ImPlotItemFlags_NoLegend | ImPlotItemFlags_NoFit;
            ImPlot::PlotInfLines("##CurQDiff", &cur_q, 1, vspec);

            ImPlotSpec dspec;
            dspec.LineColor = ImVec4(0.85f, 0.45f, 0.14f, 1.0f);
            dspec.LineWeight = 1.8f;
            dspec.Marker = ImPlotMarker_Diamond;
            dspec.MarkerSize = (n == 1) ? 6.5f : 2.4f;
            dspec.Flags = ImPlotLineFlags_None;
            std::string dtitle = regs[idx_b].region.name + " - " + regs[idx_a].region.name +
                                 (show_delta_se_bars_ ? " (+/- 1 Stat. SE)" : "");
            if (n == 1) {
                dspec.MarkerFillColor = dspec.LineColor;
                ImPlot::PlotScatter(dtitle.c_str(), xs.data(), ds.data(), n, dspec);
            } else {
                ImPlot::PlotLine(dtitle.c_str(), xs.data(), ds.data(), n, dspec);
            }

            if (show_delta_se_bars_ && !err_xs.empty()) {
                ImPlotSpec espec;
                espec.LineColor = dark_mode_ ? ImVec4(1.0f, 0.78f, 0.35f, 0.92f)
                                             : ImVec4(0.55f, 0.14f, 0.05f, 0.92f);
                espec.LineWeight = 1.4f;
                espec.Size = 4.0f;
                espec.Flags = ImPlotItemFlags_NoLegend;
                ImPlot::PlotErrorBars("##DeltaSE", err_xs.data(), err_ys.data(), err_se.data(),
                                      static_cast<int>(err_xs.size()), espec);
            }

            draw_delta_hover_tooltip();
            ImPlot::EndPlot();
        }

        if (reset_diff) {
            applied_diff_gen_ = diff_scale_gen_;
        }
    }
    if (reset_tab0) {
        applied_plot_gen_[0] = plot_reset_gen_;
    }

    // ---- Region Summary Table ----
    if (ImGui::CollapsingHeader("Region Summary (Selected Charges)", ImGuiTreeNodeFlags_DefaultOpen)) {
        push_mono_font();
        if (ImGui::BeginTable("##RegCompTbl", 9,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX |
                              ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, 160.0f * dpi_scale_))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Charge",   ImGuiTableColumnFlags_WidthFixed, 64.0f * dpi_scale_);
            ImGui::TableSetupColumn("Region",   ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableSetupColumn("Pixels",   ImGuiTableColumnFlags_WidthFixed, 56.0f * dpi_scale_);
            ImGui::TableSetupColumn("Active",   ImGuiTableColumnFlags_WidthFixed, 56.0f * dpi_scale_);
            ImGui::TableSetupColumn("Active%",  ImGuiTableColumnFlags_WidthFixed, 58.0f * dpi_scale_);
            ImGui::TableSetupColumn("Dead",     ImGuiTableColumnFlags_WidthFixed, 46.0f * dpi_scale_);
            ImGui::TableSetupColumn("Mean",     ImGuiTableColumnFlags_WidthFixed, 56.0f * dpi_scale_);
            ImGui::TableSetupColumn("Std",      ImGuiTableColumnFlags_WidthFixed, 54.0f * dpi_scale_);
            ImGui::TableSetupColumn("Median",   ImGuiTableColumnFlags_WidthFixed, 56.0f * dpi_scale_);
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
                                               dark_mode_ ? IM_COL32(45, 109, 163, 50) : IM_COL32(27, 94, 158, 32));
                    }
                    ImGui::TableNextColumn();
                    ImGui::Text("%s%s", format_charge_short(s.charge).c_str(), is_cur ? "*" : "");
                    ImGui::TableNextColumn();
                    ImGui::TextColored(to_imvec4(rr.region.color, 1.0f), "%s", rr.region.name.c_str());
                    ImGui::TableNextColumn(); ImGui::Text("%d", rr.n_pixels);
                    ImGui::TableNextColumn(); ImGui::Text("%d", s.active_count);
                    ImGui::TableNextColumn();
                    if (s.missing_count > 0) {
                        ImGui::Text("%.1f*", s.hit_eff_pct);
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("Active of total: %.2f%% (%d / %d)\nActive of present: %.2f%% (%d omitted as NaN in Raw mode)",
                                              s.hit_eff_pct, s.active_count, rr.n_pixels,
                                              s.present_active_pct, s.missing_count);
                        }
                    } else {
                        ImGui::Text("%.1f", s.hit_eff_pct);
                        draw_help_tooltip("Fraction of region pixels with ToT > 0 at this charge.");
                    }
                    ImGui::TableNextColumn(); ImGui::Text("%d", rr.n_dead_all_pulses);
                    ImGui::TableNextColumn();
                    if (s.has_value) {
                        ImGui::Text("%.3f", s.mean);
                        if (s.valid_count > 1 && ImGui::IsItemHovered()) {
                            const double sem = s.std_dev / std::sqrt(static_cast<double>(s.valid_count));
                            ImGui::SetTooltip("Mean = %.4f +/- %.4f BC (Stat. SE = Std / sqrt(%d))",
                                              s.mean, sem, s.valid_count);
                        }
                    } else {
                        ImGui::TextDisabled("--");
                    }
                    ImGui::TableNextColumn();
                    if (s.has_value) ImGui::Text("%.3f", s.std_dev); else ImGui::TextDisabled("--");
                    ImGui::TableNextColumn();
                    if (s.has_value) ImGui::Text("%.3f", s.median); else ImGui::TextDisabled("--");
                }
            }
            ImGui::EndTable();
        }
        pop_mono_font();
    }

    // ---- Pairwise Region Differences Table (collapsed by default) ----
    if (!cached_reg_bundle_.pairwise.empty() &&
        ImGui::CollapsingHeader("Pairwise Region Differences (B - A)")) {
        push_mono_font();
        if (ImGui::BeginTable("##PairwiseTbl", 8,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX |
                              ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, 135.0f * dpi_scale_))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Charge",   ImGuiTableColumnFlags_WidthFixed, 56.0f * dpi_scale_);
            ImGui::TableSetupColumn("Pair",     ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableSetupColumn("Mean A",   ImGuiTableColumnFlags_WidthFixed, 54.0f * dpi_scale_);
            ImGui::TableSetupColumn("Mean B",   ImGuiTableColumnFlags_WidthFixed, 54.0f * dpi_scale_);
            ImGui::TableSetupColumn("Delta",    ImGuiTableColumnFlags_WidthFixed, 64.0f * dpi_scale_);
            ImGui::TableSetupColumn("+/-SE",    ImGuiTableColumnFlags_WidthFixed, 58.0f * dpi_scale_);
            ImGui::TableSetupColumn("Ratio",    ImGuiTableColumnFlags_WidthFixed, 54.0f * dpi_scale_);
            ImGui::TableSetupColumn("% Off",    ImGuiTableColumnFlags_WidthFixed, 58.0f * dpi_scale_);
            ImGui::TableHeadersRow();

            for (const auto& pw : cached_reg_bundle_.pairwise) {
                ImGui::TableNextRow();
                if (pw.charge_idx == charge_idx_) {
                    ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                           dark_mode_ ? IM_COL32(45, 109, 163, 50) : IM_COL32(27, 94, 158, 32));
                }
                ImGui::TableNextColumn(); ImGui::Text("%s", format_charge_short(pw.charge).c_str());
                ImGui::TableNextColumn(); ImGui::Text("%s - %s", pw.name_b.c_str(), pw.name_a.c_str());
                ImGui::TableNextColumn();
                if (pw.valid) ImGui::Text("%.3f", pw.mean_a); else ImGui::TextDisabled("--");
                ImGui::TableNextColumn();
                if (pw.valid) ImGui::Text("%.3f", pw.mean_b); else ImGui::TextDisabled("--");
                ImGui::TableNextColumn();
                if (pw.valid) {
                    ImVec4 dc = pw.delta >= 0.0
                                    ? (dark_mode_ ? ImVec4(0.36f, 0.76f, 0.50f, 1.0f) : ImVec4(0.10f, 0.50f, 0.26f, 1.0f))
                                    : (dark_mode_ ? ImVec4(0.88f, 0.40f, 0.38f, 1.0f) : ImVec4(0.72f, 0.16f, 0.16f, 1.0f));
                    ImGui::TextColored(dc, "%+.4f", pw.delta);
                } else {
                    ImGui::TextDisabled("--");
                }
                ImGui::TableNextColumn();
                if (pw.valid && pw.delta_se_valid) {
                    ImGui::Text("%.4f", pw.delta_se);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Delta = %+.4f +/- %.4f BC%s",
                                          pw.delta, pw.delta_se,
                                          pw.overlapping ? " (overlapping regions, cov-adjusted SE)" : "");
                    }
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
        pop_mono_font();
    }
}

void MasterboardApp::render_tab_pixel_inspector() {
    const auto& info = dataset_.info();
    const int max_c = info.n_cols - 1;
    const int max_r = info.n_rows - 1;

    // Quick pin row (synced with the left-panel Pixel Coord Bar)
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Col");
    ImGui::SameLine(0.0f, 3.0f);
    push_mono_font();
    ImGui::SetNextItemWidth(64.0f * dpi_scale_);
    bool enter_c = ImGui::InputInt("##InspCol", &pin_col_input_, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue);
    bool edit_c  = ImGui::IsItemDeactivatedAfterEdit();
    pop_mono_font();
    if (enter_c || edit_c) {
        pin_col_input_ = std::clamp(pin_col_input_, 0, max_c);
        pin_id_input_  = pin_col_input_ * info.n_rows + pin_row_input_;
        if (enter_c) pin_pixel(pin_col_input_, pin_row_input_);
    }

    ImGui::SameLine(0.0f, 5.0f);
    ImGui::TextDisabled("Row");
    ImGui::SameLine(0.0f, 3.0f);
    push_mono_font();
    ImGui::SetNextItemWidth(64.0f * dpi_scale_);
    bool enter_r = ImGui::InputInt("##InspRow", &pin_row_input_, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue);
    bool edit_r  = ImGui::IsItemDeactivatedAfterEdit();
    pop_mono_font();
    if (enter_r || edit_r) {
        pin_row_input_ = std::clamp(pin_row_input_, 0, max_r);
        pin_id_input_  = pin_col_input_ * info.n_rows + pin_row_input_;
        if (enter_r) pin_pixel(pin_col_input_, pin_row_input_);
    }

    ImGui::SameLine(0.0f, 4.0f);
    if (ImGui::Button("Pin")) {
        pin_pixel(pin_col_input_, pin_row_input_);
    }
    ImGui::SameLine(0.0f, 3.0f);
    if (ImGui::Button("Go")) {
        pin_pixel(pin_col_input_, pin_row_input_);
        zoom_to_pixel(pin_col_input_, pin_row_input_, 20.0);
    }

    const float id_group_w = 240.0f * dpi_scale_;
    const float insp_remain_x = (ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) - ImGui::GetItemRectMax().x;
    if (insp_remain_x >= id_group_w) {
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
    } else {
        ImGui::AlignTextToFramePadding();
    }
    ImGui::TextDisabled("ID");
    ImGui::SameLine(0.0f, 3.0f);
    push_mono_font();
    ImGui::SetNextItemWidth(78.0f * dpi_scale_);
    bool enter_id = ImGui::InputInt("##InspID", &pin_id_input_, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue);
    bool edit_id  = ImGui::IsItemDeactivatedAfterEdit();
    pop_mono_font();
    if (enter_id || edit_id) {
        pin_id_input_  = std::clamp(pin_id_input_, 0, info.total_pixels - 1);
        pin_col_input_ = pin_id_input_ / info.n_rows;
        pin_row_input_ = pin_id_input_ % info.n_rows;
        if (enter_id) pin_pixel(pin_col_input_, pin_row_input_);
    }

    ImGui::SameLine(0.0f, 4.0f);
    if (ImGui::Button("Pin ID")) {
        pin_id_input_  = std::clamp(pin_id_input_, 0, info.total_pixels - 1);
        pin_col_input_ = pin_id_input_ / info.n_rows;
        pin_row_input_ = pin_id_input_ % info.n_rows;
        pin_pixel(pin_col_input_, pin_row_input_);
    }

    ImGui::SameLine(0.0f, 8.0f);
    if (ImGui::Button("Clear Pins")) {
        pinned_pixels_.clear();
        mark_pixels_dirty();
    }

    // ---- Pinned Pixels Table ----
    if (!pinned_pixels_.empty()) {
        float h = (std::min)(125.0f, 26.0f + pinned_pixels_.size() * 24.0f) * dpi_scale_;
        push_mono_font();
        if (ImGui::BeginTable("##PinnedPxTbl", 8,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, h))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Clr",      ImGuiTableColumnFlags_WidthFixed, 24.0f * dpi_scale_);
            ImGui::TableSetupColumn("(C, R)",   ImGuiTableColumnFlags_WidthFixed, 76.0f * dpi_scale_);
            ImGui::TableSetupColumn("pixID",    ImGuiTableColumnFlags_WidthFixed, 68.0f * dpi_scale_);
            ImGui::TableSetupColumn("Status",   ImGuiTableColumnFlags_WidthFixed, 60.0f * dpi_scale_);
            ImGui::TableSetupColumn("Turn-on Q",ImGuiTableColumnFlags_WidthFixed, 82.0f * dpi_scale_);
            ImGui::TableSetupColumn("ToT @ Q",  ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("View",     ImGuiTableColumnFlags_WidthFixed, 42.0f * dpi_scale_);
            ImGui::TableSetupColumn("Del",      ImGuiTableColumnFlags_WidthFixed, 28.0f * dpi_scale_);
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
                ImGui::Text("(%d,%d)", pin.col, pin.row);

                ImGui::TableNextColumn();
                ImGui::Text("%d", pin.pix_id);

                ImGui::TableNextColumn();
                bool dead = rep ? rep->is_dead_all_pulses : dataset_.pixel_is_dead(pin.col, pin.row);
                ImGui::TextColored(dead ? ImVec4(0.86f, 0.25f, 0.25f, 1.0f)
                                        : (dark_mode_ ? ImVec4(0.36f, 0.76f, 0.50f, 1.0f) : ImVec4(0.10f, 0.50f, 0.26f, 1.0f)),
                                   "%s", dead ? "DEAD" : "Alive");

                ImGui::TableNextColumn();
                if (rep && rep->has_least_charge) {
                    ImGui::Text("%s", format_charge(rep->least_charge).c_str());
                } else {
                    ImGui::TextDisabled("Never");
                }

                ImGui::TableNextColumn();
                float cur_tot = dataset_.pixel_tot(pin.col, pin.row, charge_idx_, data_mode_);
                if (is_finite_f(cur_tot) && cur_tot >= 0.0f) ImGui::Text("%.3f BC", cur_tot);
                else ImGui::TextDisabled("--");

                ImGui::TableNextColumn();
                if (ImGui::SmallButton("Zoom")) {
                    zoom_to_pixel(pin.col, pin.row, 20.0);
                }

                ImGui::TableNextColumn();
                if (ImGui::SmallButton("x")) del_idx = i;
                ImGui::PopID();
            }
            if (del_idx >= 0) remove_pinned_pixel(del_idx);
            ImGui::EndTable();
        }
        pop_mono_font();
    } else {
        ImGui::TextDisabled("No pixels pinned. Enter coordinates above or click pixels in Pick Pixel mode.");
    }

    // ---- ImPlot: Pixel vs Region & Whole-Chip Traces ----
    const bool reset_tab1 = (applied_plot_gen_[1] != plot_reset_gen_);
    const ImPlotCond plot_cond = reset_tab1 ? ImPlotCond_Always : ImPlotCond_Once;
    const double q_max_axis = (info.n_charges == 1 && !info.charges.empty())
                                  ? (std::max)(12000.0, info.charges.back() * 1.5)
                                  : ((!info.charges.empty() && info.charges.back() > 0.0)
                                         ? (info.charges.back() * 1.03)
                                         : 34000.0);

    ImGui::Checkbox("Show Stored TTree Points (Raw)", &show_raw_markers_);
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset Scale##Tab1")) {
        ++plot_reset_gen_;
    }

    double pix_ymax = 15.8;
    if (reset_tab1) {
        double pmax = 0.0;
        for (const auto& pt : cached_whole_chip_.full_curve) {
            if (pt.has_value && pt.mean > pmax) pmax = pt.mean;
        }
        for (const auto& rr : cached_reg_bundle_.regions) {
            for (const auto& pt : rr.full_curve) {
                if (pt.has_value && pt.mean > pmax) pmax = pt.mean;
            }
        }
        for (const auto& rep : cached_pixel_reports_) {
            for (float v : rep.curve_zoh) {
                if (std::isfinite(v) && v >= 0.0f && static_cast<double>(v) > pmax) pmax = static_cast<double>(v);
            }
            for (float v : rep.curve_raw) {
                if (std::isfinite(v) && v >= 0.0f && static_cast<double>(v) > pmax) pmax = static_cast<double>(v);
            }
        }
        pix_ymax = (std::max)(15.8, pmax * 1.05);
    }

    if (ImPlot::BeginPlot("Pixel vs Region & Whole-Chip Traces", ImVec2(-1.0f, 360.0f * plot_height_scale_ * dpi_scale_))) {
        ImPlot::SetupAxes("Injected Charge [e-]", "ToT [BC]");
        ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, q_max_axis, plot_cond);
        ImPlot::SetupAxisLimits(ImAxis_Y1, 0.0, pix_ymax, plot_cond);
        ImPlot::SetupLegend(ImPlotLocation_NorthWest, ImPlotLegendFlags_None);

        double cur_q = info.charges[charge_idx_];
        ImPlotSpec vspec;
        vspec.LineColor = dark_mode_ ? ImVec4(0.85f, 0.72f, 0.25f, 0.80f) : ImVec4(0.65f, 0.45f, 0.05f, 0.80f);
        vspec.LineWeight = 1.3f;
        vspec.Flags = ImPlotItemFlags_NoLegend | ImPlotItemFlags_NoFit;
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
            wspec.LineColor = dark_mode_ ? ImVec4(0.70f, 0.70f, 0.74f, 0.65f)
                                         : ImVec4(0.28f, 0.28f, 0.30f, 0.70f);
            wspec.LineWeight = 2.0f;
            wspec.Flags = ImPlotLineFlags_None;
            if (n == 1) {
                wspec.Marker = ImPlotMarker_Square;
                wspec.MarkerSize = 6.0f;
                wspec.MarkerFillColor = wspec.LineColor;
                ImPlot::PlotScatter("Whole Chip Mean", xs.data(), ys.data(), n, wspec);
            } else {
                ImPlot::PlotLine("Whole Chip Mean", xs.data(), ys.data(), n, wspec);
            }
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
            rspec.LineWeight = 1.5f;
            rspec.Flags = ImPlotLineFlags_None;
            std::string lbl = "ROI: " + rr.region.name + "##pr" + std::to_string(rr.region.id);
            if (n == 1) {
                rspec.Marker = ImPlotMarker_Diamond;
                rspec.MarkerSize = 6.0f;
                rspec.MarkerFillColor = rspec.LineColor;
                ImPlot::PlotScatter(lbl.c_str(), xs.data(), ys.data(), n, rspec);
            } else {
                ImPlot::PlotLine(lbl.c_str(), xs.data(), ys.data(), n, rspec);
            }
        }

        // Pinned pixel traces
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
                ys[k] = (std::isfinite(v) && v >= 0.0f) ? static_cast<double>(v) : std::numeric_limits<double>::quiet_NaN();
            }

            char plbl[64];
            std::snprintf(plbl, sizeof(plbl), "Px(%d,%d)##px%d", rep.col, rep.row, i);
            ImPlotSpec pspec;
            pspec.LineColor = col;
            pspec.LineWeight = 2.4f;
            pspec.Flags = ImPlotLineFlags_None;
            if (n == 1) {
                pspec.Marker = ImPlotMarker_Circle;
                pspec.MarkerSize = 6.5f;
                pspec.MarkerFillColor = col;
                ImPlot::PlotScatter(plbl, qs.data(), ys.data(), n, pspec);
            } else {
                ImPlot::PlotLine(plbl, qs.data(), ys.data(), n, pspec);
            }

            if (show_raw_markers_ && static_cast<int>(rep.curve_raw.size()) == n) {
                std::vector<double> rx, ry;
                rx.reserve(n);
                ry.reserve(n);
                for (int k = 0; k < n; ++k) {
                    if (std::isfinite(rep.curve_raw[k]) && rep.curve_raw[k] >= 0.0f) {
                        rx.push_back(qs[k]);
                        ry.push_back(static_cast<double>(rep.curve_raw[k]));
                    }
                }
                if (!rx.empty()) {
                    ImPlotSpec mspec;
                    mspec.LineColor = col;
                    mspec.Marker = ImPlotMarker_Circle;
                    mspec.MarkerSize = 3.8f;
                    mspec.MarkerFillColor = col;
                    mspec.MarkerLineColor = ImVec4(0.10f, 0.10f, 0.10f, 1.0f);
                    mspec.Flags = ImPlotItemFlags_NoLegend;
                    char mlbl[64];
                    std::snprintf(mlbl, sizeof(mlbl), "##rawpx%d", i);
                    ImPlot::PlotScatter(mlbl, rx.data(), ry.data(), static_cast<int>(rx.size()), mspec);
                }
            }
        }

        ImPlot::EndPlot();
    }
    if (reset_tab1) {
        applied_plot_gen_[1] = plot_reset_gen_;
    }

    // ---- Detailed Pixel vs Whole Chip & Region Comparison Table ----
    if (!cached_pixel_reports_.empty() &&
        ImGui::CollapsingHeader("Pixel vs Whole Chip & Regions (Selected Charges)", ImGuiTreeNodeFlags_DefaultOpen)) {
        push_mono_font();
        if (ImGui::BeginTable("##PixVsRegTbl", 7,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, 220.0f * dpi_scale_))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Charge",   ImGuiTableColumnFlags_WidthFixed, 60.0f * dpi_scale_);
            ImGui::TableSetupColumn("Pixel",    ImGuiTableColumnFlags_WidthFixed, 74.0f * dpi_scale_);
            ImGui::TableSetupColumn("Pix ToT",  ImGuiTableColumnFlags_WidthFixed, 58.0f * dpi_scale_);
            ImGui::TableSetupColumn("Target",   ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableSetupColumn("Tgt Mean", ImGuiTableColumnFlags_WidthFixed, 68.0f * dpi_scale_);
            ImGui::TableSetupColumn("Delta",      ImGuiTableColumnFlags_WidthFixed, 64.0f * dpi_scale_);
            ImGui::TableSetupColumn("Pull [RMS]", ImGuiTableColumnFlags_WidthFixed, 72.0f * dpi_scale_);
            ImGui::TableHeadersRow();

            auto emit_row = [&](const PixelAtCharge& pac, const PixelReport& rep,
                                const float* pcol, const PixelVsTarget& tgt) {
                ImGui::TableNextRow();
                if (pac.charge_idx == charge_idx_) {
                    ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                           dark_mode_ ? IM_COL32(45, 109, 163, 45) : IM_COL32(27, 94, 158, 30));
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
                    ImVec4 dc = tgt.delta >= 0.0
                                    ? (dark_mode_ ? ImVec4(0.36f, 0.76f, 0.50f, 1.0f) : ImVec4(0.10f, 0.50f, 0.26f, 1.0f))
                                    : (dark_mode_ ? ImVec4(0.88f, 0.40f, 0.38f, 1.0f) : ImVec4(0.72f, 0.16f, 0.16f, 1.0f));
                    ImGui::TextColored(dc, "%+.3f", tgt.delta);
                } else {
                    ImGui::TextDisabled("--");
                }
                ImGui::TableNextColumn();
                if (tgt.has_zscore) {
                    ImVec4 zc = std::fabs(tgt.zscore) > 2.5
                                    ? ImVec4(0.86f, 0.30f, 0.28f, 1.0f)
                                    : ImGui::GetStyleColorVec4(ImGuiCol_Text);
                    ImGui::TextColored(zc, "%+.2f", tgt.zscore);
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
        pop_mono_font();
    }
}

void MasterboardApp::render_tab_always_dead() {
    const auto& info = dataset_.info();
    const auto& dead = dataset_.dead_pixels();
    const double dead_pct = info.total_pixels > 0
                                ? (100.0 * static_cast<double>(info.total_dead_pixels) / info.total_pixels)
                                : 0.0;

    // ---- Header Summary + Quick Actions ----
    push_mono_font();
    ImGui::AlignTextToFramePadding();
    ImGui::Text("Total Always-Dead (ToT = 0 all Q): %d / %d (%.3f%%)",
                info.total_dead_pixels, info.total_pixels, dead_pct);
    pop_mono_font();

    {
        const float btns_w = 270.0f * dpi_scale_;
        const float rem_ad = (ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) - ImGui::GetItemRectMax().x;
        if (rem_ad >= btns_w) ImGui::SameLine();
    }
    if (ImGui::SmallButton("Show on 2D Map")) {
        map_layer_ = MapLayer::DeadPixels;
        dirty_texture_ = true;
    }
    ImGui::SameLine(0.0f, 4.0f * dpi_scale_);
    if (ImGui::SmallButton("Save Dead Pixels (.csv)...")) {
        export_dead_pixels_csv();
    }

    // ---- Dead Pixels per Region Breakdown Table ----
    if (ImGui::CollapsingHeader("Always-Dead Pixels by Region", ImGuiTreeNodeFlags_DefaultOpen)) {
        float tbl_h = (std::min)(130.0f, 26.0f + (1 + regions_.size()) * 23.0f) * dpi_scale_;
        push_mono_font();
        if (ImGui::BeginTable("##DeadByRegTbl", 5,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0.0f, tbl_h))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Region", ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableSetupColumn("Bounds", ImGuiTableColumnFlags_WidthFixed, 130.0f * dpi_scale_);
            ImGui::TableSetupColumn("Pixels", ImGuiTableColumnFlags_WidthFixed, 68.0f * dpi_scale_);
            ImGui::TableSetupColumn("Dead",   ImGuiTableColumnFlags_WidthFixed, 60.0f * dpi_scale_);
            ImGui::TableSetupColumn("Dead %", ImGuiTableColumnFlags_WidthFixed, 64.0f * dpi_scale_);
            ImGui::TableHeadersRow();

            // Whole Chip row
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::TextUnformatted("Whole Chip");
            ImGui::TableNextColumn(); ImGui::Text("C0-%d R0-%d", info.n_cols - 1, info.n_rows - 1);
            ImGui::TableNextColumn(); ImGui::Text("%d", info.total_pixels);
            ImGui::TableNextColumn(); ImGui::Text("%d", info.total_dead_pixels);
            ImGui::TableNextColumn(); ImGui::Text("%.3f%%", dead_pct);

            // Defined Regions (using pre-cached dead counts)
            for (size_t ri = 0; ri < regions_.size(); ++ri) {
                const auto& reg = regions_[ri];
                int reg_px = (reg.col_max - reg.col_min + 1) * (reg.row_max - reg.row_min + 1);
                int reg_dead = (ri < cached_all_reg_dead_.size()) ? cached_all_reg_dead_[ri] : 0;
                double rp = reg_px > 0 ? (100.0 * reg_dead / reg_px) : 0.0;

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextColored(to_imvec4(reg.color, reg.visible ? 1.0f : 0.45f), "%s", reg.name.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("C%d-%d R%d-%d", reg.col_min, reg.col_max, reg.row_min, reg.row_max);
                ImGui::TableNextColumn(); ImGui::Text("%d", reg_px);
                ImGui::TableNextColumn(); ImGui::Text("%d", reg_dead);
                ImGui::TableNextColumn(); ImGui::Text("%.3f%%", rp);
            }
            ImGui::EndTable();
        }
        pop_mono_font();
    }

    // ---- Histogram 1: Dead Pixels per Column (0..399) ----
    if (ImGui::SmallButton("Reset Scales##Tab2")) {
        ++plot_reset_gen_;
    }
    const bool reset_tab2 = (applied_plot_gen_[2] != plot_reset_gen_);
    const ImPlotCond plot_cond = reset_tab2 ? ImPlotCond_Always : ImPlotCond_Once;
    const double dead_col_ymax = reset_tab2 ? compute_robust_hist_ymax(dead_per_col_, 2.0) : 2.0;
    const double dead_row_ymax = reset_tab2 ? compute_robust_hist_ymax(dead_per_row_, 2.0) : 2.0;

    char dead_col_title[64], dead_row_title[64];
    std::snprintf(dead_col_title, sizeof(dead_col_title), "Dead Pixels per Column (0-%d)", info.n_cols - 1);
    std::snprintf(dead_row_title, sizeof(dead_row_title), "Dead Pixels per Row (0-%d)", info.n_rows - 1);

    if (ImPlot::BeginPlot(dead_col_title, ImVec2(-1.0f, 240.0f * plot_height_scale_ * dpi_scale_))) {
        ImPlot::SetupAxes("Column Index", "Dead Count");
        ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, static_cast<double>(info.n_cols), plot_cond);
        ImPlot::SetupAxisLimits(ImAxis_Y1, 0.0, dead_col_ymax, plot_cond);

        if (show_ref_col_ && ref_col_ >= 0 && ref_col_ < info.n_cols) {
            double ref_col = static_cast<double>(ref_col_);
            ImPlotSpec rspec;
            rspec.LineColor = ImVec4(0.55f, 0.55f, 0.60f, 0.65f);
            rspec.LineWeight = 1.1f;
            rspec.Flags = ImPlotItemFlags_NoLegend | ImPlotItemFlags_NoFit;
            ImPlot::PlotInfLines("##DeadRefCol", &ref_col, 1, rspec);
        }

        if (!dead_per_col_.empty()) {
            ImPlotSpec bspec;
            bspec.FillColor = ImVec4(0.85f, 0.17f, 0.17f, 0.85f);
            bspec.LineColor = ImVec4(0.85f, 0.17f, 0.17f, 1.00f);
            bspec.Flags = ImPlotItemFlags_NoLegend;
            ImPlot::PlotBars("Dead/Col", dead_per_col_.data(), static_cast<int>(dead_per_col_.size()),
                             1.0, 0.5, bspec);
        }
        ImPlot::EndPlot();
    }

    // ---- Histogram 2: Dead Pixels per Row ----
    if (ImPlot::BeginPlot(dead_row_title, ImVec2(-1.0f, 240.0f * plot_height_scale_ * dpi_scale_))) {
        ImPlot::SetupAxes("Row Index", "Dead Count");
        ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, static_cast<double>(info.n_rows), plot_cond);
        ImPlot::SetupAxisLimits(ImAxis_Y1, 0.0, dead_row_ymax, plot_cond);

        if (!dead_per_row_.empty()) {
            ImPlotSpec bspec;
            bspec.FillColor = ImVec4(0.85f, 0.17f, 0.17f, 0.85f);
            bspec.LineColor = ImVec4(0.85f, 0.17f, 0.17f, 1.00f);
            bspec.Flags = ImPlotItemFlags_NoLegend;
            ImPlot::PlotBars("Dead/Row", dead_per_row_.data(), static_cast<int>(dead_per_row_.size()),
                             1.0, 0.5, bspec);
        }
        ImPlot::EndPlot();
    }
    if (reset_tab2) {
        applied_plot_gen_[2] = plot_reset_gen_;
    }

    // ---- Searchable Always-Dead Pixels Table (ImGuiListClipper) ----
    ImGui::Spacing();
    ImGui::SetNextItemWidth(220.0f * dpi_scale_);
    if (ImGui::InputTextWithHint("##DeadFilter", "Filter pixID or col,row...",
                                 dead_filter_buf_, sizeof(dead_filter_buf_))) {
        dirty_dead_filter_ = true;
    }
    ImGui::SameLine();
    ImGui::TextDisabled("Showing %d of %d (click row or Zoom to locate)",
                        static_cast<int>(filtered_dead_indices_.size()),
                        static_cast<int>(dead.size()));

    ImVec2 rem = ImGui::GetContentRegionAvail();
    float table_h = (std::max)(150.0f * dpi_scale_, rem.y - 2.0f * dpi_scale_);

    push_mono_font();
    if (ImGui::BeginTable("##DeadPxTbl", 5,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                          ImVec2(0.0f, table_h))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("pixID", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Col",   ImGuiTableColumnFlags_WidthFixed, 64.0f * dpi_scale_);
        ImGui::TableSetupColumn("Row",   ImGuiTableColumnFlags_WidthFixed, 64.0f * dpi_scale_);
        ImGui::TableSetupColumn("Zoom",  ImGuiTableColumnFlags_WidthFixed, 52.0f * dpi_scale_);
        ImGui::TableSetupColumn("Pin",   ImGuiTableColumnFlags_WidthFixed, 46.0f * dpi_scale_);
        ImGui::TableHeadersRow();

        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(filtered_dead_indices_.size()));
        while (clipper.Step()) {
            for (int row_i = clipper.DisplayStart; row_i < clipper.DisplayEnd; ++row_i) {
                const int di = filtered_dead_indices_[row_i];
                if (di < 0 || di >= static_cast<int>(dead.size())) continue;
                const auto& dp = dead[static_cast<size_t>(di)];
                ImGui::PushID(dp.pix_id);
                ImGui::TableNextRow();

                auto focus_dead = [&]() {
                    if (map_layer_ != MapLayer::DeadPixels) {
                        show_dead_overlay_ = true;
                    }
                    zoom_to_pixel(dp.col, dp.row, 18.0);
                    pin_col_input_ = dp.col;
                    pin_row_input_ = dp.row;
                    pin_id_input_  = dp.pix_id;
                    char msg[80];
                    std::snprintf(msg, sizeof(msg), "Centered on dead pixel (%d, %d) [ID %d]",
                                  dp.col, dp.row, dp.pix_id);
                    set_status(msg, false);
                };

                ImGui::TableNextColumn();
                char sel_lbl[32];
                std::snprintf(sel_lbl, sizeof(sel_lbl), "%d", dp.pix_id);
                if (ImGui::Selectable(sel_lbl, false, ImGuiSelectableFlags_AllowOverlap)) {
                    focus_dead();
                }

                ImGui::TableNextColumn(); ImGui::Text("%d", dp.col);
                ImGui::TableNextColumn(); ImGui::Text("%d", dp.row);

                ImGui::TableNextColumn();
                if (ImGui::SmallButton("Zoom")) {
                    focus_dead();
                }

                ImGui::TableNextColumn();
                if (ImGui::SmallButton("Pin")) {
                    pin_pixel(dp.col, dp.row);
                    char msg[80];
                    std::snprintf(msg, sizeof(msg), "Pinned dead pixel (%d, %d)", dp.col, dp.row);
                    set_status(msg, false);
                }

                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    pop_mono_font();
}

void MasterboardApp::render_tab_profiles() {
    const auto& info = dataset_.info();

    ImGui::Checkbox("Overlay Regions", &overlay_regions_profiles_);
    ImGui::SameLine(0.0f, 10.0f);
    if (ImGui::Checkbox("Ref Col", &show_ref_col_)) {
        dirty_texture_ = true;
    }
    if (show_ref_col_) {
        ImGui::SameLine(0.0f, 4.0f);
        push_mono_font();
        ImGui::SetNextItemWidth(54.0f * dpi_scale_);
        if (ImGui::InputInt("##ProfRefCol", &ref_col_, 0, 0)) {
            ref_col_ = std::clamp(ref_col_, 0, (std::max)(0, info.n_cols - 1));
            dirty_texture_ = true;
        }
        pop_mono_font();
    }
    ImGui::SameLine(0.0f, 10.0f);
    ImGui::TextDisabled("Active Q: %s", format_charge(info.charges[charge_idx_]).c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset Scales##Tab3")) {
        ++plot_reset_gen_;
    }

    int cur_slot = -1;
    for (int k = 0; k < static_cast<int>(cached_reg_bundle_.charge_indices.size()); ++k) {
        if (cached_reg_bundle_.charge_indices[k] == charge_idx_) {
            cur_slot = k;
            break;
        }
    }

    const bool reset_tab3 = (applied_plot_gen_[3] != plot_reset_gen_);
    const ImPlotCond plot_cond = reset_tab3 ? ImPlotCond_Always : ImPlotCond_Once;
    const bool reset_prof_y = reset_tab3 || (last_prof_q_ != charge_idx_);
    const ImPlotCond prof_y_cond = reset_prof_y ? ImPlotCond_Always : ImPlotCond_Once;

    double row_ylo = 0.0, row_yhi = 15.8;
    double col_ylo = 0.0, col_yhi = 15.8;
    if (reset_prof_y) {
        std::vector<double> rvals = cached_chip_summary_.row_means;
        std::vector<double> cvals = cached_chip_summary_.col_means;
        if (overlay_regions_profiles_ && cur_slot >= 0) {
            for (const auto& rr : cached_reg_bundle_.regions) {
                if (cur_slot >= static_cast<int>(rr.at_charges.size())) continue;
                const auto& rrm = rr.at_charges[cur_slot].row_means;
                const auto& rcm = rr.at_charges[cur_slot].col_means;
                rvals.insert(rvals.end(), rrm.begin(), rrm.end());
                cvals.insert(cvals.end(), rcm.begin(), rcm.end());
            }
        }
        compute_robust_y_range(rvals, true, row_ylo, row_yhi, 0.5);
        compute_robust_y_range(cvals, true, col_ylo, col_yhi, 0.5);
    }

    // ---- 1. Row Average Profile ----
    char row_prof_title[64], row_x_lbl[48], col_prof_title[64], col_x_lbl[48];
    std::snprintf(row_prof_title, sizeof(row_prof_title), "Row Average ToT Profile (%d Rows)", info.n_rows);
    std::snprintf(row_x_lbl, sizeof(row_x_lbl), "Row Index [0..%d]", info.n_rows - 1);
    std::snprintf(col_prof_title, sizeof(col_prof_title), "Column Average ToT Profile (%d Columns)", info.n_cols);
    std::snprintf(col_x_lbl, sizeof(col_x_lbl), "Column Index [0..%d]", info.n_cols - 1);

    if (ImPlot::BeginPlot(row_prof_title, ImVec2(-1.0f, 295.0f * plot_height_scale_ * dpi_scale_))) {
        ImPlot::SetupAxes(row_x_lbl, "Mean ToT [BC]");
        ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, static_cast<double>(info.n_rows - 1), plot_cond);
        ImPlot::SetupAxisLimits(ImAxis_Y1, row_ylo, row_yhi, prof_y_cond);
        ImPlot::SetupLegend(ImPlotLocation_NorthEast, ImPlotLegendFlags_None);

        const auto& rm = cached_chip_summary_.row_means;
        if (!rm.empty()) {
            int fin_c = 0; for (double v : rm) if (std::isfinite(v)) ++fin_c;
            ImPlotSpec wspec;
            wspec.LineColor = dark_mode_ ? ImVec4(0.32f, 0.62f, 0.86f, 0.95f) : ImVec4(0.11f, 0.37f, 0.62f, 0.95f);
            wspec.LineWeight = 1.5f;
            if (fin_c == 1) { wspec.Marker = ImPlotMarker_Circle; wspec.MarkerSize = 3.5f; }
            wspec.Flags = ImPlotLineFlags_None;
            ImPlot::PlotLine("Whole Chip", rm.data(), static_cast<int>(rm.size()), 1.0, 0.0, wspec);
        }

        if (overlay_regions_profiles_ && cur_slot >= 0) {
            for (const auto& rr : cached_reg_bundle_.regions) {
                if (cur_slot >= static_cast<int>(rr.at_charges.size())) continue;
                const auto& rrm = rr.at_charges[cur_slot].row_means;
                if (rrm.empty()) continue;
                int fin_c = 0; for (double v : rrm) if (std::isfinite(v)) ++fin_c;
                ImPlotSpec rspec;
                rspec.LineColor = to_imvec4(rr.region.color, 0.90f);
                rspec.LineWeight = 1.4f;
                if (fin_c == 1) { rspec.Marker = ImPlotMarker_Circle; rspec.MarkerSize = 3.5f; }
                rspec.Flags = ImPlotLineFlags_None;
                std::string lbl = rr.region.name + "##rowp" + std::to_string(rr.region.id);
                ImPlot::PlotLine(lbl.c_str(), rrm.data(), static_cast<int>(rrm.size()),
                                 1.0, static_cast<double>(rr.region.row_min), rspec);
            }
        }
        ImPlot::EndPlot();
    }

    // ---- 2. Column Average Profile ----
    if (ImPlot::BeginPlot(col_prof_title, ImVec2(-1.0f, 295.0f * plot_height_scale_ * dpi_scale_))) {
        ImPlot::SetupAxes(col_x_lbl, "Mean ToT [BC]");
        ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, static_cast<double>(info.n_cols - 1), plot_cond);
        ImPlot::SetupAxisLimits(ImAxis_Y1, col_ylo, col_yhi, prof_y_cond);
        ImPlot::SetupLegend(ImPlotLocation_NorthEast, ImPlotLegendFlags_None);

        if (show_ref_col_ && ref_col_ >= 0 && ref_col_ < info.n_cols) {
            double ref_col = static_cast<double>(ref_col_);
            ImPlotSpec mspec;
            mspec.LineColor = ImVec4(0.82f, 0.28f, 0.28f, 0.78f);
            mspec.LineWeight = 1.3f;
            mspec.Flags = ImPlotItemFlags_NoLegend | ImPlotItemFlags_NoFit;
            ImPlot::PlotInfLines("##RefColLine", &ref_col, 1, mspec);
            ImPlot::TagX(ref_col, mspec.LineColor, "Col %d", ref_col_);
        }

        const auto& cm = cached_chip_summary_.col_means;
        if (!cm.empty()) {
            int fin_c = 0; for (double v : cm) if (std::isfinite(v)) ++fin_c;
            ImPlotSpec wspec;
            wspec.LineColor = dark_mode_ ? ImVec4(0.28f, 0.72f, 0.48f, 0.95f) : ImVec4(0.10f, 0.50f, 0.28f, 0.95f);
            wspec.LineWeight = 1.5f;
            if (fin_c == 1) { wspec.Marker = ImPlotMarker_Circle; wspec.MarkerSize = 3.5f; }
            wspec.Flags = ImPlotLineFlags_None;
            ImPlot::PlotLine("Whole Chip", cm.data(), static_cast<int>(cm.size()), 1.0, 0.0, wspec);
        }

        if (overlay_regions_profiles_ && cur_slot >= 0) {
            for (const auto& rr : cached_reg_bundle_.regions) {
                if (cur_slot >= static_cast<int>(rr.at_charges.size())) continue;
                const auto& rcm = rr.at_charges[cur_slot].col_means;
                if (rcm.empty()) continue;
                int fin_c = 0; for (double v : rcm) if (std::isfinite(v)) ++fin_c;
                ImPlotSpec rspec;
                rspec.LineColor = to_imvec4(rr.region.color, 0.90f);
                rspec.LineWeight = 1.4f;
                if (fin_c == 1) { rspec.Marker = ImPlotMarker_Circle; rspec.MarkerSize = 3.5f; }
                rspec.Flags = ImPlotLineFlags_None;
                std::string lbl = rr.region.name + "##colp" + std::to_string(rr.region.id);
                ImPlot::PlotLine(lbl.c_str(), rcm.data(), static_cast<int>(rcm.size()),
                                 1.0, static_cast<double>(rr.region.col_min), rspec);
            }
        }
        ImPlot::EndPlot();
    }
    if (reset_prof_y) {
        last_prof_q_ = charge_idx_;
    }

    // ---- 3. Multi-Charge ToT Distributions ----
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Target:");
    ImGui::SameLine();
    int nr = static_cast<int>(cached_reg_bundle_.regions.size());
    int mq_vis_idx = -1;
    for (int i = 0; i < nr; ++i) {
        if (cached_reg_bundle_.regions[i].region.id == multi_q_target_reg_id_) {
            mq_vis_idx = i;
            break;
        }
    }
    if (mq_vis_idx < 0) multi_q_target_reg_id_ = -1;
    std::string tgt_name = (mq_vis_idx < 0)
                               ? "Whole Chip"
                               : cached_reg_bundle_.regions[mq_vis_idx].region.name;
    ImGui::SetNextItemWidth(180.0f * dpi_scale_);
    if (ImGui::BeginCombo("##MultiQTgt", tgt_name.c_str())) {
        if (ImGui::Selectable("Whole Chip", mq_vis_idx < 0)) {
            multi_q_target_reg_id_ = -1;
            ++hist_scale_gen_;
        }
        for (int i = 0; i < nr; ++i) {
            ImGui::PushID(i);
            if (ImGui::Selectable(cached_reg_bundle_.regions[i].region.name.c_str(),
                                  mq_vis_idx == i)) {
                multi_q_target_reg_id_ = cached_reg_bundle_.regions[i].region.id;
                ++hist_scale_gen_;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine(0.0f, 12.0f);
    if (ImGui::Checkbox("Split Panels (Same Axes)", &multi_q_split_panels_)) {
        ++hist_scale_gen_;
    }
    draw_help_tooltip("Stack each charge in its own mini-panel with locked identical X and Y axes to visualize distribution shift.");

    const RegionResult& src = (mq_vis_idx < 0)
                                  ? cached_whole_chip_
                                  : cached_reg_bundle_.regions[mq_vis_idx];
    int mq_overflow = 0;
    for (const auto& dcs : src.at_charges) {
        mq_overflow = (std::max)(mq_overflow, dcs.hist_overflow);
    }
    if (mq_overflow > 0) {
        ImGui::SameLine(0.0f, 10.0f);
        ImVec4 warn_c = dark_mode_ ? ImVec4(0.92f, 0.70f, 0.25f, 1.0f) : ImVec4(0.72f, 0.44f, 0.04f, 1.0f);
        ImGui::TextColored(warn_c, "Overflow: up to %d px >= 16 BC", mq_overflow);
        draw_help_tooltip("Pixels with ToT >= 16.0 BC fall outside the 0..16 BC histogram axis.");
    }
    const bool reset_mq_y = reset_tab3 || (applied_hist_gen_[1] != hist_scale_gen_);
    const ImPlotCond mq_y_cond = reset_mq_y ? ImPlotCond_Always : ImPlotCond_Once;
    double mq_ymax = hist_as_density_ ? 1.0 : 100.0;
    if (reset_mq_y) {
        std::vector<double> mq_bins;
        mq_bins.reserve(src.at_charges.size() * HIST_BINS);
        for (const auto& dcs : src.at_charges) {
            if (hist_as_density_) {
                mq_bins.insert(mq_bins.end(), dcs.hist_density.begin(), dcs.hist_density.end());
            } else {
                for (int c : dcs.hist_counts) mq_bins.push_back(static_cast<double>(c));
            }
        }
        mq_ymax = compute_robust_hist_ymax(mq_bins, hist_as_density_ ? 0.5 : 10.0);
    }

    const int n_mq = static_cast<int>(src.at_charges.size());
    if (multi_q_split_panels_ && n_mq > 1) {
        const float strip_h = 125.0f * plot_height_scale_ * dpi_scale_;
        const float sub_h = (std::max)(300.0f * plot_height_scale_ * dpi_scale_,
                                       strip_h * static_cast<float>(n_mq) + 28.0f * dpi_scale_);
        if (ImPlot::BeginSubplots("##MultiQSubplots", n_mq, 1, ImVec2(-1.0f, sub_h),
                                  ImPlotSubplotFlags_LinkAllX | ImPlotSubplotFlags_LinkAllY |
                                      ImPlotSubplotFlags_NoTitle)) {
            const auto& xs = hist_bin_edges();
            for (int k = 0; k < n_mq; ++k) {
                const auto& dcs = src.at_charges[k];
                const bool is_bottom = (k == n_mq - 1);
                std::string pid = "##mqsub" + std::to_string(k);
                ImPlotFlags pflags = ImPlotFlags_NoTitle;
                if (ImPlot::BeginPlot(pid.c_str(), ImVec2(), pflags)) {
                    ImPlotAxisFlags xflags = is_bottom ? ImPlotAxisFlags_None : ImPlotAxisFlags_NoTickLabels;
                    ImPlot::SetupAxes(is_bottom ? "ToT [BC]" : nullptr,
                                      hist_as_density_ ? "Density" : "Count", xflags, ImPlotAxisFlags_None);
                    ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, 16.0, plot_cond);
                    ImPlot::SetupAxisLimits(ImAxis_Y1, 0.0, mq_ymax, mq_y_cond);
                    const bool peak_right = dcs.summary.has_value && dcs.summary.mean >= 8.5;
                    ImPlot::SetupLegend(peak_right ? ImPlotLocation_NorthWest : ImPlotLocation_NorthEast,
                                        ImPlotLegendFlags_None);

                    const float* c = kRegionPalette[k % kRegionPaletteCount];
                    ImVec4 col = to_imvec4(c, 1.0f);
                    ImPlotSpec hspec;
                    hspec.LineColor = col;
                    hspec.LineWeight = 1.6f;
                    hspec.FillColor = col;
                    hspec.FillAlpha = 0.20f;
                    hspec.Flags = ImPlotStairsFlags_Shaded;
                    std::string lbl = "Q = " + format_charge(dcs.summary.charge) + "##mqs" + std::to_string(k);
                    if (hist_as_density_ && static_cast<int>(dcs.hist_density.size()) == HIST_BINS) {
                        std::vector<double> vals(HIST_BINS + 1);
                        std::copy(dcs.hist_density.begin(), dcs.hist_density.end(), vals.begin());
                        vals[HIST_BINS] = dcs.hist_density.back();
                        ImPlot::PlotStairs(lbl.c_str(), xs.data(), vals.data(), HIST_BINS + 1, hspec);
                    } else if (static_cast<int>(dcs.hist_counts.size()) == HIST_BINS) {
                        std::vector<double> cnts(HIST_BINS + 1);
                        for (int b = 0; b < HIST_BINS; ++b) cnts[b] = static_cast<double>(dcs.hist_counts[b]);
                        cnts[HIST_BINS] = cnts[HIST_BINS - 1];
                        ImPlot::PlotStairs(lbl.c_str(), xs.data(), cnts.data(), HIST_BINS + 1, hspec);
                    }
                    ImPlot::EndPlot();
                }
            }
            ImPlot::EndSubplots();
        }
    } else if (ImPlot::BeginPlot("Multi-Charge ToT Distributions (0.1 BC Bins)", ImVec2(-1.0f, 320.0f * plot_height_scale_ * dpi_scale_))) {
        ImPlot::SetupAxes("ToT [BC]", hist_as_density_ ? "Density [1/BC]" : "Count");
        ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, 16.0, plot_cond);
        ImPlot::SetupAxisLimits(ImAxis_Y1, 0.0, mq_ymax, mq_y_cond);
        ImPlot::SetupLegend(ImPlotLocation_NorthEast, ImPlotLegendFlags_None);

        const auto& xs = hist_bin_edges();
        for (int k = 0; k < n_mq; ++k) {
            const auto& dcs = src.at_charges[k];
            const float* c = kRegionPalette[k % kRegionPaletteCount];
            ImVec4 col = to_imvec4(c, 1.0f);
            ImPlotSpec hspec;
            hspec.LineColor = col;
            hspec.LineWeight = 1.6f;
            hspec.FillColor = col;
            hspec.FillAlpha = 0.14f;
            hspec.Flags = ImPlotStairsFlags_Shaded;
            std::string lbl = format_charge(dcs.summary.charge) + "##mqh" + std::to_string(k);
            if (hist_as_density_ && static_cast<int>(dcs.hist_density.size()) == HIST_BINS) {
                std::vector<double> vals(HIST_BINS + 1);
                std::copy(dcs.hist_density.begin(), dcs.hist_density.end(), vals.begin());
                vals[HIST_BINS] = dcs.hist_density.back();
                ImPlot::PlotStairs(lbl.c_str(), xs.data(), vals.data(), HIST_BINS + 1, hspec);
            } else if (static_cast<int>(dcs.hist_counts.size()) == HIST_BINS) {
                std::vector<double> cnts(HIST_BINS + 1);
                for (int b = 0; b < HIST_BINS; ++b) cnts[b] = static_cast<double>(dcs.hist_counts[b]);
                cnts[HIST_BINS] = cnts[HIST_BINS - 1];
                ImPlot::PlotStairs(lbl.c_str(), xs.data(), cnts.data(), HIST_BINS + 1, hspec);
            }
        }
        ImPlot::EndPlot();
    }
    if (reset_mq_y) {
        applied_hist_gen_[1] = hist_scale_gen_;
    }
    if (reset_tab3) {
        applied_plot_gen_[3] = plot_reset_gen_;
    }
}

PubExportContext MasterboardApp::build_pub_export_context() const {
    PubExportContext ctx;
    ctx.charge_idx = charge_idx_;
    ctx.selected_charges = build_effective_charge_indices();
    ctx.data_mode = data_mode_;
    ctx.include_zero = include_zero_;
    ctx.colormap = colormap_;
    ctx.axes_row_x = !swap_axes_;
    ctx.fixed_scale = fixed_scale_;
    ctx.visible_regions = visible_regions();
    ctx.pinned_pixels = pinned_pixels_;
    resolve_diff_pair_indices(ctx.diff_reg_a, ctx.diff_reg_b);
    ctx.multi_q_target_region = find_vis_region_index_by_id(multi_q_target_reg_id_);
    return ctx;
}

void MasterboardApp::sync_pub_config_from_ui() {
    pub_cfg_.experiment_tag = pub_exp_tag_buf_;
    switch (pub_status_preset_) {
        case 0: pub_cfg_.status_tag = "Internal"; break;
        case 1: pub_cfg_.status_tag = "Preliminary"; break;
        case 2: pub_cfg_.status_tag = "Work in Progress"; break;
        case 3: pub_cfg_.status_tag = "Simulation"; break;
        default: pub_cfg_.status_tag = pub_status_custom_buf_; break;
    }
    pub_cfg_.subtitle = pub_subtitle_buf_;

    switch (pub_res_preset_) {
        case 0:  pub_cfg_.width_px = 1200; pub_cfg_.height_px = 800;  break;
        case 2:  pub_cfg_.width_px = 2400; pub_cfg_.height_px = 1600; break;
        default: pub_cfg_.width_px = 1800; pub_cfg_.height_px = 1200; break;
    }

    // WYSIWYG inheritance from live UI view settings
    pub_cfg_.overlay_regions_on_maps = true;
    pub_cfg_.overlay_pixels_on_maps  = true;
    pub_cfg_.overlay_dead_on_tot     = show_dead_overlay_;
    pub_cfg_.show_dead_labels        = show_dead_labels_;
    pub_cfg_.show_sigma_bars         = show_sigma_band_;
    pub_cfg_.show_delta_se_bars      = show_delta_se_bars_;
    pub_cfg_.overlay_regions_profiles = overlay_regions_profiles_;
    pub_cfg_.show_raw_markers        = show_raw_markers_;
    pub_cfg_.show_col250_guide       = show_ref_col_;
    pub_cfg_.ref_col                 = ref_col_;
    pub_cfg_.hist_as_density         = hist_as_density_;
    pub_cfg_.multicharge_split_panels = multi_q_split_panels_;
}

void MasterboardApp::run_publication_export() {
    if (!dataset_.is_loaded() || pub_export_running_.load()) return;
    sync_pub_config_from_ui();

    std::string out_dir = pub_output_dir_buf_;
    while (!out_dir.empty() && std::isspace(static_cast<unsigned char>(out_dir.front()))) out_dir.erase(out_dir.begin());
    while (!out_dir.empty() && std::isspace(static_cast<unsigned char>(out_dir.back()))) out_dir.pop_back();
    if (out_dir.empty()) {
        set_status("Specify an output folder before exporting figures.", true);
        return;
    }

    if (pub_export_thread_.joinable()) {
        pub_export_thread_.join();
    }
    (void)dataset_.dead_pixels();
    PubExportConfig cfg_copy = pub_cfg_;
    PubExportContext ctx_copy = build_pub_export_context();

    pub_export_done_.store(false);
    pub_export_running_.store(true);
    set_status("Exporting figures in background...", false);

    pub_export_thread_ = std::thread([this, cfg_copy, ctx_copy, out_dir]() {
        PubExportResult res{};
        try {
            res = export_publication_diagrams(dataset_, cfg_copy, ctx_copy, out_dir);
        } catch (const std::exception& e) {
            res.ok = false;
            res.error_msg = std::string("Export exception: ") + e.what();
        } catch (...) {
            res.ok = false;
            res.error_msg = "Unknown exception during figure export.";
        }
        {
            std::lock_guard<std::mutex> lk(pub_export_mtx_);
            pending_pub_result_ = std::move(res);
            pending_pub_out_dir_ = out_dir;
        }
        pub_export_running_.store(false);
        pub_export_done_.store(true);
    });
}

void MasterboardApp::render_tab_publication_export() {
    const auto& info = dataset_.info();
    const ImVec4 active_accent = dark_mode_ ? ImVec4(0.176f, 0.427f, 0.639f, 1.0f)
                                            : ImVec4(0.106f, 0.369f, 0.620f, 1.0f);
    const ImVec4 active_hover  = dark_mode_ ? ImVec4(0.220f, 0.490f, 0.722f, 1.0f)
                                            : ImVec4(0.145f, 0.435f, 0.710f, 1.0f);
    const ImVec4 active_press  = dark_mode_ ? ImVec4(0.141f, 0.353f, 0.533f, 1.0f)
                                            : ImVec4(0.082f, 0.298f, 0.510f, 1.0f);
    const ImVec4 warn_col      = dark_mode_ ? ImVec4(0.90f, 0.68f, 0.24f, 1.0f)
                                            : ImVec4(0.72f, 0.44f, 0.04f, 1.0f);
    const ImVec4 ok_col        = dark_mode_ ? ImVec4(0.36f, 0.76f, 0.50f, 1.0f)
                                            : ImVec4(0.10f, 0.50f, 0.26f, 1.0f);
    const ImVec4 err_col       = dark_mode_ ? ImVec4(0.88f, 0.34f, 0.34f, 1.0f)
                                            : ImVec4(0.72f, 0.14f, 0.14f, 1.0f);

    sync_pub_config_from_ui();
    const PubExportContext pub_ctx = build_pub_export_context();
    const int n_vis_regions = static_cast<int>(pub_ctx.visible_regions.size());
    const int n_pinned_px   = static_cast<int>(pub_ctx.pinned_pixels.size());
    const int n_sel_charges = static_cast<int>(pub_ctx.selected_charges.size());

    // Dedicated scrollable studio container
    ImGui::BeginChild("##PubStudioScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);

    // ---- CSV Data Tables Bar + Compact Live Context Strip ----
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("CSV Tables:");
        ImGui::SameLine(0.0f, 6.0f * dpi_scale_);
        if (ImGui::SmallButton("Comparison Table (.csv)...")) {
            export_comparison_csv();
        }
        ImGui::SameLine(0.0f, 4.0f * dpi_scale_);
        if (ImGui::SmallButton("Always-Dead Pixels (.csv)...")) {
            export_dead_pixels_csv();
        }
        double cur_q = (charge_idx_ >= 0 && charge_idx_ < info.n_charges) ? info.charges[charge_idx_] : 0.0;
        push_mono_font();
        ImGui::TextDisabled("UI State: Q=%s | %s | %s | ROIs:%d | Pins:%d | %s",
                            format_charge(cur_q).c_str(),
                            data_mode_ == DataMode::ZOH ? "ZOH" : "Raw",
                            include_zero_ ? "Inc. ToT=0" : "ToT>0 Only",
                            n_vis_regions,
                            n_pinned_px,
                            colormap_name(colormap_));
        pop_mono_font();
    }

    // =========================================================================
    // Section A — Diagram Selection Checklist
    // =========================================================================
    ImGui::BeginChild("##PubSecA", ImVec2(-1.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::SeparatorText("A. Diagram Selection Checklist");

    // Quick selection strip
    auto set_all_diagrams = [&](bool v) {
        for (int i = 0; i < static_cast<int>(PubDiagramId::COUNT); ++i) {
            pub_cfg_.selected[i] = v;
        }
    };
    auto wrap_same_line = [&](float next_w, float spacing) {
        const float rem = (ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) - ImGui::GetItemRectMax().x;
        if (rem >= next_w) ImGui::SameLine(0.0f, spacing);
    };
    if (ImGui::SmallButton("Select All")) {
        set_all_diagrams(true);
    }
    wrap_same_line(52.0f * dpi_scale_, 4.0f * dpi_scale_);
    if (ImGui::SmallButton("Clear")) {
        set_all_diagrams(false);
    }
    wrap_same_line(68.0f * dpi_scale_, 4.0f * dpi_scale_);
    if (ImGui::SmallButton("2D Maps")) {
        set_all_diagrams(false);
        pub_cfg_.selected[static_cast<int>(PubDiagramId::ChipToTMap)] = true;
        pub_cfg_.selected[static_cast<int>(PubDiagramId::LeastChargeMap)] = true;
        pub_cfg_.selected[static_cast<int>(PubDiagramId::AlwaysDeadMap)] = true;
    }
    draw_help_tooltip("Select all three 2D spatial chip maps (ToT, Turn-on Q, Always-Dead).");
    wrap_same_line(110.0f * dpi_scale_, 4.0f * dpi_scale_);
    if (ImGui::SmallButton("Diagnostic Set")) {
        set_all_diagrams(false);
        pub_cfg_.selected[static_cast<int>(PubDiagramId::ChipToTMap)] = true;
        pub_cfg_.selected[static_cast<int>(PubDiagramId::LeastChargeMap)] = true;
        pub_cfg_.selected[static_cast<int>(PubDiagramId::AlwaysDeadMap)] = true;
        pub_cfg_.selected[static_cast<int>(PubDiagramId::MultiChargeToTDist)] = true;
        pub_cfg_.selected[static_cast<int>(PubDiagramId::RowAverageProfile)] = true;
        pub_cfg_.selected[static_cast<int>(PubDiagramId::ColAverageProfile)] = true;
        pub_cfg_.selected[static_cast<int>(PubDiagramId::DeadSpatialProfiles)] = true;
    }
    draw_help_tooltip("Full diagnostic figure set (2D maps, 1D profiles, multi-charge distributions, and dead-pixel profiles).");
    wrap_same_line(142.0f * dpi_scale_, 4.0f * dpi_scale_);
    if (ImGui::SmallButton("Region Compare Set")) {
        set_all_diagrams(false);
        pub_cfg_.selected[static_cast<int>(PubDiagramId::ChipToTMap)] = true;
        pub_cfg_.selected[static_cast<int>(PubDiagramId::MeanToTvsCharge)] = true;
        pub_cfg_.selected[static_cast<int>(PubDiagramId::DeltaToTvsCharge)] = true;
        pub_cfg_.selected[static_cast<int>(PubDiagramId::RegionToTDist)] = true;
        pub_cfg_.selected[static_cast<int>(PubDiagramId::ColAverageProfile)] = true;
    }
    draw_help_tooltip("Region comparison & 1D spatial column-profile figure set.");

    int n_checked_diagrams = 0;
    for (int i = 0; i < static_cast<int>(PubDiagramId::COUNT); ++i) {
        if (pub_cfg_.selected[i]) ++n_checked_diagrams;
    }
    wrap_same_line(115.0f * dpi_scale_, 10.0f * dpi_scale_);
    push_mono_font();
    ImGui::TextDisabled("[%d / %d selected]", n_checked_diagrams, static_cast<int>(PubDiagramId::COUNT));
    pop_mono_font();

    ImGui::Spacing();

    auto render_diagram_item = [&](PubDiagramId id) {
        const int idx = static_cast<int>(id);
        const PubDiagramMeta& meta = get_pub_diagram_meta(id);
        ImGui::PushID(31000 + idx);
        ImGui::Checkbox(meta.short_name, &pub_cfg_.selected[idx]);
        draw_help_tooltip(meta.description);

        // Subtle inline readiness hints
        const char* hint = nullptr;
        bool hard_req = false;
        switch (id) {
            case PubDiagramId::MeanToTvsCharge:
            case PubDiagramId::RegionToTDist:
                if (n_vis_regions == 0) {
                    hint = "[uses Whole Chip when 0 ROIs]";
                    hard_req = false;
                }
                break;
            case PubDiagramId::DeltaToTvsCharge:
                if (n_vis_regions < 2) {
                    hint = "[requires 2+ regions]";
                    hard_req = true;
                }
                break;
            case PubDiagramId::PixelVsRegionTraces:
                if (n_pinned_px == 0) {
                    hint = "[pin a pixel first]";
                    hard_req = true;
                }
                break;
            case PubDiagramId::MultiChargeToTDist:
                if (n_sel_charges < 2) {
                    hint = "[select 2+ charges in Regions tab]";
                }
                break;
            case PubDiagramId::AlwaysDeadMap:
            case PubDiagramId::DeadSpatialProfiles:
                if (info.total_dead_pixels == 0) {
                    hint = "[0 always-dead px in file]";
                }
                break;
            default:
                break;
        }
        if (hint) {
            ImGui::Indent(22.0f);
            push_mono_font();
            if (pub_cfg_.selected[idx] && hard_req) {
                ImGui::TextColored(warn_col, "%s", hint);
            } else {
                ImGui::TextDisabled("%s", hint);
            }
            pop_mono_font();
            ImGui::Unindent(22.0f);
        }
        ImGui::PopID();
    };

    const bool two_cols = (ImGui::GetContentRegionAvail().x >= 560.0f * dpi_scale_);
    if (ImGui::BeginTable("##PubChecklistCols", two_cols ? 2 : 1,
                          ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoBordersInBody)) {
        ImGui::TableNextRow();

        // Column 0: 2D Maps, Profiles, Dead Pixels
        ImGui::TableNextColumn();
        ImGui::TextColored(active_accent, "2D Maps");
        render_diagram_item(PubDiagramId::ChipToTMap);
        render_diagram_item(PubDiagramId::LeastChargeMap);
        render_diagram_item(PubDiagramId::AlwaysDeadMap);

        ImGui::Spacing();
        ImGui::TextColored(active_accent, "Profiles");
        render_diagram_item(PubDiagramId::RowAverageProfile);
        render_diagram_item(PubDiagramId::ColAverageProfile);

        ImGui::Spacing();
        ImGui::TextColored(active_accent, "Dead Pixels");
        render_diagram_item(PubDiagramId::DeadSpatialProfiles);

        // Column 1 (or stacked in narrow layout): Regions, Histograms, Pixels
        if (two_cols) {
            ImGui::TableNextColumn();
        } else {
            ImGui::Spacing();
        }
        ImGui::TextColored(active_accent, "Regions");
        render_diagram_item(PubDiagramId::MeanToTvsCharge);
        render_diagram_item(PubDiagramId::DeltaToTvsCharge);

        ImGui::Spacing();
        ImGui::TextColored(active_accent, "Histograms");
        render_diagram_item(PubDiagramId::RegionToTDist);
        render_diagram_item(PubDiagramId::MultiChargeToTDist);

        ImGui::Spacing();
        ImGui::TextColored(active_accent, "Pixels");
        render_diagram_item(PubDiagramId::PixelVsRegionTraces);

        ImGui::EndTable();
    }
    ImGui::EndChild(); // ##PubSecA

    ImGui::Spacing();

    // =========================================================================
    // Section B — Header Stamp, Resolution, Formats & Layout
    // =========================================================================
    ImGui::BeginChild("##PubSecB", ImVec2(-1.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::SeparatorText("B. Header Stamp, Resolution & Formats");

    // Template Header controls
    ImGui::Checkbox("Show Plot Header", &pub_cfg_.show_atlas_header);
    draw_help_tooltip("Stamp bold-italic header label, status tag, and empirical dataset subtitle on exported figures.");

    ImGui::BeginDisabled(!pub_cfg_.show_atlas_header);
    ImGui::Indent(14.0f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Experiment:");
    ImGui::SameLine(0.0f, 4.0f);
    ImGui::SetNextItemWidth(88.0f * dpi_scale_);
    ImGui::InputText("##PubExpTag", pub_exp_tag_buf_, sizeof(pub_exp_tag_buf_));

    ImGui::SameLine(0.0f, 10.0f * dpi_scale_);
    ImGui::TextDisabled("Status:");
    ImGui::SameLine(0.0f, 4.0f * dpi_scale_);
    static const char* kStatusPresets[] = {
        "Internal", "Preliminary", "Work in Progress", "Simulation", "Custom"
    };
    ImGui::SetNextItemWidth(142.0f * dpi_scale_);
    ImGui::Combo("##PubStatusPreset", &pub_status_preset_, kStatusPresets, 5);

    if (pub_status_preset_ == 4) {
        ImGui::SameLine(0.0f, 6.0f * dpi_scale_);
        ImGui::SetNextItemWidth((std::max)(90.0f * dpi_scale_, ImGui::GetContentRegionAvail().x));
        ImGui::InputTextWithHint("##PubStatusCustom", "Custom status...",
                                 pub_status_custom_buf_, sizeof(pub_status_custom_buf_));
    }

    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Subtitle:  ");
    ImGui::SameLine(0.0f, 4.0f);
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##PubSubtitle", "Auto from dataset when empty...",
                             pub_subtitle_buf_, sizeof(pub_subtitle_buf_));
    ImGui::Unindent(14.0f);
    ImGui::EndDisabled();

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // Resolution selector
    auto wrap_secb = [&](float next_w, float spacing) {
        const float rem = (ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) - ImGui::GetItemRectMax().x;
        if (rem >= next_w) ImGui::SameLine(0.0f, spacing);
    };
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Resolution:");
    wrap_secb(145.0f * dpi_scale_, 8.0f * dpi_scale_);
    ImGui::RadioButton("Slide (1200x800)", &pub_res_preset_, 0);
    wrap_secb(185.0f * dpi_scale_, 10.0f * dpi_scale_);
    ImGui::RadioButton("Publication (1800x1200)", &pub_res_preset_, 1);
    wrap_secb(195.0f * dpi_scale_, 10.0f * dpi_scale_);
    ImGui::RadioButton("Print 300-DPI (2400x1600)", &pub_res_preset_, 2);

    // Output Formats selector
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Formats:   ");
    wrap_secb(145.0f * dpi_scale_, 8.0f * dpi_scale_);
    ImGui::Checkbox("PNG (Antialiased)", &pub_cfg_.export_png);
    draw_help_tooltip("High-resolution raster PNG rendered via native Win32 GDI+ with antialiased vector graphics.");
    wrap_secb(110.0f * dpi_scale_, 10.0f * dpi_scale_);
    ImGui::Checkbox("Vector SVG", &pub_cfg_.export_svg);
    draw_help_tooltip("Scalable vector graphics (.svg) suitable for LaTeX / Illustrator / Inkscape editing.");
    wrap_secb(175.0f * dpi_scale_, 10.0f * dpi_scale_);
    ImGui::Checkbox("CERN ROOT Macro (.C)", &pub_cfg_.export_root_macro);
    draw_help_tooltip("Standalone empirical ATLASStyle CERN ROOT .C macro for the checked diagrams.");

    if (!pub_cfg_.export_png && !pub_cfg_.export_svg && !pub_cfg_.export_root_macro) {
        ImGui::TextColored(warn_col, "Select at least one output format (PNG, SVG, or ROOT .C).");
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // Layout Option + Live WYSIWYG Inheritance Note
    ImGui::Checkbox("External Stats Box (Outside Frame)", &pub_cfg_.stats_outside);
    draw_help_tooltip("Place empirical mean/std/median summary panel outside the axes frame so data is never occluded.");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("Live UI Overlays/Options Inherited: Dead Overlay=%s, +/-1 sigma (RMS)=%s, Density=%s, Ref Col=%s",
                       show_dead_overlay_ ? "ON" : "OFF",
                       show_sigma_band_ ? "ON" : "OFF",
                       hist_as_density_ ? "ON" : "OFF",
                       show_ref_col_ ? "ON" : "OFF");
    ImGui::PopStyleColor();

    // Re-sync after Section B widget edits so Section C preview reflects changes immediately this frame
    sync_pub_config_from_ui();
    ImGui::EndChild(); // ##PubSecB

    ImGui::Spacing();

    // =========================================================================
    // Section C — Output Directory, File Preview Queue & Export Action
    // =========================================================================
    ImGui::BeginChild("##PubSecC", ImVec2(-1.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::SeparatorText("C. Output Directory, File Preview Queue & Export Action");

    // Output directory row
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Output Folder:");
    ImGui::SameLine(0.0f, 6.0f);
    const float browse_btn_w = 120.0f * dpi_scale_;
    ImGui::SetNextItemWidth((std::max)(120.0f * dpi_scale_, ImGui::GetContentRegionAvail().x - browse_btn_w - 6.0f * dpi_scale_));
    push_mono_font();
    ImGui::InputText("##PubOutputDir", pub_output_dir_buf_, sizeof(pub_output_dir_buf_));
    pop_mono_font();
    ImGui::SameLine(0.0f, 6.0f * dpi_scale_);
    if (ImGui::Button("Browse Folder...", ImVec2(browse_btn_w, 0.0f))) {
        if (hooks_.pick_folder_dialog) {
            std::string chosen = hooks_.pick_folder_dialog(std::string(pub_output_dir_buf_));
            if (!chosen.empty()) {
                std::snprintf(pub_output_dir_buf_, sizeof(pub_output_dir_buf_), "%s", chosen.c_str());
            }
        }
    }
    draw_help_tooltip("Choose destination folder using native Windows folder picker.");

    // Live file preview queue
    const std::vector<std::string> preview_files = preview_publication_filenames(dataset_, pub_cfg_, pub_ctx);
    const int n_files_to_gen = static_cast<int>(preview_files.size());

    ImGui::Spacing();
    push_mono_font();
    ImGui::Text("%d diagram%s selected -> %d file%s to generate  (%dx%d px)",
                n_checked_diagrams, n_checked_diagrams == 1 ? "" : "s",
                n_files_to_gen, n_files_to_gen == 1 ? "" : "s",
                pub_cfg_.width_px, pub_cfg_.height_px);
    pop_mono_font();

    const float preview_h = preview_files.empty()
                                ? (44.0f * dpi_scale_)
                                : (std::min)(124.0f * dpi_scale_, (16.0f + static_cast<float>(preview_files.size()) * 17.5f) * dpi_scale_);
    ImGui::BeginChild("##PubPreviewQueue", ImVec2(-1.0f, preview_h), ImGuiChildFlags_Borders);
    push_mono_font();
    if (preview_files.empty()) {
        ImGui::TextDisabled("Queue is empty. Check at least one diagram and one output format.");
    } else {
        for (int i = 0; i < n_files_to_gen; ++i) {
            ImGui::Text("%2d. %s", i + 1, preview_files[i].c_str());
        }
    }
    pop_mono_font();
    ImGui::EndChild();

    ImGui::Spacing();

    // Primary export button + 1-click Open Output Folder button
    const bool export_busy = pub_export_running_.load();
    const bool can_export = !export_busy && (n_files_to_gen > 0) && (pub_output_dir_buf_[0] != '\0');
    ImGui::BeginDisabled(!can_export);
    ImGui::PushStyleColor(ImGuiCol_Button, active_accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, active_hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, active_press);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    if (ImGui::Button(export_busy ? "Exporting..." : "Export Selected Diagrams", ImVec2(210.0f * dpi_scale_, 28.0f * dpi_scale_))) {
        run_publication_export();
    }
    ImGui::PopStyleColor(4);
    ImGui::EndDisabled();

    if (export_busy) {
        ImGui::SameLine(0.0f, 10.0f);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(active_accent, "Rendering selected figures in background...");
    }

    if (has_pub_result_ && last_pub_result_.ok && !last_pub_output_dir_.empty()) {
        ImGui::SameLine(0.0f, 8.0f * dpi_scale_);
        if (ImGui::Button("Open Output Folder", ImVec2(156.0f * dpi_scale_, 28.0f * dpi_scale_))) {
            if (hooks_.open_folder) {
                hooks_.open_folder(last_pub_output_dir_);
            }
        }
        draw_help_tooltip("Open exported figures folder in Windows Explorer.");
    }

    // Export Summary, Warnings & Generated File List
    if (has_pub_result_) {
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        push_mono_font();
        if (last_pub_result_.ok) {
            ImGui::TextColored(ok_col, "Exported %d file%s in %.1f ms",
                               last_pub_result_.files_written,
                               last_pub_result_.files_written == 1 ? "" : "s",
                               last_pub_result_.elapsed_ms);
            ImGui::TextDisabled("Folder: %s", last_pub_output_dir_.c_str());
        } else {
            ImGui::TextColored(err_col, "Export failed: %s", last_pub_result_.error_msg.c_str());
        }
        pop_mono_font();

        if (!last_pub_result_.warnings.empty()) {
            ImGui::Spacing();
            for (const auto& w : last_pub_result_.warnings) {
                ImGui::PushStyleColor(ImGuiCol_Text, warn_col);
                ImGui::TextWrapped("Warning: %s", w.c_str());
                ImGui::PopStyleColor();
            }
        }
    }

    ImGui::EndChild(); // ##PubSecC
    ImGui::EndChild(); // ##PubStudioScroll
}

} // namespace itk
