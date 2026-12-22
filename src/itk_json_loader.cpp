#include "itk_json_loader.hpp"
#include "itk_core.hpp"
#include "itk_bin_format.h"
#include "itk_thread_pool.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace itk {

namespace {

namespace fs = std::filesystem;

fs::path make_fs_path(const std::string& utf8_path) {
#ifdef _WIN32
    return fs::path(utf8_to_wide_path(utf8_path));
#else
    return fs::path(utf8_path);
#endif
}

std::string fs_path_to_utf8(const fs::path& p) {
#ifdef _WIN32
    return wide_to_utf8_path(p.wstring());
#else
    return p.string();
#endif
}

std::string to_lower_str(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool ends_with_ci(const std::string& s, const std::string& suf) {
    if (s.size() < suf.size()) return false;
    return to_lower_str(s.substr(s.size() - suf.size())) == to_lower_str(suf);
}

bool read_file_to_string(const std::string& path, std::string& out, std::string& err_msg) {
    std::ifstream ifs(make_fs_path(path), std::ios::binary | std::ios::ate);
    if (!ifs) {
        err_msg = "Could not open JSON file: " + path;
        return false;
    }
    const std::streamsize sz = ifs.tellg();
    if (sz <= 0) {
        err_msg = "JSON file is empty: " + path;
        return false;
    }
    if (sz > 512LL * 1024LL * 1024LL) {
        err_msg = "JSON file exceeds 512 MB safety limit: " + path;
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(&out[0], sz)) {
        err_msg = "Failed to read JSON file: " + path;
        return false;
    }
    // Strip UTF-8 BOM if present
    if (out.size() >= 3 &&
        static_cast<unsigned char>(out[0]) == 0xEF &&
        static_cast<unsigned char>(out[1]) == 0xBB &&
        static_cast<unsigned char>(out[2]) == 0xBF) {
        out.erase(0, 3);
    }
    return true;
}

// ============================================================================
// Minimal, fast, spec-compliant C++17 streaming JSON cursor
// ============================================================================

struct JsonCursor {
    const char* s = nullptr;
    size_t len = 0;
    size_t pos = 0;

    explicit JsonCursor(const std::string& text) : s(text.data()), len(text.size()), pos(0) {}

    void skip_ws() {
        while (pos < len) {
            const unsigned char c = static_cast<unsigned char>(s[pos]);
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos;
            } else {
                break;
            }
        }
    }

    char peek() {
        skip_ws();
        return (pos < len) ? s[pos] : '\0';
    }

    bool consume(char ch) {
        skip_ws();
        if (pos < len && s[pos] == ch) {
            ++pos;
            return true;
        }
        return false;
    }

    bool parse_string(std::string& out) {
        skip_ws();
        if (pos >= len || s[pos] != '"') return false;
        ++pos;
        out.clear();
        while (pos < len) {
            char c = s[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= len) return false;
                char esc = s[pos++];
                switch (esc) {
                case '"':  out.push_back('"');  break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/');  break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u':
                    if (pos + 4 <= len) pos += 4;
                    out.push_back('?');
                    break;
                default:
                    out.push_back(esc);
                    break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    // Fast number (or null/NaN -> quiet_NaN) parser with fast decimal path + strtod fallback
    bool parse_number_or_null(double& out) {
        skip_ws();
        if (pos >= len) return false;
        if (s[pos] == 'n' && pos + 4 <= len && std::memcmp(s + pos, "null", 4) == 0) {
            pos += 4;
            out = std::numeric_limits<double>::quiet_NaN();
            return true;
        }
        if ((s[pos] == 'N' || s[pos] == 'n') && pos + 3 <= len &&
            (std::memcmp(s + pos, "NaN", 3) == 0 || std::memcmp(s + pos, "nan", 3) == 0)) {
            pos += 3;
            out = std::numeric_limits<double>::quiet_NaN();
            return true;
        }
        const char* p = s + pos;
        const char* end_buf = s + len;
        bool neg = false;
        if (p < end_buf && *p == '-') {
            neg = true;
            ++p;
        }
        if (p < end_buf && *p >= '0' && *p <= '9') {
            uint64_t int_part = 0;
            int int_digits = 0;
            while (p < end_buf && *p >= '0' && *p <= '9') {
                if (int_digits < 15) int_part = int_part * 10u + static_cast<uint64_t>(*p - '0');
                ++int_digits;
                ++p;
            }
            if (int_digits <= 15 && p < end_buf && *p != 'e' && *p != 'E') {
                double val = static_cast<double>(int_part);
                if (*p == '.') {
                    ++p;
                    uint64_t frac_part = 0;
                    double frac_scale = 1.0;
                    int frac_digits = 0;
                    while (p < end_buf && *p >= '0' && *p <= '9') {
                        if (frac_digits < 15) {
                            frac_part = frac_part * 10u + static_cast<uint64_t>(*p - '0');
                            frac_scale *= 10.0;
                        }
                        ++frac_digits;
                        ++p;
                    }
                    if (frac_digits == 0) return false;
                    if (p < end_buf && (*p == 'e' || *p == 'E')) {
                        goto use_strtod;
                    }
                    val += static_cast<double>(frac_part) / frac_scale;
                }
                out = neg ? -val : val;
                pos = static_cast<size_t>(p - s);
                return true;
            }
        }
    use_strtod:
        char* endptr = nullptr;
        double v = std::strtod(s + pos, &endptr);
        if (endptr == s + pos) return false;
        out = v;
        pos = static_cast<size_t>(endptr - s);
        return true;
    }

    bool skip_value(int depth = 0) {
        if (depth > 64) return false;
        char c = peek();
        if (c == '"') {
            std::string tmp;
            return parse_string(tmp);
        }
        if (c == '{') {
            ++pos;
            if (consume('}')) return true;
            while (true) {
                std::string k;
                if (!parse_string(k)) return false;
                if (!consume(':')) return false;
                if (!skip_value(depth + 1)) return false;
                if (consume('}')) return true;
                if (!consume(',')) return false;
            }
        }
        if (c == '[') {
            ++pos;
            if (consume(']')) return true;
            while (true) {
                if (!skip_value(depth + 1)) return false;
                if (consume(']')) return true;
                if (!consume(',')) return false;
            }
        }
        if (c == 't' && pos + 4 <= len && std::memcmp(s + pos, "true", 4) == 0) {
            pos += 4;
            return true;
        }
        if (c == 'f' && pos + 5 <= len && std::memcmp(s + pos, "false", 5) == 0) {
            pos += 5;
            return true;
        }
        if (c == 'n' && pos + 4 <= len && std::memcmp(s + pos, "null", 4) == 0) {
            pos += 4;
            return true;
        }
        double dummy = 0.0;
        return parse_number_or_null(dummy);
    }

    bool parse_1d_double_array(std::vector<double>& out) {
        out.clear();
        if (!consume('[')) return false;
        if (consume(']')) return true;
        while (true) {
            double v = 0.0;
            if (!parse_number_or_null(v)) return false;
            out.push_back(v);
            if (consume(']')) return true;
            if (!consume(',')) return false;
        }
    }

    // Parses a 2D numeric matrix [[row0, row1, ...], ...] into column-major flat float buffer
    bool parse_2d_float_matrix(int& out_cols, int& out_rows, std::vector<float>& out_flat, std::string& err_msg) {
        out_cols = 0;
        out_rows = 0;
        out_flat.clear();
        if (!consume('[')) {
            err_msg = "Expected '[' at start of 2D Data matrix.";
            return false;
        }
        if (consume(']')) {
            err_msg = "2D Data matrix is empty.";
            return false;
        }

        if (peek() != '[') {
            err_msg = "JSON 'Data' is a 1D array (e.g. Histo1d), not a 2D pixel matrix.";
            return false;
        }

        int expected_rows = -1;
        out_flat.reserve(400u * 384u);

        while (true) {
            if (!consume('[')) {
                err_msg = "Expected '[' for column " + std::to_string(out_cols) + " in Data matrix.";
                return false;
            }
            int row_count = 0;
            if (!consume(']')) {
                while (true) {
                    double v = 0.0;
                    if (!parse_number_or_null(v)) {
                        err_msg = "Invalid numeric entry at col " + std::to_string(out_cols) +
                                  ", row " + std::to_string(row_count) + ".";
                        return false;
                    }
                    out_flat.push_back(static_cast<float>(v));
                    ++row_count;
                    if (consume(']')) break;
                    if (!consume(',')) {
                        err_msg = "Expected ',' or ']' at col " + std::to_string(out_cols) +
                                  ", row " + std::to_string(row_count) + ".";
                        return false;
                    }
                }
            }
            if (expected_rows < 0) {
                if (row_count <= 0 || row_count > 4096) {
                    err_msg = "Invalid row count in JSON Data matrix: " + std::to_string(row_count);
                    return false;
                }
                expected_rows = row_count;
            } else if (row_count != expected_rows) {
                err_msg = "Inconsistent row count in JSON Data matrix at col " + std::to_string(out_cols) +
                          " (got " + std::to_string(row_count) + ", expected " + std::to_string(expected_rows) + ").";
                return false;
            }
            ++out_cols;
            if (out_cols > 4096) {
                err_msg = "Column count exceeds 4096 limit in JSON Data matrix.";
                return false;
            }
            if (consume(']')) break;
            if (!consume(',')) {
                err_msg = "Expected ',' or ']' after column " + std::to_string(out_cols - 1) + ".";
                return false;
            }
        }

        out_rows = expected_rows;
        if (out_cols <= 0 || out_rows <= 0) {
            err_msg = "Empty 2D Data matrix.";
            return false;
        }
        return true;
    }
};

// Lightweight JSON key extractor for small metadata files (scanLog.json, chip configs)
bool extract_json_number_by_key(const std::string& content, const std::string& key, double& out_val) {
    const std::string needle = "\"" + key + "\"";
    size_t p = content.find(needle);
    while (p != std::string::npos) {
        size_t q = p + needle.size();
        while (q < content.size() && (content[q] == ' ' || content[q] == '\t' || content[q] == '\r' || content[q] == '\n')) ++q;
        if (q < content.size() && content[q] == ':') {
            ++q;
            while (q < content.size() && (content[q] == ' ' || content[q] == '\t' || content[q] == '\r' || content[q] == '\n')) ++q;
            if (q < content.size()) {
                char* endp = nullptr;
                double v = std::strtod(content.c_str() + q, &endp);
                if (endp != content.c_str() + q && std::isfinite(v)) {
                    out_val = v;
                    return true;
                }
            }
        }
        p = content.find(needle, p + needle.size());
    }
    return false;
}

bool extract_json_string_by_key(const std::string& content, const std::string& key, std::string& out_val) {
    const std::string needle = "\"" + key + "\"";
    size_t p = content.find(needle);
    while (p != std::string::npos) {
        size_t q = p + needle.size();
        while (q < content.size() && (content[q] == ' ' || content[q] == '\t' || content[q] == '\r' || content[q] == '\n')) ++q;
        if (q < content.size() && content[q] == ':') {
            ++q;
            while (q < content.size() && (content[q] == ' ' || content[q] == '\t' || content[q] == '\r' || content[q] == '\n')) ++q;
            if (q < content.size() && content[q] == '"') {
                JsonCursor cur(content);
                cur.pos = q;
                if (cur.parse_string(out_val)) return true;
            }
        }
        p = content.find(needle, p + needle.size());
    }
    return false;
}

bool extract_json_array_by_key(const std::string& content, const std::string& key, std::vector<double>& out_vec) {
    const std::string needle = "\"" + key + "\"";
    size_t p = content.find(needle);
    while (p != std::string::npos) {
        size_t q = p + needle.size();
        while (q < content.size() && (content[q] == ' ' || content[q] == '\t' || content[q] == '\r' || content[q] == '\n')) ++q;
        if (q < content.size() && content[q] == ':') {
            ++q;
            JsonCursor cur(content);
            cur.pos = q;
            if (cur.parse_1d_double_array(out_vec)) return true;
        }
        p = content.find(needle, p + needle.size());
    }
    return false;
}

// Parse charge from filename tokens like "6000e", "6ke", "q6000", "6.0ke-", etc.
bool try_parse_charge_from_filename(const std::string& filename, double& out_charge) {
    std::string low = to_lower_str(filename);
    try {
        std::smatch m;
        if (std::regex_search(low, m, std::regex(R"((?:^|[^0-9a-z])([0-9]+(?:\.[0-9]+)?)\s*ke(?:-|[^a-z]|$))"))) {
            double v = std::stod(m[1].str()) * 1000.0;
            if (v > 0.0 && v <= 200000.0) { out_charge = v; return true; }
        }
        if (std::regex_search(low, m, std::regex(R"((?:^|[^0-9a-z])([0-9]{3,6})\s*e(?:-|[^a-z]|$))"))) {
            double v = std::stod(m[1].str());
            if (v >= 100.0 && v <= 200000.0) { out_charge = v; return true; }
        }
        if (std::regex_search(low, m, std::regex(R"((?:^|[^0-9a-z])q[_-]?([0-9]{3,6})(?:[^0-9]|$))"))) {
            double v = std::stod(m[1].str());
            if (v >= 100.0 && v <= 200000.0) { out_charge = v; return true; }
        }
    } catch (...) {
    }
    return false;
}

// Extract chip ID like "0x24827" from filename
std::string extract_chip_id_from_filename(const std::string& filename) {
    try {
        std::smatch m;
        if (std::regex_search(filename, m, std::regex(R"(^(0x[0-9a-fA-F]{4,8})(?:_|$))"))) {
            return to_lower_str(m[1].str());
        }
    } catch (...) {
    }
    size_t cut = filename.find_first_of("_.");
    if (cut != std::string::npos && cut > 0) return filename.substr(0, cut);
    return filename;
}

bool write_itkbin_cube(const std::string& out_bin_path,
                       uint32_t n_cols,
                       uint32_t n_rows,
                       const std::vector<double>& charges,
                       const std::vector<std::vector<float>>& slices_col_major,
                       std::string& err_msg) {
    const uint32_t n_charges = static_cast<uint32_t>(charges.size());
    const uint64_t total_pixels = itk_total_pixels(n_cols, n_rows);
    if (n_cols == 0 || n_rows == 0 || n_charges == 0 || slices_col_major.size() != charges.size()) {
        err_msg = "Invalid cube dimensions while writing .itkbin cache.";
        return false;
    }

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const size_t cube_elems = static_cast<size_t>(n_charges) * static_cast<size_t>(total_pixels);
    std::vector<float> tot_zoh(cube_elems, 0.0f);
    std::vector<float> tot_raw(cube_elems, qnan);
    std::vector<float> least_charge(static_cast<size_t>(total_pixels), qnan);
    std::vector<uint8_t> dead_mask(static_cast<size_t>(total_pixels), 1u);

    for (uint32_t k = 0; k < n_charges; ++k) {
        const auto& sl = slices_col_major[k];
        if (sl.size() != static_cast<size_t>(total_pixels)) {
            err_msg = "Slice size mismatch at charge index " + std::to_string(k);
            return false;
        }
        const size_t offset = static_cast<size_t>(k) * static_cast<size_t>(total_pixels);
        std::memcpy(tot_raw.data() + offset, sl.data(), static_cast<size_t>(total_pixels) * sizeof(float));
        std::memcpy(tot_zoh.data() + offset, sl.data(), static_cast<size_t>(total_pixels) * sizeof(float));
    }

    uint32_t total_dead = 0u;
    for (size_t p = 0; p < static_cast<size_t>(total_pixels); ++p) {
        bool has_pos = false;
        float first_q = qnan;
        for (uint32_t k = 0; k < n_charges; ++k) {
            const float v = tot_raw[static_cast<size_t>(k) * static_cast<size_t>(total_pixels) + p];
            if (std::isfinite(v) && v > 0.0f) {
                has_pos = true;
                first_q = static_cast<float>(charges[k]);
                break;
            }
        }
        if (has_pos) {
            dead_mask[p] = 0u;
            least_charge[p] = first_q;
        } else {
            dead_mask[p] = 1u;
            least_charge[p] = qnan;
            ++total_dead;
        }
    }

    // Align ZOH buffer strictly with itk_core.cpp semantics (non-negative finite values; always-dead -> 0.0)
    for (size_t p = 0; p < static_cast<size_t>(total_pixels); ++p) {
        if (dead_mask[p] != 0u) {
            for (uint32_t k = 0; k < n_charges; ++k) {
                tot_zoh[static_cast<size_t>(k) * static_cast<size_t>(total_pixels) + p] = 0.0f;
            }
            continue;
        }
        float last = 0.0f;
        for (uint32_t k = 0; k < n_charges; ++k) {
            const size_t idx = static_cast<size_t>(k) * static_cast<size_t>(total_pixels) + p;
            const float rv = tot_raw[idx];
            if (std::isfinite(rv) && rv >= 0.0f) {
                last = rv;
            }
            tot_zoh[idx] = last;
        }
    }

    ITKBinHeader hdr{};
    std::memcpy(hdr.magic, ITK_BIN_MAGIC, 8);
    hdr.n_cols = n_cols;
    hdr.n_rows = n_rows;
    hdr.n_charges = n_charges;
    hdr.flags = 0u; // JSON maps store every pixel explicitly (not plateau-compressed)
    hdr.total_dead_pixels = total_dead;
    hdr.reserved = 0u;

#ifdef _WIN32
    const std::string tmp_path = out_bin_path + ".tmp." + std::to_string(static_cast<unsigned long>(GetCurrentProcessId()));
#else
    const std::string tmp_path = out_bin_path + ".tmp." + std::to_string(static_cast<long>(::getpid()));
#endif
    const fs::path tmp_fs = make_fs_path(tmp_path);
    const fs::path out_fs = make_fs_path(out_bin_path);
    std::ofstream ofs(tmp_fs, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        err_msg = "Failed to open temporary cache file for writing: " + tmp_path;
        return false;
    }
    ofs.write(reinterpret_cast<const char*>(&hdr), static_cast<std::streamsize>(sizeof(hdr)));
    ofs.write(reinterpret_cast<const char*>(charges.data()),
              static_cast<std::streamsize>(charges.size() * sizeof(double)));
    ofs.write(reinterpret_cast<const char*>(tot_zoh.data()),
              static_cast<std::streamsize>(tot_zoh.size() * sizeof(float)));
    ofs.write(reinterpret_cast<const char*>(tot_raw.data()),
              static_cast<std::streamsize>(tot_raw.size() * sizeof(float)));
    ofs.write(reinterpret_cast<const char*>(least_charge.data()),
              static_cast<std::streamsize>(least_charge.size() * sizeof(float)));
    ofs.write(reinterpret_cast<const char*>(dead_mask.data()),
              static_cast<std::streamsize>(dead_mask.size() * sizeof(uint8_t)));
    ofs.flush();
    std::error_code ec;
    if (!ofs.good()) {
        ofs.close();
        fs::remove(tmp_fs, ec);
        err_msg = "I/O write failure while writing JSON .itkbin cache: " + tmp_path;
        return false;
    }
    ofs.close();

#ifdef _WIN32
    if (MoveFileExW(utf8_to_wide_path(tmp_path).c_str(), utf8_to_wide_path(out_bin_path).c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        fs::remove(tmp_fs, ec);
        err_msg = "Failed to finalize .itkbin cache rename: " + out_bin_path;
        return false;
    }
#else
    fs::remove(out_fs, ec);
    ec.clear();
    fs::rename(tmp_fs, out_fs, ec);
    if (ec) {
        fs::remove(tmp_fs, ec);
        err_msg = "Failed to finalize .itkbin cache rename: " + out_bin_path;
        return false;
    }
#endif
    return true;
}

bool compare_run_numbers(const std::string& a, const std::string& b) {
    if (!a.empty() && !b.empty()) {
        char* ea = nullptr;
        char* eb = nullptr;
        long long va = std::strtoll(a.c_str(), &ea, 10);
        long long vb = std::strtoll(b.c_str(), &eb, 10);
        if (ea && *ea == '\0' && eb && *eb == '\0') {
            return va < vb;
        }
    }
    return a < b;
}

uint64_t fnv1a_64(const std::string& data, uint64_t seed = 14695981039346656037ULL) {
    uint64_t h = seed;
    for (unsigned char c : data) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

bool is_mean_tot_map_filename(const std::string& name) {
    const std::string low = to_lower_str(name);
    if (!ends_with_ci(low, ".json")) return false;
    return low.find("meantotmap") != std::string::npos;
}

bool is_ignorable_subdir(const std::string& name) {
    const std::string low = to_lower_str(name);
    return low == ".git" || low == ".itk_cache" || low == "first analysis" ||
           low == "plots" || low == "categorized_plots" || low == "build" ||
           low == "dist" || low == "__pycache__" || low == ".venv";
}

std::string format_charge_range_label(const std::vector<JsonScanStep>& steps) {
    if (steps.empty()) return "0 Q";
    char buf[96];
    if (steps.size() == 1) {
        std::snprintf(buf, sizeof(buf), "1 Q [%.0f e-]", steps[0].charge_e);
    } else {
        std::snprintf(buf, sizeof(buf), "%zu Q [%.0f - %.0f e-]",
                      steps.size(), steps.front().charge_e, steps.back().charge_e);
    }
    return std::string(buf);
}

} // namespace

// ============================================================================
// Public API Implementations
// ============================================================================

bool parse_yarr_histo2d_json(const std::string& path,
                             int& out_cols,
                             int& out_rows,
                             std::vector<float>& out_data_col_major,
                             std::string& out_name,
                             std::string& err_msg) {
    out_cols = 0;
    out_rows = 0;
    out_data_col_major.clear();
    out_name.clear();

    std::string content;
    if (!read_file_to_string(path, content, err_msg)) return false;

    JsonCursor cur(content);
    if (!cur.consume('{')) {
        err_msg = "JSON root must be an object '{...}': " + path;
        return false;
    }

    std::string json_type;
    bool has_data = false;
    int meta_x_bins = -1;
    int meta_y_bins = -1;

    if (!cur.consume('}')) {
        while (true) {
            std::string key;
            if (!cur.parse_string(key)) {
                err_msg = "Malformed JSON object key in: " + path;
                return false;
            }
            if (!cur.consume(':')) {
                err_msg = "Expected ':' after JSON key '" + key + "'.";
                return false;
            }

            if (key == "Type" || key == "type") {
                if (!cur.parse_string(json_type)) {
                    err_msg = "Invalid 'Type' field in JSON.";
                    return false;
                }
                if (to_lower_str(json_type) == "histo1d") {
                    err_msg = "File is a 1D histogram ('Histo1d'), not a 2D pixel map ('Histo2d'). "
                              "Please open a '0x*_MeanTotMap*.json' 2D pixel map.";
                    return false;
                }
            } else if (key == "Name" || key == "name") {
                if (cur.peek() == '"') {
                    cur.parse_string(out_name);
                } else if (!cur.skip_value()) {
                    err_msg = "Invalid 'Name' field in JSON.";
                    return false;
                }
            } else if (key == "Data" || key == "data") {
                if (!cur.parse_2d_float_matrix(out_cols, out_rows, out_data_col_major, err_msg)) {
                    return false;
                }
                has_data = true;
            } else if (key == "x" || key == "y") {
                if (cur.consume('{')) {
                    if (!cur.consume('}')) {
                        while (true) {
                            std::string sk;
                            if (!cur.parse_string(sk) || !cur.consume(':')) {
                                err_msg = "Malformed axis object in JSON.";
                                return false;
                            }
                            if (sk == "Bins" || sk == "bins") {
                                double bv = 0.0;
                                if (cur.parse_number_or_null(bv) && std::isfinite(bv)) {
                                    if (key == "x") meta_x_bins = static_cast<int>(std::llround(bv));
                                    else meta_y_bins = static_cast<int>(std::llround(bv));
                                }
                            } else {
                                if (!cur.skip_value()) {
                                    err_msg = "Malformed axis property in JSON.";
                                    return false;
                                }
                            }
                            if (cur.consume('}')) break;
                            if (!cur.consume(',')) {
                                err_msg = "Expected ',' or '}' in axis object.";
                                return false;
                            }
                        }
                    }
                } else {
                    if (!cur.skip_value()) return false;
                }
            } else {
                if (!cur.skip_value()) {
                    err_msg = "Malformed JSON value for key '" + key + "'.";
                    return false;
                }
            }

            if (cur.consume('}')) break;
            if (!cur.consume(',')) {
                err_msg = "Expected ',' or '}' in top-level JSON object.";
                return false;
            }
        }
    }

    if (!has_data) {
        err_msg = "JSON file does not contain a 2D 'Data' pixel matrix (is it a scanLog.json or chip config?). "
                  "Please open a '0x*_MeanTotMap*.json' file or a sweep folder.";
        return false;
    }
    if (meta_x_bins > 0 && meta_x_bins != out_cols) {
        err_msg = "JSON x.Bins (" + std::to_string(meta_x_bins) + ") does not match Data column count (" +
                  std::to_string(out_cols) + ").";
        return false;
    }
    if (meta_y_bins > 0 && meta_y_bins != out_rows) {
        err_msg = "JSON y.Bins (" + std::to_string(meta_y_bins) + ") does not match Data row count (" +
                  std::to_string(out_rows) + ").";
        return false;
    }
    return true;
}

bool parse_self_contained_sweep_json(const std::string& path,
                                     bool& out_is_sweep_format,
                                     int& out_cols,
                                     int& out_rows,
                                     std::vector<double>& out_charges,
                                     std::vector<std::vector<float>>& out_slices,
                                     std::string& out_label,
                                     std::string& err_msg) {
    out_is_sweep_format = false;
    out_cols = 0;
    out_rows = 0;
    out_charges.clear();
    out_slices.clear();
    out_label.clear();

    std::string content;
    if (!read_file_to_string(path, content, err_msg)) return false;

    if (content.find("\"Histo2d\"") != std::string::npos &&
        content.find("\"scans\"") == std::string::npos &&
        content.find("\"Scans\"") == std::string::npos &&
        content.find("\"Charges\"") == std::string::npos &&
        content.find("\"charges\"") == std::string::npos &&
        content.find("\"Maps\"") == std::string::npos &&
        content.find("\"maps\"") == std::string::npos) {
        return false;
    }

    JsonCursor cur(content);
    if (!cur.consume('{')) return false;

    bool has_charges_arr = false;
    bool has_maps_arr = false;
    bool has_scans_arr = false;

    struct RawStep {
        double q = 0.0;
        int cols = 0;
        int rows = 0;
        std::vector<float> flat;
    };
    std::vector<RawStep> scan_steps;
    std::vector<double> charges_arr;
    std::vector<std::vector<float>> maps_arr;
    int maps_cols = -1;
    int maps_rows = -1;

    if (!cur.consume('}')) {
        while (true) {
            std::string key;
            if (!cur.parse_string(key) || !cur.consume(':')) return false;
            std::string lkey = to_lower_str(key);

            if (lkey == "name" || lkey == "label" || lkey == "chip" || lkey == "chip_id") {
                if (cur.peek() == '"') {
                    std::string s;
                    if (cur.parse_string(s) && out_label.empty()) out_label = s;
                } else {
                    if (!cur.skip_value()) return false;
                }
            } else if (lkey == "charges") {
                if (cur.parse_1d_double_array(charges_arr) && !charges_arr.empty()) {
                    for (double qv : charges_arr) {
                        if (!std::isfinite(qv)) {
                            out_is_sweep_format = true;
                            err_msg = "Sweep JSON 'Charges' array contains non-finite/null value.";
                            return false;
                        }
                    }
                    has_charges_arr = true;
                } else {
                    return false;
                }
            } else if (lkey == "maps") {
                out_is_sweep_format = true;
                if (!cur.consume('[')) { err_msg = "Expected '[' for sweep 'maps'."; return false; }
                if (!cur.consume(']')) {
                    while (true) {
                        int c = 0, r = 0;
                        std::vector<float> sl;
                        if (!cur.parse_2d_float_matrix(c, r, sl, err_msg)) return false;
                        if (maps_cols < 0) { maps_cols = c; maps_rows = r; }
                        else if (c != maps_cols || r != maps_rows) {
                            err_msg = "Inconsistent dimensions inside sweep 'maps' array.";
                            return false;
                        }
                        maps_arr.push_back(std::move(sl));
                        if (cur.consume(']')) break;
                        if (!cur.consume(',')) { err_msg = "Expected ',' in sweep 'maps'."; return false; }
                    }
                }
                has_maps_arr = !maps_arr.empty();
            } else if (lkey == "scans") {
                out_is_sweep_format = true;
                if (!cur.consume('[')) { err_msg = "Expected '[' for 'scans'."; return false; }
                if (!cur.consume(']')) {
                    while (true) {
                        if (!cur.consume('{')) { err_msg = "Expected '{' in 'scans' item."; return false; }
                        RawStep st{};
                        bool got_q = false, got_d = false;
                        if (!cur.consume('}')) {
                            while (true) {
                                std::string sk;
                                if (!cur.parse_string(sk) || !cur.consume(':')) {
                                    err_msg = "Malformed key in 'scans' entry.";
                                    return false;
                                }
                                std::string lsk = to_lower_str(sk);
                                if (lsk == "charge" || lsk == "targetcharge" || lsk == "q") {
                                    if (!cur.parse_number_or_null(st.q) || !std::isfinite(st.q)) {
                                        err_msg = "Invalid charge in 'scans' entry.";
                                        return false;
                                    }
                                    got_q = true;
                                } else if (lsk == "data" || lsk == "map") {
                                    if (!cur.parse_2d_float_matrix(st.cols, st.rows, st.flat, err_msg)) {
                                        return false;
                                    }
                                    got_d = true;
                                } else {
                                    if (!cur.skip_value()) { err_msg = "Malformed field in 'scans'."; return false; }
                                }
                                if (cur.consume('}')) break;
                                if (!cur.consume(',')) { err_msg = "Expected ',' in 'scans' entry."; return false; }
                            }
                        }
                        if (!got_q || !got_d) {
                            err_msg = "Each 'scans' entry must contain 'charge' and 2D 'Data'.";
                            return false;
                        }
                        scan_steps.push_back(std::move(st));
                        if (cur.consume(']')) break;
                        if (!cur.consume(',')) { err_msg = "Expected ',' in 'scans' list."; return false; }
                    }
                }
                has_scans_arr = !scan_steps.empty();
            } else {
                if (!cur.skip_value()) return false;
            }

            if (cur.consume('}')) break;
            if (!cur.consume(',')) return false;
        }
    }

    if (has_scans_arr) {
        std::sort(scan_steps.begin(), scan_steps.end(),
                  [](const RawStep& a, const RawStep& b) { return a.q < b.q; });
        out_cols = scan_steps[0].cols;
        out_rows = scan_steps[0].rows;
        for (const auto& st : scan_steps) {
            if (st.cols != out_cols || st.rows != out_rows) {
                err_msg = "Dimension mismatch across entries in sweep JSON 'scans'.";
                return false;
            }
            out_charges.push_back(st.q);
            out_slices.push_back(st.flat);
        }
        return true;
    }

    if (has_charges_arr && has_maps_arr) {
        if (charges_arr.size() != maps_arr.size()) {
            err_msg = "Sweep JSON 'Charges' length (" + std::to_string(charges_arr.size()) +
                      ") does not match 'Maps' length (" + std::to_string(maps_arr.size()) + ").";
            return false;
        }
        std::vector<size_t> ord(charges_arr.size());
        for (size_t i = 0; i < ord.size(); ++i) ord[i] = i;
        std::sort(ord.begin(), ord.end(), [&](size_t a, size_t b) { return charges_arr[a] < charges_arr[b]; });
        out_cols = maps_cols;
        out_rows = maps_rows;
        for (size_t idx : ord) {
            out_charges.push_back(charges_arr[idx]);
            out_slices.push_back(std::move(maps_arr[idx]));
        }
        return true;
    }

    return false;
}

void detect_charge_and_meta_for_json(const std::string& json_path,
                                     double& out_charge,
                                     bool& out_charge_known,
                                     std::string& out_module_sn,
                                     std::string& out_chip_id,
                                     std::string& out_ring,
                                     std::string& out_run_num,
                                     std::string& out_timestamp) {
    out_charge = 6000.0;
    out_charge_known = false;
    out_module_sn.clear();
    out_ring.clear();
    out_run_num.clear();
    out_timestamp.clear();

    const fs::path jp = make_fs_path(json_path);
    const std::string fname = fs_path_to_utf8(jp.filename());
    out_chip_id = extract_chip_id_from_filename(fname);
    const fs::path scan_dir = jp.parent_path();

    // 1. Check sibling scanLog.json (authoritative YARR metadata)
    const fs::path scanlog_path = scan_dir / "scanLog.json";
    std::error_code ec;
    if (fs::exists(scanlog_path, ec) && fs::is_regular_file(scanlog_path, ec)) {
        std::string sl_text, sl_err;
        if (read_file_to_string(fs_path_to_utf8(scanlog_path), sl_text, sl_err)) {
            double tq = -1.0;
            if (extract_json_number_by_key(sl_text, "targetCharge", tq) && tq > 0.0) {
                out_charge = tq;
                out_charge_known = true;
            }
            double rn = -1.0;
            if (extract_json_number_by_key(sl_text, "runNumber", rn) && rn >= 0.0) {
                out_run_num = std::to_string(static_cast<long long>(std::llround(rn)));
            }
            extract_json_string_by_key(sl_text, "timestamp", out_timestamp);

            std::string read_path;
            if (extract_json_string_by_key(sl_text, "_read_path", read_path) && !read_path.empty()) {
                std::string rp_base = fs_path_to_utf8(make_fs_path(read_path).filename());
                try {
                    std::smatch m;
                    if (std::regex_search(rp_base, m, std::regex(R"((20UPIM\d+)_(R0(?:\.5)?))"))) {
                        out_module_sn = m[1].str();
                        out_ring = m[2].str();
                    } else if (std::regex_search(rp_base, m, std::regex(R"((20UPIM\d+))"))) {
                        out_module_sn = m[1].str();
                    }
                } catch (...) {
                }
            }
        }
    }

    // Check parent directory name for 20UPIM... if still missing
    if (out_module_sn.empty() && scan_dir.has_parent_path()) {
        std::string p_name = fs_path_to_utf8(scan_dir.parent_path().filename());
        if (p_name.rfind("20UPIM", 0) == 0) out_module_sn = p_name;
    }

    // 2. Fallback: check sibling chip config (.json.after) to compute Q from InjCap & VcalPar
    if (!out_charge_known && !out_chip_id.empty()) {
        for (const auto& entry : fs::directory_iterator(scan_dir, ec)) {
            if (ec) { ec.clear(); continue; }
            if (!entry.is_regular_file(ec)) continue;
            std::string en = fs_path_to_utf8(entry.path().filename());
            if (to_lower_str(en).rfind(to_lower_str(out_chip_id) + "_", 0) == 0 &&
                ends_with_ci(en, ".json.after")) {
                if (out_ring.empty()) {
                    if (en.find("R0.5") != std::string::npos) out_ring = "R0.5";
                    else if (en.find("R0") != std::string::npos) out_ring = "R0";
                }
                std::string cfg_text, cfg_err;
                if (read_file_to_string(fs_path_to_utf8(entry.path()), cfg_text, cfg_err)) {
                    double inj_cap = 0.0, vcal_hi = 0.0, vcal_med = 0.0;
                    std::vector<double> vcal_par;
                    if (extract_json_number_by_key(cfg_text, "InjCap", inj_cap) &&
                        extract_json_number_by_key(cfg_text, "InjVcalHigh", vcal_hi) &&
                        extract_json_number_by_key(cfg_text, "InjVcalMed", vcal_med) &&
                        extract_json_array_by_key(cfg_text, "VcalPar", vcal_par) &&
                        vcal_par.size() >= 2 && inj_cap > 0.0 && vcal_hi > vcal_med) {
                        const double dv_mv = (vcal_hi - vcal_med) * vcal_par[1];
                        const double q_e = (inj_cap * 1e-15 * dv_mv * 1e-3) / 1.602176634e-19;
                        if (q_e > 50.0 && q_e < 200000.0) {
                            out_charge = std::round(q_e);
                            out_charge_known = true;
                        }
                    }
                }
                break;
            }
        }
    }

    // 3. Fallback: try parsing charge directly from filename (e.g. "chip_6000e.json")
    if (!out_charge_known) {
        double fn_q = 0.0;
        if (try_parse_charge_from_filename(fname, fn_q) ||
            try_parse_charge_from_filename(fs_path_to_utf8(scan_dir.filename()), fn_q)) {
            out_charge = fn_q;
            out_charge_known = true;
        }
    }
}

std::vector<JsonDatasetCandidate> scan_directory_for_json_datasets(const std::string& dir_path) {
    std::vector<JsonDatasetCandidate> results;
    std::error_code ec;
    const fs::path root = make_fs_path(dir_path);
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) return results;

    std::vector<fs::path> mean_tot_files;
    std::vector<fs::path> generic_json_files;

    auto walk = [&](auto&& self, const fs::path& cur_dir, int depth) -> void {
        if (depth > 3) return;
        std::error_code dir_ec;
        for (const auto& entry : fs::directory_iterator(cur_dir, dir_ec)) {
            if (dir_ec) { dir_ec.clear(); continue; }
            std::error_code entry_ec;
            const std::string name = fs_path_to_utf8(entry.path().filename());
            if (entry.is_directory(entry_ec)) {
                if (!is_ignorable_subdir(name)) {
                    self(self, entry.path(), depth + 1);
                }
            } else if (entry.is_regular_file(entry_ec) && ends_with_ci(name, ".json")) {
                if (is_mean_tot_map_filename(name)) {
                    mean_tot_files.push_back(entry.path());
                } else if (depth == 0) {
                    const std::string low = to_lower_str(name);
                    if (low != "scanlog.json" && low != "std_totscan.json" &&
                        low.find("dist") == std::string::npos &&
                        low.find("loopplot") == std::string::npos &&
                        low.find("tagmap") == std::string::npos &&
                        low.find("sigmatot") == std::string::npos) {
                        generic_json_files.push_back(entry.path());
                    }
                }
            }
        }
    };
    walk(walk, root, 0);

    const auto& chosen_files = !mean_tot_files.empty() ? mean_tot_files : generic_json_files;
    if (chosen_files.empty()) return results;

    std::map<std::string, JsonDatasetCandidate> groups;
    for (const auto& fp : chosen_files) {
        const std::string fp_utf8 = fs_path_to_utf8(fp);
        double q = 6000.0;
        bool q_known = false;
        std::string mod_sn, chip_id, ring, run_num, ts;
        detect_charge_and_meta_for_json(fp_utf8, q, q_known, mod_sn, chip_id, ring, run_num, ts);

        std::string group_scope = !mod_sn.empty()
            ? mod_sn
            : fs_path_to_utf8(fp.parent_path().parent_path().filename());
        std::string key = group_scope + "|" + chip_id;

        auto& cand = groups[key];
        if (cand.id.empty()) {
            cand.id = key;
            cand.module_sn = mod_sn;
            cand.chip_id = chip_id;
            cand.ring_type = ring;
        } else if (cand.ring_type.empty() && !ring.empty()) {
            cand.ring_type = ring;
        }

        JsonScanStep step{};
        step.charge_e = q;
        step.charge_known = q_known;
        fs::path canon = fs::weakly_canonical(fp, ec);
        step.json_path = (!ec && !canon.empty()) ? fs_path_to_utf8(canon) : fp_utf8;
        step.scan_dir = fs_path_to_utf8(fp.parent_path());
        step.run_number = run_num;
        step.timestamp = ts;
        cand.steps.push_back(std::move(step));
    }

    for (auto& kv : groups) {
        auto& cand = kv.second;
        std::sort(cand.steps.begin(), cand.steps.end(),
                  [](const JsonScanStep& a, const JsonScanStep& b) {
                      if (std::fabs(a.charge_e - b.charge_e) > 1e-3) return a.charge_e < b.charge_e;
                      return compare_run_numbers(a.run_number, b.run_number);
                  });
        std::vector<JsonScanStep> dedup;
        for (const auto& st : cand.steps) {
            if (!dedup.empty() && std::fabs(dedup.back().charge_e - st.charge_e) <= 1e-3) {
                dedup.back() = st;
            } else {
                dedup.push_back(st);
            }
        }
        cand.steps = std::move(dedup);

        std::ostringstream lbl;
        if (!cand.module_sn.empty()) {
            lbl << cand.module_sn;
            if (!cand.ring_type.empty()) lbl << " (" << cand.ring_type << ")";
            lbl << " ";
        }
        lbl << cand.chip_id << "  -  " << format_charge_range_label(cand.steps);
        cand.display_label = lbl.str();
        results.push_back(std::move(cand));
    }

    std::sort(results.begin(), results.end(),
              [](const JsonDatasetCandidate& a, const JsonDatasetCandidate& b) {
                  if (a.is_sweep() != b.is_sweep()) return a.is_sweep() > b.is_sweep();
                  if (a.steps.size() != b.steps.size()) return a.steps.size() > b.steps.size();
                  if (a.ring_type != b.ring_type) return a.ring_type < b.ring_type;
                  if (a.module_sn != b.module_sn) return a.module_sn < b.module_sn;
                  return a.chip_id < b.chip_id;
              });

    return results;
}

bool detect_sibling_sweep_for_json(const std::string& single_json_path,
                                   JsonDatasetCandidate& out_sweep) {
    out_sweep = JsonDatasetCandidate{};
    std::error_code ec;
    const fs::path jp = make_fs_path(single_json_path);
    if (!fs::exists(jp, ec)) return false;

    double q0 = 6000.0;
    bool q0_known = false;
    std::string mod_sn, chip_id, ring, run_num, ts;
    detect_charge_and_meta_for_json(single_json_path, q0, q0_known, mod_sn, chip_id, ring, run_num, ts);
    if (chip_id.empty()) return false;

    const fs::path scan_dir = jp.parent_path();
    const fs::path parent_dir = scan_dir.parent_path();
    if (parent_dir.empty() || !fs::exists(parent_dir, ec) || !fs::is_directory(parent_dir, ec)) {
        return false;
    }

    std::vector<JsonScanStep> matched;
    const std::string chip_low = to_lower_str(chip_id);

    std::error_code outer_ec;
    for (const auto& entry : fs::directory_iterator(parent_dir, outer_ec)) {
        if (outer_ec) { outer_ec.clear(); continue; }
        std::error_code sub_ec;
        if (!entry.is_directory(sub_ec)) continue;
        const std::string sub_name = fs_path_to_utf8(entry.path().filename());
        if (is_ignorable_subdir(sub_name)) continue;

        std::error_code inner_ec;
        for (const auto& fentry : fs::directory_iterator(entry.path(), inner_ec)) {
            if (inner_ec) { inner_ec.clear(); continue; }
            std::error_code f_ec;
            if (!fentry.is_regular_file(f_ec)) continue;
            const std::string fn = fs_path_to_utf8(fentry.path().filename());
            if (!is_mean_tot_map_filename(fn)) continue;
            if (to_lower_str(extract_chip_id_from_filename(fn)) != chip_low) continue;

            const std::string fp_utf8 = fs_path_to_utf8(fentry.path());
            double q = 6000.0;
            bool qk = false;
            std::string msn, cid, rg, rn, t;
            detect_charge_and_meta_for_json(fp_utf8, q, qk, msn, cid, rg, rn, t);
            if (!mod_sn.empty() && !msn.empty() && msn != mod_sn) continue;

            JsonScanStep st{};
            st.charge_e = q;
            st.charge_known = qk;
            fs::path canon = fs::weakly_canonical(fentry.path(), ec);
            st.json_path = (!ec && !canon.empty()) ? fs_path_to_utf8(canon) : fp_utf8;
            st.scan_dir = fs_path_to_utf8(entry.path());
            st.run_number = rn;
            st.timestamp = t;
            matched.push_back(std::move(st));
        }
    }

    if (matched.size() <= 1) return false;

    std::sort(matched.begin(), matched.end(),
              [](const JsonScanStep& a, const JsonScanStep& b) {
                  if (std::fabs(a.charge_e - b.charge_e) > 1e-3) return a.charge_e < b.charge_e;
                  return compare_run_numbers(a.run_number, b.run_number);
              });
    std::vector<JsonScanStep> dedup;
    for (const auto& st : matched) {
        if (!dedup.empty() && std::fabs(dedup.back().charge_e - st.charge_e) <= 1e-3) {
            dedup.back() = st;
        } else {
            dedup.push_back(st);
        }
    }
    if (dedup.size() <= 1) return false;

    out_sweep.id = (mod_sn.empty() ? fs_path_to_utf8(parent_dir.filename()) : mod_sn) + "|" + chip_id;
    out_sweep.module_sn = mod_sn;
    out_sweep.chip_id = chip_id;
    out_sweep.ring_type = ring;
    out_sweep.steps = std::move(dedup);

    std::ostringstream lbl;
    if (!mod_sn.empty()) {
        lbl << mod_sn;
        if (!ring.empty()) lbl << " (" << ring << ")";
        lbl << " ";
    }
    lbl << chip_id << "  -  " << format_charge_range_label(out_sweep.steps);
    out_sweep.display_label = lbl.str();
    return true;
}

bool extract_json_single_to_itkbin(const std::string& json_path,
                                   const std::string& out_bin_path,
                                   JsonExtractionMeta& out_meta,
                                   std::string& err_msg) {
    out_meta = JsonExtractionMeta{};

    bool is_sweep_fmt = false;
    int s_cols = 0, s_rows = 0;
    std::vector<double> s_charges;
    std::vector<std::vector<float>> s_slices;
    std::string s_label;
    std::string sweep_err;
    if (parse_self_contained_sweep_json(json_path, is_sweep_fmt, s_cols, s_rows,
                                        s_charges, s_slices, s_label, sweep_err)) {
        if (!write_itkbin_cube(out_bin_path, static_cast<uint32_t>(s_cols), static_cast<uint32_t>(s_rows),
                               s_charges, s_slices, err_msg)) {
            return false;
        }
        out_meta.display_name = !s_label.empty()
            ? s_label
            : fs_path_to_utf8(make_fs_path(json_path).filename());
        out_meta.engine_label = "native_cpp_json_sweep_file";
        out_meta.is_sweep = (s_charges.size() > 1);
        out_meta.source_files.assign(s_charges.size(), json_path);
        return true;
    } else if (is_sweep_fmt) {
        err_msg = sweep_err;
        return false;
    }

    int cols = 0, rows = 0;
    std::vector<float> flat;
    std::string hist_name;
    if (!parse_yarr_histo2d_json(json_path, cols, rows, flat, hist_name, err_msg)) {
        return false;
    }

    double charge_e = 6000.0;
    bool charge_known = false;
    std::string mod_sn, chip_id, ring, run_num, ts;
    detect_charge_and_meta_for_json(json_path, charge_e, charge_known, mod_sn, chip_id, ring, run_num, ts);

    std::vector<double> charges = {charge_e};
    std::vector<std::vector<float>> slices;
    slices.push_back(std::move(flat));

    if (!write_itkbin_cube(out_bin_path, static_cast<uint32_t>(cols), static_cast<uint32_t>(rows),
                           charges, slices, err_msg)) {
        return false;
    }

    std::ostringstream dname;
    if (!mod_sn.empty()) {
        dname << mod_sn;
        if (!ring.empty()) dname << "_" << ring;
        dname << "_";
    }
    dname << fs_path_to_utf8(make_fs_path(json_path).filename());

    out_meta.display_name = dname.str();
    out_meta.engine_label = charge_known ? "native_cpp_json_1q" : "native_cpp_json_1q_default6k";
    out_meta.module_sn = mod_sn;
    out_meta.chip_id = chip_id;
    out_meta.ring_type = ring;
    out_meta.is_sweep = false;
    out_meta.source_files = {json_path};
    return true;
}

bool extract_json_sweep_to_itkbin(const std::vector<JsonScanStep>& steps_in,
                                  const std::string& out_bin_path,
                                  const std::string& module_sn,
                                  const std::string& chip_id,
                                  const std::string& ring_type,
                                  JsonExtractionMeta& out_meta,
                                  std::string& err_msg) {
    out_meta = JsonExtractionMeta{};
    if (steps_in.empty()) {
        err_msg = "No JSON scan steps provided for sweep.";
        return false;
    }

    std::vector<JsonScanStep> steps = steps_in;
    std::sort(steps.begin(), steps.end(),
              [](const JsonScanStep& a, const JsonScanStep& b) {
                  return a.charge_e < b.charge_e;
              });

    const size_t n = steps.size();
    std::vector<int> cols_v(n, 0);
    std::vector<int> rows_v(n, 0);
    std::vector<std::vector<float>> slices(n);
    std::vector<std::string> errors(n);
    std::vector<uint8_t> ok_flags(n, 0u);

    ThreadPool::instance().parallel_for(0, n, [&](size_t i) {
        std::string hname;
        ok_flags[i] = parse_yarr_histo2d_json(
            steps[i].json_path, cols_v[i], rows_v[i], slices[i], hname, errors[i]) ? 1u : 0u;
    });

    for (size_t i = 0; i < n; ++i) {
        if (!ok_flags[i]) {
            err_msg = "Failed to parse sweep JSON #" + std::to_string(i + 1) + " (" +
                      steps[i].json_path + "): " + errors[i];
            return false;
        }
    }

    const int ref_cols = cols_v[0];
    const int ref_rows = rows_v[0];
    for (size_t i = 1; i < n; ++i) {
        if (cols_v[i] != ref_cols || rows_v[i] != ref_rows) {
            err_msg = "Matrix dimension mismatch in JSON sweep: step 0 is " +
                      std::to_string(ref_cols) + "x" + std::to_string(ref_rows) +
                      ", step " + std::to_string(i) + " is " +
                      std::to_string(cols_v[i]) + "x" + std::to_string(rows_v[i]) + ".";
            return false;
        }
    }

    std::vector<double> charges(n);
    std::vector<std::string> src_files(n);
    for (size_t i = 0; i < n; ++i) {
        charges[i] = steps[i].charge_e;
        src_files[i] = steps[i].json_path;
    }

    if (!write_itkbin_cube(out_bin_path, static_cast<uint32_t>(ref_cols), static_cast<uint32_t>(ref_rows),
                           charges, slices, err_msg)) {
        return false;
    }

    std::ostringstream dname;
    if (!module_sn.empty()) {
        dname << module_sn;
        if (!ring_type.empty()) dname << "_" << ring_type;
        dname << "_";
    }
    if (!chip_id.empty()) {
        dname << chip_id;
    } else {
        dname << "json_sweep";
    }
    dname << "_sweep_" << n << "Q.json";

    out_meta.display_name = dname.str();
    out_meta.engine_label = (n > 1) ? "native_cpp_json_sweep" : "native_cpp_json_1q";
    out_meta.module_sn = module_sn;
    out_meta.chip_id = chip_id;
    out_meta.ring_type = ring_type;
    out_meta.is_sweep = (n > 1);
    out_meta.source_files = std::move(src_files);
    return true;
}

std::string build_json_sweep_cache_stem(const std::string& label,
                                        const std::vector<std::string>& json_paths) {
    uint64_t h = fnv1a_64(label);
    const std::string sep(1, '\x1f');
    for (const auto& p : json_paths) {
        std::error_code ec;
        h = fnv1a_64(sep, h);
        h = fnv1a_64(p, h);
        const fs::path fp = make_fs_path(p);
        auto sz = fs::file_size(fp, ec);
        if (!ec) { h = fnv1a_64(sep, h); h = fnv1a_64(std::to_string(sz), h); }
        ec.clear();
        auto ft = fs::last_write_time(fp, ec);
        if (!ec) { h = fnv1a_64(sep, h); h = fnv1a_64(std::to_string(ft.time_since_epoch().count()), h); }
        // Include sibling scanLog.json metadata so edits to targetCharge invalidate cache
        ec.clear();
        const fs::path sl = fp.parent_path() / "scanLog.json";
        if (fs::exists(sl, ec) && !ec) {
            auto sl_sz = fs::file_size(sl, ec);
            if (!ec) { h = fnv1a_64(sep + "sl:", h); h = fnv1a_64(std::to_string(sl_sz), h); }
            ec.clear();
            auto sl_ft = fs::last_write_time(sl, ec);
            if (!ec) { h = fnv1a_64(sep, h); h = fnv1a_64(std::to_string(sl_ft.time_since_epoch().count()), h); }
        }
    }
    std::string safe;
    for (char c : label) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') safe.push_back(c);
        else safe.push_back('_');
    }
    if (safe.size() > 48) safe.resize(48);
    char hexbuf[24];
    std::snprintf(hexbuf, sizeof(hexbuf), "_%016llx", static_cast<unsigned long long>(h));
    return "json_" + safe + hexbuf;
}

} // namespace itk
