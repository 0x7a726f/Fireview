/*
 * Standalone high-performance C++14/17 (-O3) analytics kernel for ATLAS ITkPixV2 (.itkbin).
 *
 * Strictly empirical statistics (two-pass double-precision mean/std, exact nth_element median,
 * 160-bin histograms, row/col profiles, hit efficiency). ZERO curve fitting.
 *
 * Build (Windows MinGW GCC 6.3.0 or Linux/macOS g++):
 *   g++ -std=c++14 -O3 -Wall -Wextra -o itk_fast_stats.exe itk_fast_stats.cpp
 */

#include "itk_bin_format.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

static const int kHistBins = 160;
static const double kHistMin = 0.0;
static const double kHistMax = 16.0;
static const double kHistWidth = 0.1;
static const size_t kMaxRegions = 64;

struct RegionSpec {
    uint32_t col_min;
    uint32_t col_max;
    uint32_t row_min;
    uint32_t row_max;
};

struct StepStats {
    bool     valid;
    double   mean;
    double   std_dev;
    double   median;
    double   vmin;
    double   vmax;
    uint32_t active_count;
    uint32_t zero_count;
    uint32_t missing_count;
    double   hit_eff_pct;
};

struct AtChargeStats {
    uint32_t            charge_idx;
    double              charge;
    StepStats           summary;
    uint32_t            hist_counts[kHistBins];
    double              hist_density[kHistBins];
    std::vector<double> row_means;  // NaN if empty
    std::vector<double> col_means;  // NaN if empty
};

struct RegionResult {
    RegionSpec                 spec;
    uint32_t                   n_pixels;
    uint32_t                   n_dead_all_pulses;
    std::vector<StepStats>     full_curve;
    std::vector<AtChargeStats> at_charges;
};

// Cross-platform read-only memory-mapped file RAII wrapper
class MappedFile {
public:
    MappedFile() : data_(nullptr), size_(0)
#ifdef _WIN32
                   , file_handle_(INVALID_HANDLE_VALUE), map_handle_(nullptr)
#else
                   , fd_(-1)
#endif
    {}

    ~MappedFile() { close(); }

    bool open(const std::string& path, std::string& err_msg) {
        close();
#ifdef _WIN32
        file_handle_ = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_handle_ == INVALID_HANDLE_VALUE) {
            err_msg = "Failed to open file: " + path;
            return false;
        }
        LARGE_INTEGER li;
        if (!GetFileSizeEx(file_handle_, &li) || li.QuadPart <= 0) {
            err_msg = "Failed to query file size: " + path;
            close();
            return false;
        }
        size_ = static_cast<uint64_t>(li.QuadPart);
        map_handle_ = CreateFileMappingA(file_handle_, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!map_handle_) {
            err_msg = "CreateFileMapping failed for: " + path;
            close();
            return false;
        }
        data_ = static_cast<const uint8_t*>(MapViewOfFile(map_handle_, FILE_MAP_READ, 0, 0, 0));
        if (!data_) {
            err_msg = "MapViewOfFile failed for: " + path;
            close();
            return false;
        }
        return true;
#else
        fd_ = ::open(path.c_str(), O_RDONLY);
        if (fd_ < 0) {
            err_msg = "Failed to open file: " + path;
            return false;
        }
        struct stat st;
        if (fstat(fd_, &st) != 0 || st.st_size <= 0) {
            err_msg = "Failed to stat file: " + path;
            close();
            return false;
        }
        size_ = static_cast<uint64_t>(st.st_size);
        void* ptr = mmap(nullptr, static_cast<size_t>(size_), PROT_READ, MAP_PRIVATE, fd_, 0);
        if (ptr == MAP_FAILED) {
            err_msg = "mmap failed for: " + path;
            close();
            return false;
        }
        data_ = static_cast<const uint8_t*>(ptr);
        return true;
#endif
    }

    void close() {
#ifdef _WIN32
        if (data_) {
            UnmapViewOfFile(data_);
            data_ = nullptr;
        }
        if (map_handle_) {
            CloseHandle(map_handle_);
            map_handle_ = nullptr;
        }
        if (file_handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_handle_);
            file_handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (data_) {
            munmap(const_cast<uint8_t*>(data_), static_cast<size_t>(size_));
            data_ = nullptr;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#endif
        size_ = 0;
    }

    const uint8_t* data() const { return data_; }
    uint64_t size() const { return size_; }

private:
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    const uint8_t* data_;
    uint64_t       size_;
#ifdef _WIN32
    HANDLE file_handle_;
    HANDLE map_handle_;
#else
    int fd_;
#endif
};

// Parse unsigned integer strictly
bool parse_u32(const std::string& s, uint32_t& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    unsigned long val = std::strtoul(s.c_str(), &end, 10);
    if (!end || *end != '\0') return false;
    out = static_cast<uint32_t>(val);
    return true;
}

bool parse_charges_list(const std::string& s, std::vector<uint32_t>& out) {
    out.clear();
    if (s.empty()) return true;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t comma = s.find(',', pos);
        std::string tok = (comma == std::string::npos) ? s.substr(pos) : s.substr(pos, comma - pos);
        if (!tok.empty()) {
            uint32_t idx = 0;
            if (!parse_u32(tok, idx)) return false;
            out.push_back(idx);
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return true;
}

bool parse_regions_list(const std::string& s, std::vector<RegionSpec>& out) {
    out.clear();
    if (s.empty()) return false;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t comma = s.find(',', pos);
        std::string tok = (comma == std::string::npos) ? s.substr(pos) : s.substr(pos, comma - pos);
        if (!tok.empty()) {
            uint32_t vals[4] = {0, 0, 0, 0};
            size_t p = 0;
            for (int k = 0; k < 4; ++k) {
                size_t colon = tok.find(':', p);
                if (k < 3 && colon == std::string::npos) return false;
                if (k == 3 && colon != std::string::npos) return false;
                std::string part = (colon == std::string::npos) ? tok.substr(p) : tok.substr(p, colon - p);
                if (!parse_u32(part, vals[k])) return false;
                p = colon + 1;
            }
            RegionSpec spec;
            spec.col_min = vals[0];
            spec.col_max = vals[1];
            spec.row_min = vals[2];
            spec.row_max = vals[3];
            out.push_back(spec);
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return !out.empty() && out.size() <= kMaxRegions;
}

inline void append_str(std::string& out, const char* s) {
    out.append(s);
}

inline void append_u32(std::string& out, uint32_t v) {
    char buf[32];
    int n = std::snprintf(buf, sizeof(buf), "%u", v);
    if (n > 0) out.append(buf, static_cast<size_t>(n));
}

inline void append_num_or_null(std::string& out, double v) {
    if (!std::isfinite(v)) {
        out.append("null");
        return;
    }
    char buf[48];
    int n = std::snprintf(buf, sizeof(buf), "%.12g", v);
    if (n > 0) out.append(buf, static_cast<size_t>(n));
}

inline void append_step_stats_fields(std::string& out, const StepStats& st) {
    append_str(out, "\"mean\":");
    if (st.valid) append_num_or_null(out, st.mean); else append_str(out, "null");
    append_str(out, ",\"std\":");
    if (st.valid) append_num_or_null(out, st.std_dev); else append_str(out, "null");
    append_str(out, ",\"median\":");
    if (st.valid) append_num_or_null(out, st.median); else append_str(out, "null");
    append_str(out, ",\"min\":");
    if (st.valid) append_num_or_null(out, st.vmin); else append_str(out, "null");
    append_str(out, ",\"max\":");
    if (st.valid) append_num_or_null(out, st.vmax); else append_str(out, "null");
    append_str(out, ",\"active_count\":");
    append_u32(out, st.active_count);
    append_str(out, ",\"zero_count\":");
    append_u32(out, st.zero_count);
    append_str(out, ",\"missing_count\":");
    append_u32(out, st.missing_count);
    append_str(out, ",\"hit_eff_pct\":");
    append_num_or_null(out, st.hit_eff_pct);
}

}  // namespace

int main(int argc, char** argv) {
    const auto t_start = std::chrono::steady_clock::now();

    std::string bin_path;
    std::string mode = "zoh";
    bool include_zero = false;
    std::string charges_arg;
    std::string regions_arg;
    bool out_json = true;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--bin" && i + 1 < argc) {
            bin_path = argv[++i];
        } else if (arg == "--mode" && i + 1 < argc) {
            mode = argv[++i];
        } else if (arg == "--include-zero" && i + 1 < argc) {
            std::string v = argv[++i];
            include_zero = (v == "1" || v == "true" || v == "True");
        } else if (arg == "--charges" && i + 1 < argc) {
            charges_arg = argv[++i];
        } else if (arg == "--regions" && i + 1 < argc) {
            regions_arg = argv[++i];
        } else if (arg == "--out-json") {
            out_json = true;
        } else {
            std::cerr << "Unknown or incomplete argument: " << arg << "\n";
            return 1;
        }
    }

    if (bin_path.empty() || regions_arg.empty()) {
        std::cerr << "Usage: " << argv[0]
                  << " --bin <path.itkbin> --mode <zoh|raw> --include-zero <0|1>"
                  << " --charges <idx1,idx2,...> --regions <c0:c1:r0:r1,...> --out-json\n";
        return 1;
    }

    if (mode != "zoh" && mode != "raw") {
        std::cerr << "ERROR: --mode must be 'zoh' or 'raw'\n";
        return 2;
    }

    std::vector<uint32_t> req_charges;
    if (!parse_charges_list(charges_arg, req_charges)) {
        std::cerr << "ERROR: Invalid --charges list: " << charges_arg << "\n";
        return 2;
    }

    std::vector<RegionSpec> regions;
    if (!parse_regions_list(regions_arg, regions)) {
        std::cerr << "ERROR: Invalid --regions list (1..64 regions of cmin:cmax:rmin:rmax): "
                  << regions_arg << "\n";
        return 2;
    }

    MappedFile mapped;
    std::string err_msg;
    if (!mapped.open(bin_path, err_msg)) {
        std::cerr << "ERROR: " << err_msg << "\n";
        return 3;
    }

    if (mapped.size() < sizeof(ITKBinHeader)) {
        std::cerr << "ERROR: File too small to contain ITKBinHeader\n";
        return 4;
    }

    ITKBinHeader hdr;
    std::memcpy(&hdr, mapped.data(), sizeof(ITKBinHeader));
    if (!itk_validate_header(&hdr, mapped.size())) {
        std::cerr << "ERROR: Invalid or corrupted .itkbin header/size\n";
        return 4;
    }

    const uint32_t n_cols = hdr.n_cols;
    const uint32_t n_rows = hdr.n_rows;
    const uint32_t n_charges = hdr.n_charges;
    const size_t total_pixels = static_cast<size_t>(itk_total_pixels(n_cols, n_rows));

    for (size_t i = 0; i < req_charges.size(); ++i) {
        if (req_charges[i] >= n_charges) {
            std::cerr << "ERROR: Charge index out of range: " << req_charges[i]
                      << " (n_charges=" << n_charges << ")\n";
            return 5;
        }
    }

    for (size_t i = 0; i < regions.size(); ++i) {
        const RegionSpec& r = regions[i];
        if (r.col_min > r.col_max || r.row_min > r.row_max ||
            r.col_max >= n_cols || r.row_max >= n_rows) {
            std::cerr << "ERROR: Region bounds out of range: "
                      << r.col_min << ":" << r.col_max << ":" << r.row_min << ":" << r.row_max << "\n";
            return 5;
        }
    }

    const uint8_t* base = mapped.data();
    const double* charges =
        reinterpret_cast<const double*>(base + itk_offset_charges());
    const uint64_t cube_offset =
        (mode == "raw") ? itk_offset_tot_raw(n_cols, n_rows, n_charges)
                        : itk_offset_tot_zoh(n_charges);
    const float* cube = reinterpret_cast<const float*>(base + cube_offset);
    const uint8_t* dead_mask =
        reinterpret_cast<const uint8_t*>(base + itk_offset_dead_mask(n_cols, n_rows, n_charges));

    // Exact histogram edges matching np.linspace(0.0, 16.0, 161)
    double hist_edges[kHistBins + 1];
    for (int b = 0; b <= kHistBins; ++b) {
        hist_edges[b] = (static_cast<double>(b) * kHistMax) / static_cast<double>(kHistBins);
    }

    std::vector<RegionResult> results(regions.size());
    std::vector<float> vals_buf;
    vals_buf.reserve(total_pixels);
    const double dnan = std::numeric_limits<double>::quiet_NaN();

    for (size_t r_idx = 0; r_idx < regions.size(); ++r_idx) {
        const RegionSpec& spec = regions[r_idx];
        RegionResult& res = results[r_idx];
        res.spec = spec;

        const uint32_t n_c = spec.col_max - spec.col_min + 1u;
        const uint32_t n_r = spec.row_max - spec.row_min + 1u;
        const uint32_t n_pix = n_c * n_r;
        res.n_pixels = n_pix;

        // Dead pixels across all pulses within region
        uint32_t dead_cnt = 0u;
        for (uint32_t c = spec.col_min; c <= spec.col_max; ++c) {
            const uint8_t* dptr = dead_mask + static_cast<size_t>(c) * n_rows + spec.row_min;
            for (uint32_t r = 0; r < n_r; ++r) {
                dead_cnt += dptr[r];
            }
        }
        res.n_dead_all_pulses = dead_cnt;

        // Full curve across ALL n_charges steps
        res.full_curve.resize(n_charges);
        if (vals_buf.size() < static_cast<size_t>(n_pix)) {
            vals_buf.resize(static_cast<size_t>(n_pix));
        }
        float* const vp = vals_buf.data();

        for (uint32_t k = 0; k < n_charges; ++k) {
            const float* slice = cube + static_cast<size_t>(k) * total_pixels;
            size_t n_valid = 0u;

            uint32_t active_cnt = 0u;
            uint32_t zero_cnt = 0u;
            uint32_t miss_cnt = 0u;
            double sum = 0.0;
            float vmin = std::numeric_limits<float>::infinity();
            float vmax = -std::numeric_limits<float>::infinity();

            for (uint32_t c = spec.col_min; c <= spec.col_max; ++c) {
                const float* col_ptr = slice + static_cast<size_t>(c) * n_rows + spec.row_min;
                for (uint32_t r = 0; r < n_r; ++r) {
                    const float v = col_ptr[r];
                    if (std::isnan(v)) {
                        ++miss_cnt;
                    } else if (v > 0.0f) {
                        ++active_cnt;
                        vp[n_valid++] = v;
                        sum += static_cast<double>(v);
                        if (v < vmin) vmin = v;
                        if (v > vmax) vmax = v;
                    } else {
                        if (v == 0.0f) {
                            ++zero_cnt;
                        }
                        if (include_zero) {
                            vp[n_valid++] = v;
                            sum += static_cast<double>(v);
                            if (v < vmin) vmin = v;
                            if (v > vmax) vmax = v;
                        }
                    }
                }
            }

            StepStats st;
            st.active_count = active_cnt;
            st.zero_count = zero_cnt;
            st.missing_count = miss_cnt;
            st.hit_eff_pct =
                (n_pix > 0u) ? (100.0 * static_cast<double>(active_cnt) / static_cast<double>(n_pix)) : 0.0;

            if (n_valid == 0u) {
                st.valid = false;
                st.mean = dnan;
                st.std_dev = dnan;
                st.median = dnan;
                st.vmin = dnan;
                st.vmax = dnan;
            } else {
                st.valid = true;
                const double inv_n = 1.0 / static_cast<double>(n_valid);
                const double mean = sum * inv_n;
                st.mean = mean;
                st.vmin = static_cast<double>(vmin);
                st.vmax = static_cast<double>(vmax);

                // Two-pass exact population std in double precision
                double sq_sum = 0.0;
                for (size_t i = 0; i < n_valid; ++i) {
                    const double d = static_cast<double>(vp[i]) - mean;
                    sq_sum += d * d;
                }
                st.std_dev = std::sqrt(sq_sum * inv_n);

                // Exact median via nth_element (averaging two middle elements when even)
                const size_t mid = n_valid / 2u;
                std::nth_element(vp, vp + mid, vp + n_valid);
                double med = static_cast<double>(vp[mid]);
                if ((n_valid & 1u) == 0u) {
                    const float lower = *std::max_element(vp, vp + mid);
                    med = 0.5 * (static_cast<double>(lower) + med);
                }
                st.median = med;
            }
            res.full_curve[k] = st;
        }

        // Detailed histograms and row/col profiles at requested charges
        res.at_charges.resize(req_charges.size());
        std::vector<double> row_sum(n_r, 0.0);
        std::vector<uint32_t> row_cnt(n_r, 0u);

        for (size_t q_i = 0; q_i < req_charges.size(); ++q_i) {
            const uint32_t k = req_charges[q_i];
            AtChargeStats& ac = res.at_charges[q_i];
            ac.charge_idx = k;
            ac.charge = charges[k];
            ac.summary = res.full_curve[k];
            std::memset(ac.hist_counts, 0, sizeof(ac.hist_counts));
            ac.row_means.assign(n_r, dnan);
            ac.col_means.assign(n_c, dnan);

            std::fill(row_sum.begin(), row_sum.end(), 0.0);
            std::fill(row_cnt.begin(), row_cnt.end(), 0u);

            const float* slice = cube + static_cast<size_t>(k) * total_pixels;
            uint64_t hist_total = 0ULL;

            for (uint32_t ci = 0; ci < n_c; ++ci) {
                const uint32_t c = spec.col_min + ci;
                const float* col_ptr = slice + static_cast<size_t>(c) * n_rows + spec.row_min;
                double c_sum = 0.0;
                uint32_t c_cnt = 0u;

                for (uint32_t ri = 0; ri < n_r; ++ri) {
                    const float v = col_ptr[ri];
                    if (!std::isnan(v) && (include_zero || v > 0.0f)) {
                        const double vd = static_cast<double>(v);
                        c_sum += vd;
                        ++c_cnt;
                        row_sum[ri] += vd;
                        ++row_cnt[ri];

                        if (vd >= kHistMin && vd <= kHistMax) {
                            int b = static_cast<int>(vd * 10.0);
                            if (b >= kHistBins) b = kHistBins - 1;
                            while (b + 1 < kHistBins && vd >= hist_edges[b + 1]) ++b;
                            while (b > 0 && vd < hist_edges[b]) --b;
                            ++ac.hist_counts[b];
                            ++hist_total;
                        }
                    }
                }
                if (c_cnt > 0u) {
                    ac.col_means[ci] = c_sum / static_cast<double>(c_cnt);
                }
            }

            for (uint32_t ri = 0; ri < n_r; ++ri) {
                if (row_cnt[ri] > 0u) {
                    ac.row_means[ri] = row_sum[ri] / static_cast<double>(row_cnt[ri]);
                }
            }

            if (hist_total > 0ULL) {
                const double denom = static_cast<double>(hist_total) * kHistWidth;
                for (int b = 0; b < kHistBins; ++b) {
                    ac.hist_density[b] = static_cast<double>(ac.hist_counts[b]) / denom;
                }
            } else {
                for (int b = 0; b < kHistBins; ++b) {
                    ac.hist_density[b] = 0.0;
                }
            }
        }
    }

    const auto t_end = std::chrono::steady_clock::now();
    const double timing_ms =
        std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(t_end - t_start).count();

    if (out_json) {
        std::string out;
        out.reserve(65536 + regions.size() * 16384);

        append_str(out, "{\"mode\":\"");
        out.append(mode);
        append_str(out, "\",\"include_zero\":");
        append_str(out, include_zero ? "true" : "false");
        append_str(out, ",\"n_cols\":");
        append_u32(out, n_cols);
        append_str(out, ",\"n_rows\":");
        append_u32(out, n_rows);
        append_str(out, ",\"n_charges\":");
        append_u32(out, n_charges);
        append_str(out, ",\"timing_ms\":");
        append_num_or_null(out, timing_ms);

        append_str(out, ",\"charges\":[");
        for (uint32_t k = 0; k < n_charges; ++k) {
            if (k > 0) out.push_back(',');
            append_num_or_null(out, charges[k]);
        }

        append_str(out, "],\"regions\":[");
        for (size_t r_idx = 0; r_idx < results.size(); ++r_idx) {
            if (r_idx > 0) out.push_back(',');
            const RegionResult& res = results[r_idx];
            append_str(out, "{\"col_min\":");
            append_u32(out, res.spec.col_min);
            append_str(out, ",\"col_max\":");
            append_u32(out, res.spec.col_max);
            append_str(out, ",\"row_min\":");
            append_u32(out, res.spec.row_min);
            append_str(out, ",\"row_max\":");
            append_u32(out, res.spec.row_max);
            append_str(out, ",\"n_pixels\":");
            append_u32(out, res.n_pixels);
            append_str(out, ",\"n_dead_all_pulses\":");
            append_u32(out, res.n_dead_all_pulses);

            append_str(out, ",\"full_curve\":[");
            for (uint32_t k = 0; k < n_charges; ++k) {
                if (k > 0) out.push_back(',');
                append_str(out, "{\"charge_idx\":");
                append_u32(out, k);
                append_str(out, ",\"charge\":");
                append_num_or_null(out, charges[k]);
                out.push_back(',');
                append_step_stats_fields(out, res.full_curve[k]);
                out.push_back('}');
            }

            append_str(out, "],\"at_charges\":[");
            for (size_t q_i = 0; q_i < res.at_charges.size(); ++q_i) {
                if (q_i > 0) out.push_back(',');
                const AtChargeStats& ac = res.at_charges[q_i];
                append_str(out, "{\"charge_idx\":");
                append_u32(out, ac.charge_idx);
                append_str(out, ",\"charge\":");
                append_num_or_null(out, ac.charge);
                out.push_back(',');
                append_step_stats_fields(out, ac.summary);

                append_str(out, ",\"hist_counts\":[");
                for (int b = 0; b < kHistBins; ++b) {
                    if (b > 0) out.push_back(',');
                    append_u32(out, ac.hist_counts[b]);
                }
                append_str(out, "],\"hist_density\":[");
                for (int b = 0; b < kHistBins; ++b) {
                    if (b > 0) out.push_back(',');
                    append_num_or_null(out, ac.hist_density[b]);
                }
                append_str(out, "],\"row_means\":[");
                for (size_t ri = 0; ri < ac.row_means.size(); ++ri) {
                    if (ri > 0) out.push_back(',');
                    append_num_or_null(out, ac.row_means[ri]);
                }
                append_str(out, "],\"col_means\":[");
                for (size_t ci = 0; ci < ac.col_means.size(); ++ci) {
                    if (ci > 0) out.push_back(',');
                    append_num_or_null(out, ac.col_means[ci]);
                }
                append_str(out, "]}");
            }
            append_str(out, "]}");
        }
        append_str(out, "]}\n");

        std::fwrite(out.data(), 1, out.size(), stdout);
    }

    return 0;
}
