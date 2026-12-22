#pragma once

#include "itk_core.hpp"
#include "itk_colormaps.hpp"
#include "itk_pub_export.hpp"
#include "imgui.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace itk {

struct PlatformHooks {
    std::function<std::string()> open_root_dialog;
    std::function<std::vector<std::string>()> open_files_dialog;
    std::function<std::string(const std::string& initial_dir)> open_json_folder_dialog;
    std::function<std::string(const std::string& default_name,
                              const std::string& filter_label,
                              const std::string& ext)> save_file_dialog;
    std::function<std::string(const std::string& initial_dir)> pick_folder_dialog;
    std::function<void(const std::string& folder_path)> open_folder;
    std::function<ImTextureID(const uint32_t* rgba, int width, int height)> upload_chip_texture;
    std::function<bool(const ITKDataset& ds)> gpu_upload_dataset;
    std::function<void()> gpu_release_dataset;
    std::function<bool(int layer, int charge_idx, DataMode mode, ColormapId cmap,
                       bool include_zero, bool swap_axes, bool fixed_scale, bool dark_mode,
                       int ref_col,
                       ImTextureID& out_tex, int& out_w, int& out_h,
                       float& out_vmin, float& out_vmax, double& out_ms)> gpu_render_chip_map;
    std::string gpu_label;
    std::function<void(const std::string& title)> set_window_title;
    std::function<void()> request_quit;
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

    void set_mono_font(ImFont* font) { mono_font_ = font; }

    void init(const std::string& app_dir,
              const PlatformHooks& hooks,
              const std::string& initial_file = "");
    void init_with_paths(const std::string& app_dir,
                         const PlatformHooks& hooks,
                         const std::vector<std::string>& initial_paths);

    bool load_file(const std::string& path, bool force_rebuild = false);
    bool load_json_candidate(const JsonDatasetCandidate& cand, bool force_rebuild = false);
    bool load_json_files(const std::vector<std::string>& paths, bool force_rebuild = false);
    void open_json_directory(const std::string& dir_path);
    void on_file_dropped(const std::string& path);
    void on_paths_dropped(const std::vector<std::string>& paths);

    void apply_theme(bool dark);
    void set_dpi_scale(float scale);
    void on_graphics_reset();
    bool is_dark_mode() const { return dark_mode_; }

    // Call once per frame inside main ImGui frame
    void render_frame(float dt_sec);

private:
    // Refresh cached analytics & GPU texture lazily via dirty flags
    void sync_state_if_needed();
    void refresh_active_charge_caches(bool update_wc, bool update_reg);
    void rebuild_chip_texture();
    std::vector<int> build_effective_charge_indices() const;
    std::vector<RegionDef> visible_regions() const;
    int find_nearest_charge_idx(double target_charge) const;
    int find_region_index_by_id(int id) const;
    int find_vis_region_index_by_id(int id) const;
    void resolve_diff_pair_indices(int& out_a, int& out_b) const;
    void wait_for_pub_export();
    void init_default_charges_and_regions();
    void reset_map_view();
    void zoom_to_region(const RegionDef& reg);
    void zoom_to_pixel(int col, int row, double half_span = 20.0);

    // Region & pixel mutations
    void add_region(const std::string& name, int c0, int c1, int r0, int r1, const float col[4]);
    void remove_region_by_index(int idx);
    void remove_region_by_id(int id);
    void pin_pixel(int col, int row);
    void remove_pinned_pixel(int idx);
    void apply_preset_whole_chip();
    void apply_preset_lr_halves();
    void apply_preset_tb_halves();
    void apply_preset_quadrants();

    // Actions & keyboard shortcuts
    void finalize_dataset_load(const std::string& track_path, bool check_sibling_sweep);
    void handle_global_shortcuts();
    void open_file_via_dialog();
    void open_json_folder_via_dialog();
    void render_json_picker_modal();
    void export_comparison_csv();
    void export_dead_pixels_csv();

    // Top-level workstation layout
    float render_main_menu_bar();
    void render_toolbar();
    void render_left_chip_panel(float panel_width, float panel_height);
    void render_right_workbench(float panel_width, float panel_height);
    void render_status_bar();

    // Right workbench tabs
    void render_tab_regions_compare();
    void render_tab_pixel_inspector();
    void render_tab_always_dead();
    void render_tab_profiles();
    void render_tab_publication_export();

    // Publication Export Studio helpers
    PubExportContext build_pub_export_context() const;
    void sync_pub_config_from_ui();
    void run_publication_export();

    // Helpers
    void push_mono_font() const;
    void pop_mono_font() const;
    void mark_all_dirty();
    void mark_charge_dirty();
    void mark_regions_dirty();
    void mark_pixels_dirty();
    void set_status(const std::string& msg, bool is_error = false);

    // Core data, font & platform hooks
    ITKDataset dataset_;
    PlatformHooks hooks_;
    ImFont* mono_font_ = nullptr;
    std::string app_dir_;
    std::vector<std::string> discovered_files_;
    int selected_file_idx_ = -1;

    // YARR JSON sweep auto-detection & folder picker state
    bool has_sibling_sweep_ = false;
    JsonDatasetCandidate sibling_sweep_cand_;
    bool json_picker_open_ = false;
    bool json_picker_request_open_ = false;
    std::string json_picker_dir_;
    std::vector<JsonDatasetCandidate> json_picker_candidates_;
    char json_picker_filter_buf_[96] = "";
    int json_picker_selected_idx_ = -1;

    // Theme & status
    bool dark_mode_ = true;
    float dpi_scale_ = 1.0f;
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
    bool swap_axes_ = true;           // true => X=Col[0..399], Y=Row[0..383] (horizontal default)
    bool fixed_scale_ = true;         // true => 0..15 BC fixed scale for ToT layer
    bool show_dead_overlay_ = false;  // Overlay always-dead markers on ToT / LeastCharge layers
    bool show_dead_labels_ = false;   // Coordinate callouts for dead pixels (auto ON when N <= 40)
    bool show_ref_col_ = false;       // Optional vertical reference column guide (default OFF)
    int  ref_col_ = 200;              // Column index when show_ref_col_ is enabled
    float tex_vmin_ = 0.0f;
    float tex_vmax_ = 15.0f;

    // Viewport in data coordinates [0..dim_x] x [0..dim_y]
    double view_x0_ = 0.0;
    double view_x1_ = 400.0;
    double view_y0_ = 0.0;
    double view_y1_ = 384.0;

    // Interactive map drag, pan, right-click context & hover state
    bool is_dragging_box_ = false;
    int drag_start_col_ = 0;
    int drag_start_row_ = 0;
    int drag_curr_col_ = 0;
    int drag_curr_row_ = 0;

    bool lmb_panning_ = false;
    bool rmb_down_on_canvas_ = false;
    bool rmb_dragged_ = false;
    ImVec2 rmb_press_pos_ = ImVec2(0.0f, 0.0f);
    ImVec2 pan_last_mouse_ = ImVec2(0.0f, 0.0f);

    int ctx_menu_region_id_ = -1;
    int ctx_menu_col_ = 0;
    int ctx_menu_row_ = 0;
    bool ctx_menu_has_pixel_ = false;

    bool hover_valid_ = false;
    int hover_col_ = 0;
    int hover_row_ = 0;

    // Temporary crosshair highlight when jumping to a pixel (Go / Dead Table)
    bool has_highlight_pixel_ = false;
    int highlight_col_ = 0;
    int highlight_row_ = 0;
    float highlight_timer_ = 0.0f;

    // GPU texture staging buffer
    std::vector<uint32_t> tex_rgba_;
    int tex_w_ = 0;
    int tex_h_ = 0;
    ImTextureID chip_tex_id_ = 0;

    // Regions & specific charges
    std::vector<RegionDef> regions_;
    int next_region_id_ = 1;
    int selected_region_id_ = -1;
    std::vector<int> selected_charges_;

    // Manual region form
    char new_reg_name_[64] = "Custom ROI";
    int new_col_min_ = 0;
    int new_col_max_ = 199;
    int new_row_min_ = 0;
    int new_row_max_ = 191;
    float new_reg_color_[4] = {0.18f, 0.52f, 0.80f, 1.0f};

    // Chart display options
    bool show_sigma_band_ = true;
    bool show_delta_se_bars_ = true;
    bool hist_as_density_ = true;
    float plot_height_scale_ = 1.0f;
    int diff_reg_a_id_ = -1;
    int diff_reg_b_id_ = -1;
    int plot_reset_gen_ = 1;
    int applied_plot_gen_[4] = {0, 0, 0, 0};
    int hist_scale_gen_ = 1;
    int applied_hist_gen_[2] = {0, 0};
    int diff_scale_gen_ = 1;
    int applied_diff_gen_ = 0;
    int last_hist_q_ = -1;
    int last_prof_q_ = -1;

    // Pixel inspector & coordinate bar state
    std::vector<PixelPin> pinned_pixels_;
    int pin_col_input_ = 100;
    int pin_row_input_ = 192;
    int pin_id_input_ = 38592;
    bool show_raw_markers_ = true;

    // Profiles & Always-Dead state
    bool overlay_regions_profiles_ = true;
    int multi_q_target_reg_id_ = -1; // -1 = Whole Chip, >=0 = region id
    bool multi_q_split_panels_ = true; // Stacked mini-panels with linked X/Y axes
    char dead_filter_buf_[64] = "";
    std::vector<int> filtered_dead_indices_;
    bool dirty_dead_filter_ = true;
    std::vector<double> dead_per_col_;
    std::vector<double> dead_per_row_;
    bool dirty_dead_hist_ = true;
    std::vector<int> cached_all_reg_dead_;
    bool dirty_reg_dead_ = true;

    // Publication Export Studio state
    bool request_focus_pub_tab_ = false;
    PubExportConfig pub_cfg_;
    char pub_exp_tag_buf_[32] = "ITkPixV2";
    int  pub_status_preset_ = 2; // 0=Internal, 1=Preliminary, 2=Work in Progress, 3=Simulation, 4=Custom
    char pub_status_custom_buf_[64] = "Work in Progress";
    char pub_subtitle_buf_[160] = "";
    int  pub_res_preset_ = 1;    // 0=Slide (1200x800), 1=Publication (1800x1200), 2=Print 300-DPI (2400x1600)
    char pub_output_dir_buf_[512] = "";
    bool has_pub_result_ = false;
    PubExportResult last_pub_result_;
    std::string last_pub_output_dir_;
    std::thread pub_export_thread_;
    std::atomic<bool> pub_export_running_{false};
    std::atomic<bool> pub_export_done_{false};
    std::mutex pub_export_mtx_;
    PubExportResult pending_pub_result_;
    std::string pending_pub_out_dir_;

    // Lazy compute caches
    bool dirty_texture_ = true;
    bool dirty_chip_stats_ = true;
    bool dirty_active_charge_ = true;
    bool dirty_whole_chip_ = true;
    bool dirty_regions_ = true;
    bool dirty_pixels_ = true;
    bool gpu_active_ = false;
    double last_gpu_ms_ = 0.0;

    std::vector<int> cached_eff_charges_;
    std::vector<int> cached_wc_charges_;
    DetailedChargeStats cached_chip_summary_;
    RegionResult cached_whole_chip_;
    RegionCompareBundle cached_reg_bundle_;
    std::vector<PixelReport> cached_pixel_reports_;
};

} // namespace itk
