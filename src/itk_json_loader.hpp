#pragma once

#include <string>
#include <vector>

namespace itk {

struct JsonScanStep {
    double charge_e = 0.0;
    bool charge_known = false;
    std::string json_path;
    std::string scan_dir;
    std::string run_number;
    std::string timestamp;
};

struct JsonDatasetCandidate {
    std::string id;            // Stable key (e.g. "20UPIM04002305|0x24827")
    std::string module_sn;     // e.g. "20UPIM04002305" (empty if standalone)
    std::string chip_id;       // e.g. "0x24827"
    std::string ring_type;     // e.g. "R0", "R0.5", or ""
    std::string display_label; // Human-readable summary for UI picker
    std::vector<JsonScanStep> steps; // Sorted ascending by charge_e

    bool is_sweep() const { return steps.size() > 1; }
};

struct JsonExtractionMeta {
    std::string display_name;
    std::string engine_label;
    std::string module_sn;
    std::string chip_id;
    std::string ring_type;
    bool is_sweep = false;
    std::vector<std::string> source_files; // Ordered parallel to charges[]
};

// Parse a single YARR Histo2d JSON file (e.g. 0x*_MeanTotMap.json or 0x*_MeanTotMap-0.json).
// Reads ALL columns and ALL rows (e.g. full 400 x 384 = 153,600 pixels, no 382-row truncation).
// Output buffer is column-major: out_data[col * out_rows + row].
bool parse_yarr_histo2d_json(const std::string& path,
                             int& out_cols,
                             int& out_rows,
                             std::vector<float>& out_data_col_major,
                             std::string& out_name,
                             std::string& err_msg);

// Parse a self-contained multi-charge sweep JSON file:
//   Format A: {"Charges": [...], "Maps": [ [[...]], ... ]}
//   Format B: {"scans": [{"charge": 6000, "Data": [[...]]}, ...]}
// Returns true if the file is a valid multi-charge sweep JSON, false if not (sets out_is_sweep_format).
bool parse_self_contained_sweep_json(const std::string& path,
                                     bool& out_is_sweep_format,
                                     int& out_cols,
                                     int& out_rows,
                                     std::vector<double>& out_charges,
                                     std::vector<std::vector<float>>& out_slices,
                                     std::string& out_label,
                                     std::string& err_msg);

// Detect injected charge [e-] and YARR module metadata for a single MeanTotMap JSON file
// by inspecting sibling scanLog.json, sibling chip config .json.after, or filename tokens.
void detect_charge_and_meta_for_json(const std::string& json_path,
                                     double& out_charge,
                                     bool& out_charge_known,
                                     std::string& out_module_sn,
                                     std::string& out_chip_id,
                                     std::string& out_ring,
                                     std::string& out_run_num,
                                     std::string& out_timestamp);

// Scan a directory (up to depth 3) for YARR MeanTotMap JSONs (or flat Histo2d JSONs) and group
// them into module/chip single-energy or multi-energy sweep candidates.
std::vector<JsonDatasetCandidate> scan_directory_for_json_datasets(const std::string& dir_path);

// Given a single MeanTotMap JSON path (e.g. 3D_ToT_Scans/030089_std_totscan/0x24827_MeanTotMap.json),
// check if sibling scan folders in the parent directory form a multi-energy sweep for the same chip.
bool detect_sibling_sweep_for_json(const std::string& single_json_path,
                                   JsonDatasetCandidate& out_sweep);

// Extract a single JSON file (either a plain 1-energy Histo2d JSON or a self-contained sweep JSON)
// into a bit-exact .itkbin v1 cache file.
bool extract_json_single_to_itkbin(const std::string& json_path,
                                   const std::string& out_bin_path,
                                   JsonExtractionMeta& out_meta,
                                   std::string& err_msg);

// Extract a multi-energy sweep (from a directory scan or multi-file selection) into a .itkbin v1 cache.
// Reads all JSON files in parallel via ThreadPool.
bool extract_json_sweep_to_itkbin(const std::vector<JsonScanStep>& steps,
                                  const std::string& out_bin_path,
                                  const std::string& module_sn,
                                  const std::string& chip_id,
                                  const std::string& ring_type,
                                  JsonExtractionMeta& out_meta,
                                  std::string& err_msg);

// Build a stable cache key string from a list of JSON file paths + sizes + mtimes.
std::string build_json_sweep_cache_stem(const std::string& label,
                                        const std::vector<std::string>& json_paths);

} // namespace itk
