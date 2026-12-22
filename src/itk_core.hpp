#pragma once

#include <cstdint>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

#include "itk_json_loader.hpp"

namespace itk {

static constexpr int HIST_BINS = 160;
static constexpr double HIST_MIN = 0.0;
static constexpr double HIST_MAX = 16.0;
static constexpr double HIST_WIDTH = 0.1;

enum class DataMode : int {
    ZOH = 0,
    Raw = 1
};

struct RegionDef {
    int id = 0;
    std::string name;
    float color[4] = {0.20f, 0.65f, 1.0f, 1.0f}; // RGBA [0..1]
    int col_min = 0;
    int col_max = 399;
    int row_min = 0;
    int row_max = 383;
    bool visible = true;
};

struct PixelPin {
    int col = 0;
    int row = 0;
    int pix_id = 0;
    float color[4] = {1.0f, 0.35f, 0.35f, 1.0f};
    std::string label;
};

struct ChargeStatPoint {
    int charge_idx = 0;
    double charge = 0.0;
    bool has_value = false;
    double mean = 0.0;
    double std_dev = 0.0;
    double median = 0.0;
    double min_val = 0.0;
    double max_val = 0.0;
    int valid_count = 0;          // pixels included in mean/std/median
    int active_count = 0;
    int zero_count = 0;
    int negative_count = 0;       // finite values < 0 (excluded from stats)
    int missing_count = 0;
    double hit_eff_pct = 0.0;     // total active pixel fraction: 100 * active_count / n_pixels
    double present_active_pct = 0.0; // active fraction among non-NaN entries: 100 * active / present
};

struct DetailedChargeStats {
    ChargeStatPoint summary;
    std::vector<int> hist_counts;      // size HIST_BINS (160)
    std::vector<double> hist_density;  // size HIST_BINS (160), probability density [1 / BC] (integral = 1 with dx = 0.1)
    int hist_underflow = 0;
    int hist_overflow = 0;
    int hist_in_range = 0;
    std::vector<double> row_means;     // size (row_max - row_min + 1), NaN if empty
    std::vector<double> col_means;     // size (col_max - col_min + 1), NaN if empty
};

struct RegionResult {
    RegionDef region;
    int n_pixels = 0;
    int n_dead_all_pulses = 0;
    std::vector<ChargeStatPoint> full_curve;       // size n_charges (empirical data ONLY, NO FITS)
    std::vector<DetailedChargeStats> at_charges;   // parallel to requested charge_indices
};

struct PairwiseDiff {
    int charge_idx = 0;
    double charge = 0.0;
    int idx_a = 0;
    int idx_b = 0;
    std::string name_a;
    std::string name_b;
    bool valid = false;
    double mean_a = 0.0;
    double mean_b = 0.0;
    double delta = 0.0;       // mean_b - mean_a
    bool delta_se_valid = false;
    double delta_se = 0.0;    // Overlap-aware propagated SEM difference
    bool overlapping = false; // True when Region A and Region B share >= 1 pixel
    bool ratio_valid = false;
    double ratio = 0.0;       // mean_b / mean_a
    double pct_offset = 0.0;  // (mean_b / mean_a - 1.0) * 100.0
};

struct RegionCompareBundle {
    std::vector<int> charge_indices;
    std::vector<RegionResult> regions;
    std::vector<PairwiseDiff> pairwise;
    double compute_ms = 0.0;
};

struct PixelVsTarget {
    std::string target_name;
    bool has_target = false;
    double target_mean = 0.0;
    double target_std = 0.0;
    bool has_delta = false;
    double delta = 0.0;   // pix_tot - target_mean
    bool has_zscore = false;
    double zscore = 0.0;  // (pix_tot - target_mean) / target_std
};

struct PixelAtCharge {
    int charge_idx = 0;
    double charge = 0.0;
    bool has_tot = false;
    double tot = 0.0;
    PixelVsTarget vs_chip;
    std::vector<PixelVsTarget> vs_regions;
};

struct PixelReport {
    int pix_id = 0;
    int col = 0;
    int row = 0;
    bool is_dead_all_pulses = false;
    bool has_least_charge = false;
    double least_charge = 0.0;
    std::vector<float> curve_zoh; // size n_charges
    std::vector<float> curve_raw; // size n_charges (NaN where plateau-omitted)
    std::vector<PixelAtCharge> at_charges;
};

struct DeadPixelEntry {
    int pix_id = 0;
    int col = 0;
    int row = 0;
};

struct DatasetInfo {
    std::string filename;
    std::string source_path;
    std::string cache_path;
    std::string engine_used;
    bool cache_hit = false;
    double load_time_ms = 0.0;
    int n_cols = 400;
    int n_rows = 384;
    int total_pixels = 153600;
    int n_charges = 0;
    bool is_plateau_compressed = false;
    int total_dead_pixels = 0;
    std::vector<double> charges;

    // JSON / YARR source metadata (populated for .json 1-energy & sweep loads)
    bool is_json_source = false;
    bool is_json_sweep = false;
    std::string module_sn;
    std::string chip_id;
    std::string ring_type;
    std::vector<std::string> source_json_files;
};

class ITKDataset {
public:
    ITKDataset();
    ~ITKDataset();

    ITKDataset(const ITKDataset&) = delete;
    ITKDataset& operator=(const ITKDataset&) = delete;

    // Loads a .root, .json (1-energy or self-contained sweep), or .itkbin file.
    // Order:
    //  1) Direct .itkbin mmap load if input is .itkbin or valid cache exists (~0.4 ms)
    //  2) Native C++17 streaming YARR Histo2d / sweep JSON parser for .json inputs
    //  3) Native CERN ROOT in-process TFile/TTreeReader if compiled with USE_CERN_ROOT
    //  4) Built-in pure C++17 ROOT TFile/TBasket reader, external extractor, or `root` CLI
    bool load(const std::string& path, bool force_rebuild, std::string& err_msg);

    // Loads a discovered multi-energy (or single-energy) YARR JSON chip candidate.
    bool load_json_candidate(const JsonDatasetCandidate& cand, bool force_rebuild, std::string& err_msg);

    // Loads one or multiple user-selected/dropped YARR JSON files (auto-assembling a sweep when >1).
    bool load_json_files(const std::vector<std::string>& json_paths, bool force_rebuild, std::string& err_msg);

    void close();

    bool is_loaded() const { return loaded_; }
    const DatasetInfo& info() const { return info_; }

    // Direct zero-copy pointers into memory-mapped .itkbin data (C-order [col * n_rows + row])
    const float* chip_map_ptr(int charge_idx, DataMode mode) const;
    const float* least_charge_ptr() const { return least_charge_; }
    const uint8_t* dead_mask_ptr() const { return dead_mask_; }

    // Single pixel fast lookups
    float pixel_tot(int col, int row, int charge_idx, DataMode mode) const;
    float pixel_least_charge(int col, int row) const;
    bool pixel_is_dead(int col, int row) const;

    // Dead pixel list (cached on demand)
    const std::vector<DeadPixelEntry>& dead_pixels() const;

    // High-speed in-process C++17 empirical analytics (NO FIT FUNCTIONS!)
    DetailedChargeStats compute_chip_summary(int charge_idx, DataMode mode, bool include_zero) const;

    DetailedChargeStats compute_region_detailed_slice(
        const RegionDef& reg,
        int charge_idx,
        DataMode mode,
        bool include_zero) const;

    // Exact overlap-aware standard error for Mean(reg_b) - Mean(reg_a).
    // Uses exact disjoint partition (A \ O, B \ O, O = A \cap B) when ROIs overlap.
    void compute_pairwise_delta_se(
        const RegionDef& reg_a,
        const RegionDef& reg_b,
        int charge_idx,
        DataMode mode,
        bool include_zero,
        const ChargeStatPoint& sa,
        const ChargeStatPoint& sb,
        double& out_se,
        bool& out_se_valid,
        bool& out_overlapping) const;

    RegionCompareBundle compare_regions(
        const std::vector<RegionDef>& regions,
        const std::vector<int>& charge_indices,
        DataMode mode,
        bool include_zero) const;

    std::vector<PixelReport> inspect_pixels(
        const std::vector<PixelPin>& pixels,
        const std::vector<int>& charge_indices,
        const std::vector<RegionDef>& regions,
        DataMode mode,
        bool include_zero) const;

    // Zero-rescan pixel inspector reusing already-computed Whole-Chip & Region curves
    std::vector<PixelReport> inspect_pixels_cached(
        const std::vector<PixelPin>& pixels,
        const std::vector<int>& charge_indices,
        const RegionResult& whole_chip,
        const RegionCompareBundle& reg_bundle,
        DataMode mode) const;

    // Exports (zero fit functions!)
    std::string generate_csv(
        const RegionCompareBundle& reg_bundle,
        const std::vector<PixelReport>& pix_reports,
        DataMode mode,
        bool include_zero) const;

    // Utility: discover nearby .root / .itkbin files
    static std::vector<std::string> discover_root_files(const std::string& app_dir);

private:
    bool mmap_itkbin(const std::string& bin_path, std::string& err_msg);
    bool build_cache_for_root(const std::string& root_path, const std::string& bin_path,
                              std::string& engine_used, std::string& err_msg);
    static bool validate_itkbin_file(const std::string& bin_path, DatasetInfo* out_info = nullptr);

    bool loaded_ = false;
    DatasetInfo info_;

    // OS mmap handles
    void* mmap_base_ = nullptr;
    size_t mmap_size_ = 0;
#ifdef _WIN32
    void* win_file_handle_ = nullptr;
    void* win_map_handle_ = nullptr;
#else
    int posix_fd_ = -1;
#endif

    const double* charges_ptr_ = nullptr;
    const float* tot_zoh_ = nullptr;
    const float* tot_raw_ = nullptr;
    const float* least_charge_ = nullptr;
    const uint8_t* dead_mask_ = nullptr;

    mutable std::mutex dead_list_mtx_;
    mutable bool dead_list_ready_ = false;
    mutable std::vector<DeadPixelEntry> dead_list_;
};

#ifdef _WIN32
std::wstring utf8_to_wide_path(const std::string& s);
std::string wide_to_utf8_path(const std::wstring& w);
#endif

} // namespace itk
