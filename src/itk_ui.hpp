#pragma once

#include "itk_core.hpp"
#include "itk_colormaps.hpp"
#include "imgui.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace itk {

struct PlatformHooks {
    std::function<std::string()> open_root_dialog;
    std::function<std::string(const std::string& default_name,
                              const std::string& filter_label,
                              const std::string& ext)> save_file_dialog;
    std::function<ImTextureID(const uint32_t* rgba, int width, int height)> upload_chip_texture;
    std::function<void(const std::string& title)> set_window_title;
};

class MasterboardApp {
public:
    enum class MapLayer : int {
        ToT = 0,
        LeastCharge = 1,
        DeadPixels = 2
    };

    enum class MapTool : int {
        DrawRegion = 0,
        PickPixel = 1,
        PanZoom = 2
    };

    MasterboardApp();
    ~MasterboardApp();

    void init(const std::string& app_dir,
              const PlatformHooks& hooks,
              const std::string& initial_file = "");

    bool load_file(const std::string& path, bool force_rebuild = false);
    void on_file_dropped(const std::string& path);

    void apply_theme(bool dark);
    bool is_dark_mode() const { return dark_mode_; }

    // Call once per frame inside main ImGui frame
    void render_frame(float dt_sec);

private:
    // Refresh cached analytics & GPU texture lazily via dirty flags
    void sync_state_if_needed();
    void rebuild_chip_texture();
    std::vector<int> build_effective_charge_indices() const;
    std::vector<RegionDef> visible_regions() const;
    int find_nearest_charge_idx(double target_charge) const;
    void init_default_charges_and_regions();
    void reset_map_view();

    // Region & pixel mutations
    void add_region(const std::string& name, int c0, int c1, int r0, int r1, const float col[4]);
    void pin_pixel(int col, int row);
    void remove_pinned_pixel(int idx);
    void apply_preset_whole_chip();
    void apply_preset_split_cols();
    void apply_preset_irrad_rows();

    // UI Panels
    void render_top_bar(float dt_sec);
    void render_left_chip_panel(float panel_width, float panel_height);
    void render_right_workbench(float panel_width, float panel_height);

    // Right workbench tabs
    void render_tab_regions_compare();
    void render_tab_pixel_inspector();
    void render_tab_profiles_diagnostics();
    void render_tab_export_root();

    // Helpers
    void mark_all_dirty();
    void mark_charge_dirty();
    void mark_regions_dirty();
    void mark_pixels_dirty();
    void set_status(const std::string& msg, bool is_error = false);

    // Core data & platform hooks
    ITKDataset dataset_;
    PlatformHooks hooks_;
    std::string app_dir_;
    std::vector<std::string> discovered_files_;
    int selected_file_idx_ = -1;

    // Theme & status
    bool dark_mode_ = true;
    std::string status_msg_;
    bool status_is_error_ = false;
    double status_timer_ = 0.0;

    // Global analysis controls
    int charge_idx_ = 0;
    DataMode data_mode_ = DataMode::ZOH;
    bool include_zero_ = false;
    bool auto_sweep_ = false;
    float sweep_accum_ = 0.0f;
    float sweep_fps_ = 8.0f;

    // 2D Chip Map state
    MapLayer map_layer_ = MapLayer::ToT;
    MapTool map_tool_ = MapTool::DrawRegion;
    ColormapId colormap_ = ColormapId::Viridis;
    bool swap_axes_ = false;     // false => X=Row[0..383], Y=Col[0..399] (8th Analysis default)
    bool fixed_scale_ = true;    // true => 0..15 BC fixed scale for ToT layer
    float tex_vmin_ = 0.0f;
    float tex_vmax_ = 15.0f;

    // Viewport in data coordinates [0..dim_x] x [0..dim_y]
    double view_x0_ = 0.0;
    double view_x1_ = 384.0;
    double view_y0_ = 0.0;
    double view_y1_ = 400.0;

    // Interactive map drag & hover state
    bool is_dragging_box_ = false;
    int drag_start_col_ = 0;
    int drag_start_row_ = 0;
    int drag_curr_col_ = 0;
    int drag_curr_row_ = 0;
    bool is_panning_ = false;
    ImVec2 pan_last_mouse_ = ImVec2(0.0f, 0.0f);

    bool hover_valid_ = false;
    int hover_col_ = 0;
    int hover_row_ = 0;

    // GPU texture staging buffer
    std::vector<uint32_t> tex_rgba_;
    int tex_w_ = 0;
    int tex_h_ = 0;
    ImTextureID chip_tex_id_ = 0;

    // Regions & specific charges
    std::vector<RegionDef> regions_;
    int next_region_id_ = 1;
    std::vector<int> selected_charges_;

    // Manual region form
    char new_reg_name_[64] = "Custom ROI";
    int new_col_min_ = 0;
    int new_col_max_ = 199;
    int new_row_min_ = 0;
    int new_row_max_ = 191;
    float new_reg_color_[4] = {0.20f, 0.72f, 1.0f, 1.0f};

    // Chart display options
    bool show_sigma_band_ = true;
    bool hist_as_density_ = true;
    int diff_reg_a_ = 0;
    int diff_reg_b_ = 1;

    // Pixel inspector state
    std::vector<PixelPin> pinned_pixels_;
    int pin_col_input_ = 100;
    int pin_row_input_ = 100;
    int pin_id_input_ = 38500;
    bool show_raw_markers_ = true;

    // Profiles & 7th/8th diagnostics state
    bool overlay_regions_profiles_ = true;
    int multi_q_target_region_ = -1; // -1 = Whole Chip, >=0 = region index
    char dead_filter_buf_[64] = "";
    std::vector<int> filtered_dead_indices_;
    bool dirty_dead_filter_ = true;

    // Export / CERN ROOT macro state
    std::string root_macro_preview_;
    bool dirty_macro_ = true;

    // Lazy compute caches
    bool dirty_texture_ = true;
    bool dirty_chip_stats_ = true;
    bool dirty_whole_chip_ = true;
    bool dirty_regions_ = true;
    bool dirty_pixels_ = true;

    std::vector<int> cached_eff_charges_;
    DetailedChargeStats cached_chip_summary_;
    RegionResult cached_whole_chip_;
    RegionCompareBundle cached_reg_bundle_;
    std::vector<PixelReport> cached_pixel_reports_;
};

} // namespace itk
