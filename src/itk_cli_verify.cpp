#include "itk_core.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

std::vector<std::string> split_str(const std::string& s, char delim) {
    std::vector<std::string> out;
    if (s.empty()) return out;
    size_t start = 0;
    while (start <= s.size()) {
        size_t pos = s.find(delim, start);
        if (pos == std::string::npos) {
            out.push_back(s.substr(start));
            break;
        }
        out.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

void write_json_str(std::ostream& os, const std::string& s) {
    os << '"';
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '"':  os << "\\\""; break;
            case '\\': os << "\\\\"; break;
            case '\b': os << "\\b";  break;
            case '\f': os << "\\f";  break;
            case '\n': os << "\\n";  break;
            case '\r': os << "\\r";  break;
            case '\t': os << "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    os << buf;
                } else {
                    os << static_cast<char>(c);
                }
                break;
        }
    }
    os << '"';
}

void write_json_num(std::ostream& os, double v) {
    if (!std::isfinite(v)) {
        os << "null";
        return;
    }
    if (v == 0.0) {
        os << "0";
        return;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.17g", v);
    os << buf;
}

void write_json_opt_num(std::ostream& os, bool valid, double v) {
    if (!valid || !std::isfinite(v)) {
        os << "null";
    } else {
        write_json_num(os, v);
    }
}

void write_charge_stat_point(std::ostream& os, const itk::ChargeStatPoint& p) {
    os << "{\"charge_idx\":" << p.charge_idx
       << ",\"charge\":"; write_json_num(os, p.charge);
    os << ",\"has_value\":" << (p.has_value ? "true" : "false")
       << ",\"mean\":"; write_json_opt_num(os, p.has_value, p.mean);
    os << ",\"std\":"; write_json_opt_num(os, p.has_value, p.std_dev);
    os << ",\"median\":"; write_json_opt_num(os, p.has_value, p.median);
    os << ",\"min\":"; write_json_opt_num(os, p.has_value, p.min_val);
    os << ",\"max\":"; write_json_opt_num(os, p.has_value, p.max_val);
    os << ",\"active_count\":" << p.active_count
       << ",\"zero_count\":" << p.zero_count
       << ",\"missing_count\":" << p.missing_count
       << ",\"hit_eff_pct\":"; write_json_num(os, p.hit_eff_pct);
    os << "}";
}

void write_detailed_stats(std::ostream& os, const itk::DetailedChargeStats& d) {
    const itk::ChargeStatPoint& p = d.summary;
    os << "{\"charge_idx\":" << p.charge_idx
       << ",\"charge\":"; write_json_num(os, p.charge);
    os << ",\"has_value\":" << (p.has_value ? "true" : "false")
       << ",\"mean\":"; write_json_opt_num(os, p.has_value, p.mean);
    os << ",\"std\":"; write_json_opt_num(os, p.has_value, p.std_dev);
    os << ",\"median\":"; write_json_opt_num(os, p.has_value, p.median);
    os << ",\"min\":"; write_json_opt_num(os, p.has_value, p.min_val);
    os << ",\"max\":"; write_json_opt_num(os, p.has_value, p.max_val);
    os << ",\"active_count\":" << p.active_count
       << ",\"zero_count\":" << p.zero_count
       << ",\"missing_count\":" << p.missing_count
       << ",\"hit_eff_pct\":"; write_json_num(os, p.hit_eff_pct);

    os << ",\"hist_counts\":[";
    for (size_t i = 0; i < d.hist_counts.size(); ++i) {
        if (i > 0) os << ',';
        os << d.hist_counts[i];
    }
    os << "],\"hist_density\":[";
    for (size_t i = 0; i < d.hist_density.size(); ++i) {
        if (i > 0) os << ',';
        write_json_num(os, d.hist_density[i]);
    }
    os << "],\"row_means\":[";
    for (size_t i = 0; i < d.row_means.size(); ++i) {
        if (i > 0) os << ',';
        write_json_num(os, d.row_means[i]);
    }
    os << "],\"col_means\":[";
    for (size_t i = 0; i < d.col_means.size(); ++i) {
        if (i > 0) os << ',';
        write_json_num(os, d.col_means[i]);
    }
    os << "]}";
}

void write_pixel_vs_target(std::ostream& os, const itk::PixelVsTarget& vt) {
    os << "{\"target_name\":"; write_json_str(os, vt.target_name);
    os << ",\"has_target\":" << (vt.has_target ? "true" : "false")
       << ",\"target_mean\":"; write_json_opt_num(os, vt.has_target, vt.target_mean);
    os << ",\"target_std\":"; write_json_opt_num(os, vt.has_target, vt.target_std);
    os << ",\"has_delta\":" << (vt.has_delta ? "true" : "false")
       << ",\"delta\":"; write_json_opt_num(os, vt.has_delta, vt.delta);
    os << ",\"has_zscore\":" << (vt.has_zscore ? "true" : "false")
       << ",\"zscore\":"; write_json_opt_num(os, vt.has_zscore, vt.zscore);
    os << "}";
}

bool write_binary_file(const std::string& path, const void* data, size_t n_bytes, std::string& err) {
    std::ofstream ofs(path.c_str(), std::ios::binary | std::ios::trunc);
    if (!ofs) {
        err = "Failed to open binary output file: " + path;
        return false;
    }
    if (n_bytes > 0) {
        ofs.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(n_bytes));
    }
    if (!ofs.good()) {
        err = "Write failure on binary output file: " + path;
        return false;
    }
    return true;
}

bool write_text_file(const std::string& path, const std::string& content, std::string& err) {
    std::ofstream ofs(path.c_str(), std::ios::binary | std::ios::trunc);
    if (!ofs) {
        err = "Failed to open text output file: " + path;
        return false;
    }
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!ofs.good()) {
        err = "Write failure on text output file: " + path;
        return false;
    }
    return true;
}

void print_usage(const char* prog) {
    std::cerr << "Usage: " << prog
              << " --file <path> --mode <zoh|raw> --include-zero <0|1>"
              << " --charges <c1,c2,...> --regions <name:c0:c1:r0:r1,...>"
              << " [--pixels <c:r,...>]"
              << " [--dump-map <idx:out.bin>]"
              << " [--dump-least <out.bin>]"
              << " [--dump-dead <out.bin>]"
              << " [--export-macro <out.C>]"
              << " [--export-csv <out.csv>]"
              << " [--force-rebuild]\n";
}

} // namespace

int main(int argc, char** argv) {
    std::string file_path;
    std::string mode_str = "zoh";
    bool include_zero = false;
    bool force_rebuild = false;
    std::string charges_str;
    std::string regions_str;
    std::string pixels_str;
    std::vector<std::pair<int, std::string>> dump_maps;
    std::string dump_least_path;
    std::string dump_dead_path;
    std::string export_macro_path;
    std::string export_csv_path;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--file" && i + 1 < argc) {
            file_path = argv[++i];
        } else if (arg == "--mode" && i + 1 < argc) {
            mode_str = argv[++i];
        } else if (arg == "--include-zero" && i + 1 < argc) {
            include_zero = (std::atoi(argv[++i]) != 0);
        } else if (arg == "--charges" && i + 1 < argc) {
            charges_str = argv[++i];
        } else if (arg == "--regions" && i + 1 < argc) {
            regions_str = argv[++i];
        } else if (arg == "--pixels" && i + 1 < argc) {
            pixels_str = argv[++i];
        } else if (arg == "--dump-map" && i + 1 < argc) {
            std::string spec = argv[++i];
            size_t colon = spec.find(':');
            if (colon == std::string::npos || colon == 0 || colon + 1 >= spec.size()) {
                std::cerr << "Invalid --dump-map format (expected idx:out.bin): " << spec << "\n";
                return 2;
            }
            int idx = std::atoi(spec.substr(0, colon).c_str());
            std::string out_p = spec.substr(colon + 1);
            dump_maps.push_back(std::make_pair(idx, out_p));
        } else if (arg == "--dump-least" && i + 1 < argc) {
            dump_least_path = argv[++i];
        } else if (arg == "--dump-dead" && i + 1 < argc) {
            dump_dead_path = argv[++i];
        } else if (arg == "--export-macro" && i + 1 < argc) {
            export_macro_path = argv[++i];
        } else if (arg == "--export-csv" && i + 1 < argc) {
            export_csv_path = argv[++i];
        } else if (arg == "--force-rebuild") {
            force_rebuild = true;
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            std::cerr << "Unknown or incomplete argument: " << arg << "\n";
            print_usage(argv[0]);
            return 2;
        }
    }

    if (file_path.empty()) {
        std::cerr << "ERROR: --file is required.\n";
        print_usage(argv[0]);
        return 2;
    }

    itk::DataMode mode = itk::DataMode::ZOH;
    if (mode_str == "zoh" || mode_str == "ZOH") {
        mode = itk::DataMode::ZOH;
    } else if (mode_str == "raw" || mode_str == "RAW" || mode_str == "Raw") {
        mode = itk::DataMode::Raw;
    } else {
        std::cerr << "ERROR: Invalid --mode '" << mode_str << "' (expected zoh or raw).\n";
        return 2;
    }

    // Parse charge indices
    std::vector<int> charge_indices;
    if (!charges_str.empty()) {
        std::vector<std::string> toks = split_str(charges_str, ',');
        for (size_t i = 0; i < toks.size(); ++i) {
            if (!toks[i].empty()) {
                charge_indices.push_back(std::atoi(toks[i].c_str()));
            }
        }
    }

    // Parse regions: name:c0:c1:r0:r1,...
    std::vector<itk::RegionDef> regions;
    if (!regions_str.empty()) {
        std::vector<std::string> rtoks = split_str(regions_str, ',');
        for (size_t i = 0; i < rtoks.size(); ++i) {
            if (rtoks[i].empty()) continue;
            std::vector<std::string> fields = split_str(rtoks[i], ':');
            if (fields.size() != 5) {
                std::cerr << "ERROR: Invalid region spec '" << rtoks[i]
                          << "' (expected name:c0:c1:r0:r1).\n";
                return 2;
            }
            itk::RegionDef r{};
            r.id = static_cast<int>(i);
            r.name = fields[0];
            r.col_min = std::atoi(fields[1].c_str());
            r.col_max = std::atoi(fields[2].c_str());
            r.row_min = std::atoi(fields[3].c_str());
            r.row_max = std::atoi(fields[4].c_str());
            r.visible = true;
            regions.push_back(r);
        }
    }

    // Parse pinned pixels: c:r,...
    std::vector<itk::PixelPin> pixels;
    if (!pixels_str.empty()) {
        std::vector<std::string> ptoks = split_str(pixels_str, ',');
        for (size_t i = 0; i < ptoks.size(); ++i) {
            if (ptoks[i].empty()) continue;
            std::vector<std::string> fields = split_str(ptoks[i], ':');
            if (fields.size() != 2) {
                std::cerr << "ERROR: Invalid pixel spec '" << ptoks[i]
                          << "' (expected col:row).\n";
                return 2;
            }
            itk::PixelPin pin{};
            pin.col = std::atoi(fields[0].c_str());
            pin.row = std::atoi(fields[1].c_str());
            pin.pix_id = pin.col * 384 + pin.row;
            pin.label = "P(" + fields[0] + "," + fields[1] + ")";
            pixels.push_back(pin);
        }
    }

    // Load dataset
    itk::ITKDataset ds;
    std::string err;
    if (!ds.load(file_path, force_rebuild, err)) {
        std::cerr << "ERROR: " << err << "\n";
        return 1;
    }

    const itk::DatasetInfo& info = ds.info();
    if (charge_indices.empty() && info.n_charges > 0) {
        charge_indices.push_back(0);
    }

    // Update pix_id using actual dataset n_rows
    for (size_t i = 0; i < pixels.size(); ++i) {
        pixels[i].pix_id = pixels[i].col * info.n_rows + pixels[i].row;
    }

    // Binary dumps
    for (size_t i = 0; i < dump_maps.size(); ++i) {
        const int idx = dump_maps[i].first;
        const float* ptr = ds.chip_map_ptr(idx, mode);
        if (!ptr) {
            std::cerr << "ERROR: Invalid charge index for --dump-map: " << idx << "\n";
            return 3;
        }
        if (!write_binary_file(dump_maps[i].second, ptr,
                               static_cast<size_t>(info.total_pixels) * sizeof(float), err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 3;
        }
    }
    if (!dump_least_path.empty()) {
        if (!write_binary_file(dump_least_path, ds.least_charge_ptr(),
                               static_cast<size_t>(info.total_pixels) * sizeof(float), err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 3;
        }
    }
    if (!dump_dead_path.empty()) {
        if (!write_binary_file(dump_dead_path, ds.dead_mask_ptr(),
                               static_cast<size_t>(info.total_pixels) * sizeof(uint8_t), err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 3;
        }
    }

    // Run analytics
    std::vector<itk::DetailedChargeStats> chip_summaries;
    chip_summaries.reserve(charge_indices.size());
    for (size_t i = 0; i < charge_indices.size(); ++i) {
        const int k = charge_indices[i];
        if (k >= 0 && k < info.n_charges) {
            chip_summaries.push_back(ds.compute_chip_summary(k, mode, include_zero));
        }
    }

    itk::RegionCompareBundle reg_bundle = ds.compare_regions(regions, charge_indices, mode, include_zero);
    std::vector<itk::PixelReport> pix_reports = ds.inspect_pixels(pixels, charge_indices, regions, mode, include_zero);

    // Optional exports
    if (!export_macro_path.empty()) {
        std::string macro = ds.generate_root_macro(charge_indices, regions, pixels, mode);
        if (!write_text_file(export_macro_path, macro, err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 4;
        }
    }
    if (!export_csv_path.empty()) {
        std::string csv = ds.generate_csv(reg_bundle, pix_reports, mode, include_zero);
        if (!write_text_file(export_csv_path, csv, err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 4;
        }
    }

    // Emit strict valid JSON to stdout
    const std::vector<itk::DeadPixelEntry>& dead_list = ds.dead_pixels();

    std::ostream& os = std::cout;
    os << "{";

    // info
    os << "\"info\":{";
    os << "\"filename\":"; write_json_str(os, info.filename);
    os << ",\"source_path\":"; write_json_str(os, info.source_path);
    os << ",\"cache_path\":"; write_json_str(os, info.cache_path);
    os << ",\"engine_used\":"; write_json_str(os, info.engine_used);
    os << ",\"cache_hit\":" << (info.cache_hit ? "true" : "false");
    os << ",\"load_time_ms\":"; write_json_num(os, info.load_time_ms);
    os << ",\"n_cols\":" << info.n_cols;
    os << ",\"n_rows\":" << info.n_rows;
    os << ",\"total_pixels\":" << info.total_pixels;
    os << ",\"n_charges\":" << info.n_charges;
    os << ",\"is_plateau_compressed\":" << (info.is_plateau_compressed ? "true" : "false");
    os << ",\"total_dead_pixels\":" << info.total_dead_pixels;
    os << ",\"charges\":[";
    for (size_t i = 0; i < info.charges.size(); ++i) {
        if (i > 0) os << ',';
        write_json_num(os, info.charges[i]);
    }
    os << "],\"dead_pixels\":[";
    for (size_t i = 0; i < dead_list.size(); ++i) {
        if (i > 0) os << ',';
        os << "[" << dead_list[i].pix_id << "," << dead_list[i].col << "," << dead_list[i].row << "]";
    }
    os << "]}";

    // chip_summaries
    os << ",\"chip_summaries\":[";
    for (size_t i = 0; i < chip_summaries.size(); ++i) {
        if (i > 0) os << ',';
        write_detailed_stats(os, chip_summaries[i]);
    }
    os << "]";

    // compare_regions
    os << ",\"compare_regions\":{";
    os << "\"charge_indices\":[";
    for (size_t i = 0; i < reg_bundle.charge_indices.size(); ++i) {
        if (i > 0) os << ',';
        os << reg_bundle.charge_indices[i];
    }
    os << "],\"compute_ms\":"; write_json_num(os, reg_bundle.compute_ms);
    os << ",\"regions\":[";
    for (size_t ri = 0; ri < reg_bundle.regions.size(); ++ri) {
        if (ri > 0) os << ',';
        const itk::RegionResult& rr = reg_bundle.regions[ri];
        os << "{\"id\":" << rr.region.id
           << ",\"name\":"; write_json_str(os, rr.region.name);
        os << ",\"col_min\":" << rr.region.col_min
           << ",\"col_max\":" << rr.region.col_max
           << ",\"row_min\":" << rr.region.row_min
           << ",\"row_max\":" << rr.region.row_max
           << ",\"n_pixels\":" << rr.n_pixels
           << ",\"n_dead_all_pulses\":" << rr.n_dead_all_pulses
           << ",\"full_curve\":[";
        for (size_t k = 0; k < rr.full_curve.size(); ++k) {
            if (k > 0) os << ',';
            write_charge_stat_point(os, rr.full_curve[k]);
        }
        os << "],\"at_charges\":[";
        for (size_t qi = 0; qi < rr.at_charges.size(); ++qi) {
            if (qi > 0) os << ',';
            write_detailed_stats(os, rr.at_charges[qi]);
        }
        os << "]}";
    }
    os << "],\"pairwise\":[";
    for (size_t i = 0; i < reg_bundle.pairwise.size(); ++i) {
        if (i > 0) os << ',';
        const itk::PairwiseDiff& pd = reg_bundle.pairwise[i];
        os << "{\"charge_idx\":" << pd.charge_idx
           << ",\"charge\":"; write_json_num(os, pd.charge);
        os << ",\"idx_a\":" << pd.idx_a
           << ",\"idx_b\":" << pd.idx_b
           << ",\"name_a\":"; write_json_str(os, pd.name_a);
        os << ",\"name_b\":"; write_json_str(os, pd.name_b);
        os << ",\"valid\":" << (pd.valid ? "true" : "false")
           << ",\"mean_a\":"; write_json_opt_num(os, pd.valid, pd.mean_a);
        os << ",\"mean_b\":"; write_json_opt_num(os, pd.valid, pd.mean_b);
        os << ",\"delta\":"; write_json_opt_num(os, pd.valid, pd.delta);
        os << ",\"ratio_valid\":" << (pd.ratio_valid ? "true" : "false")
           << ",\"ratio\":"; write_json_opt_num(os, pd.ratio_valid, pd.ratio);
        os << ",\"pct_offset\":"; write_json_opt_num(os, pd.ratio_valid, pd.pct_offset);
        os << "}";
    }
    os << "]}";

    // inspect_pixels
    os << ",\"inspect_pixels\":[";
    for (size_t pi = 0; pi < pix_reports.size(); ++pi) {
        if (pi > 0) os << ',';
        const itk::PixelReport& pr = pix_reports[pi];
        os << "{\"pix_id\":" << pr.pix_id
           << ",\"col\":" << pr.col
           << ",\"row\":" << pr.row
           << ",\"is_dead_all_pulses\":" << (pr.is_dead_all_pulses ? "true" : "false")
           << ",\"has_least_charge\":" << (pr.has_least_charge ? "true" : "false")
           << ",\"least_charge\":"; write_json_opt_num(os, pr.has_least_charge, pr.least_charge);
        os << ",\"curve_zoh\":[";
        for (size_t k = 0; k < pr.curve_zoh.size(); ++k) {
            if (k > 0) os << ',';
            write_json_num(os, static_cast<double>(pr.curve_zoh[k]));
        }
        os << "],\"curve_raw\":[";
        for (size_t k = 0; k < pr.curve_raw.size(); ++k) {
            if (k > 0) os << ',';
            write_json_num(os, static_cast<double>(pr.curve_raw[k]));
        }
        os << "],\"at_charges\":[";
        for (size_t qi = 0; qi < pr.at_charges.size(); ++qi) {
            if (qi > 0) os << ',';
            const itk::PixelAtCharge& pac = pr.at_charges[qi];
            os << "{\"charge_idx\":" << pac.charge_idx
               << ",\"charge\":"; write_json_num(os, pac.charge);
            os << ",\"has_tot\":" << (pac.has_tot ? "true" : "false")
               << ",\"tot\":"; write_json_opt_num(os, pac.has_tot, pac.tot);
            os << ",\"vs_chip\":"; write_pixel_vs_target(os, pac.vs_chip);
            os << ",\"vs_regions\":[";
            for (size_t ri = 0; ri < pac.vs_regions.size(); ++ri) {
                if (ri > 0) os << ',';
                write_pixel_vs_target(os, pac.vs_regions[ri]);
            }
            os << "]}";
        }
        os << "]}";
    }
    os << "]}\n";

    return 0;
}
