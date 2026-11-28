#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "itk_native_root.hpp"
#include "itk_bin_format.h"
#include "miniz.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <limits>
#include <map>
#include <new>
#include <sstream>
#include <string>
#include <vector>

namespace itk {

namespace {

constexpr double kChargeMergeTol = 1e-3;
constexpr uint32_t kByteCountMask = 0x40000000u;

inline uint16_t read_be16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

inline int16_t read_be_i16(const uint8_t* p) {
    return static_cast<int16_t>(read_be16(p));
}

inline uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}

inline int32_t read_be_i32(const uint8_t* p) {
    return static_cast<int32_t>(read_be32(p));
}

inline uint64_t read_be64(const uint8_t* p) {
    return (static_cast<uint64_t>(read_be32(p)) << 32) |
           static_cast<uint64_t>(read_be32(p + 4));
}

inline int64_t read_be_i64(const uint8_t* p) {
    return static_cast<int64_t>(read_be64(p));
}

inline double read_be_f64(const uint8_t* p) {
    uint64_t u = read_be64(p);
    double d = 0.0;
    std::memcpy(&d, &u, sizeof(double));
    return d;
}

inline float read_be_f32(const uint8_t* p) {
    uint32_t u = read_be32(p);
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof(float));
    return f;
}

inline std::string to_lower_str(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool read_root_tstring(const uint8_t* buf, size_t limit, size_t& cursor, std::string& out) {
    if (cursor >= limit) return false;
    uint32_t len = buf[cursor++];
    if (len == 255u) {
        if (cursor + 4 > limit) return false;
        len = read_be32(buf + cursor);
        cursor += 4;
    }
    if (cursor + len > limit) return false;
    out.assign(reinterpret_cast<const char*>(buf + cursor), len);
    cursor += len;
    return true;
}

struct BasketDesc {
    size_t file_offset = 0;
    uint32_t nbytes = 0;
    uint32_t keylen = 0;
    uint32_t objlen = 0;
    uint32_t nevbuf = 0;
    uint32_t last = 0;
};

constexpr size_t kMaxDecompressedBasketBytes = 256u * 1024u * 1024u;
constexpr size_t kMaxTotalBranchEntries = 4000000u;

bool decompress_root_payload(const uint8_t* src,
                             size_t src_len,
                             size_t expected_objlen,
                             std::vector<uint8_t>& out,
                             std::string& err_msg) {
    out.clear();
    if (expected_objlen > kMaxDecompressedBasketBytes) {
        err_msg = "Corrupt ROOT TBasket: decompressed size exceeds safety limit (256 MiB).";
        return false;
    }
    if (src_len == expected_objlen) {
        out.assign(src, src + src_len);
        return true;
    }

    out.resize(expected_objlen);
    size_t in_pos = 0;
    size_t out_pos = 0;

    while (in_pos < src_len && out_pos < expected_objlen) {
        if (in_pos + 9 > src_len) {
            err_msg = "Truncated ROOT compression chunk header inside TBasket.";
            return false;
        }
        const uint8_t* hdr = src + in_pos;
        const char a0 = static_cast<char>(hdr[0]);
        const char a1 = static_cast<char>(hdr[1]);
        const uint32_t chunk_src = static_cast<uint32_t>(hdr[3]) |
                                   (static_cast<uint32_t>(hdr[4]) << 8) |
                                   (static_cast<uint32_t>(hdr[5]) << 16);
        const uint32_t chunk_dst = static_cast<uint32_t>(hdr[6]) |
                                   (static_cast<uint32_t>(hdr[7]) << 8) |
                                   (static_cast<uint32_t>(hdr[8]) << 16);
        in_pos += 9;

        if (in_pos + chunk_src > src_len) {
            err_msg = "Corrupt ROOT compressed chunk size exceeds TBasket payload.";
            return false;
        }
        if (chunk_dst > kMaxDecompressedBasketBytes || out_pos + chunk_dst > kMaxDecompressedBasketBytes) {
            err_msg = "Corrupt ROOT TBasket: expanded chunk exceeds safety limit (256 MiB).";
            return false;
        }
        if (out_pos + chunk_dst > expected_objlen) {
            out.resize(out_pos + chunk_dst);
        }

        if ((a0 == 'Z' && a1 == 'L') || (a0 == 'C' && a1 == 'S')) {
            mz_ulong dest_len = static_cast<mz_ulong>(chunk_dst);
            int mz_rc = mz_uncompress(out.data() + out_pos, &dest_len,
                                      src + in_pos, static_cast<mz_ulong>(chunk_src));
            if (mz_rc != MZ_OK || dest_len != chunk_dst) {
                std::ostringstream oss;
                oss << "ZLIB decompression failed inside TBasket (miniz rc=" << mz_rc
                    << ", got=" << dest_len << ", expected=" << chunk_dst << ").";
                err_msg = oss.str();
                return false;
            }
        } else {
            std::ostringstream oss;
            oss << "Unsupported ROOT compression codec '" << a0 << a1
                << "' in built-in reader (ZLIB and uncompressed are built-in; install CERN ROOT for LZ4/ZSTD/LZMA).";
            err_msg = oss.str();
            return false;
        }

        in_pos += chunk_src;
        out_pos += chunk_dst;
    }

    out.resize(out_pos);
    return true;
}

bool decode_vector_branch_baskets(const uint8_t* file_data,
                                  size_t file_size,
                                  const std::vector<BasketDesc>& baskets,
                                  std::vector<uint32_t>& out_offsets,
                                  std::vector<double>& out_values,
                                  std::string& err_msg) {
    out_offsets.clear();
    out_values.clear();

    size_t total_entries = 0;
    for (const auto& b : baskets) {
        if (b.nevbuf > kMaxTotalBranchEntries || total_entries + b.nevbuf > kMaxTotalBranchEntries) {
            err_msg = "Corrupt ROOT TBasket: branch entry count exceeds safety limit.";
            return false;
        }
        total_entries += b.nevbuf;
    }
    out_offsets.reserve(total_entries + 1);
    out_offsets.push_back(0u);
    out_values.reserve((std::min)(total_entries * 51u, static_cast<size_t>(16u * 1024u * 1024u)));

    std::vector<uint8_t> raw;
    for (size_t bi = 0; bi < baskets.size(); ++bi) {
        const BasketDesc& b = baskets[bi];
        if (b.file_offset + b.nbytes > file_size || b.keylen > b.nbytes) {
            err_msg = "TBasket byte range out of file bounds.";
            return false;
        }

        const uint8_t* payload = file_data + b.file_offset + b.keylen;
        const size_t payload_len = static_cast<size_t>(b.nbytes - b.keylen);
        if (!decompress_root_payload(payload, payload_len, b.objlen, raw, err_msg)) {
            return false;
        }

        const size_t data_end = (b.last >= b.keylen)
            ? (std::min)(raw.size(), static_cast<size_t>(b.last - b.keylen))
            : raw.size();

        // Check for ROOT entry offset table stored right after `data_end`
        bool has_offset_table = false;
        std::vector<uint32_t> entry_starts;
        if (data_end + 4 <= raw.size()) {
            const uint32_t n_offs = read_be32(raw.data() + data_end);
            if (n_offs >= b.nevbuf && data_end + 4 + static_cast<size_t>(b.nevbuf) * 4 <= raw.size()) {
                entry_starts.resize(b.nevbuf);
                bool valid_offs = true;
                for (uint32_t i = 0; i < b.nevbuf; ++i) {
                    const uint32_t raw_off = read_be32(raw.data() + data_end + 4 + static_cast<size_t>(i) * 4);
                    if (raw_off < b.keylen || static_cast<size_t>(raw_off - b.keylen) >= data_end) {
                        valid_offs = false;
                        break;
                    }
                    entry_starts[i] = raw_off - b.keylen;
                }
                has_offset_table = valid_offs;
            }
        }

        size_t cur = 0;
        for (uint32_t e = 0; e < b.nevbuf; ++e) {
            if (has_offset_table) {
                cur = entry_starts[e];
            }
            if (cur + 6 > data_end) {
                err_msg = "Unexpected end of TBasket while decoding std::vector entry.";
                return false;
            }

            uint32_t bc_word = read_be32(raw.data() + cur);
            uint32_t payload_bytes = 0;
            bool has_bc = false;
            if ((bc_word & kByteCountMask) != 0u) {
                has_bc = true;
                payload_bytes = bc_word & ~kByteCountMask;
                cur += 4;
                if (cur + 6 > data_end) {
                    err_msg = "Truncated std::vector header after byte count.";
                    return false;
                }
                cur += 2; // 2-byte std::vector streamer version (e.g. 9 or 10)
            } else {
                // Rare unversioned/headerless fallback
                cur += 2;
            }

            const uint32_t count = read_be32(raw.data() + cur);
            cur += 4;

            // Detect double (8 bytes) vs float (4 bytes)
            bool is_float32 = false;
            if (has_bc && count > 0) {
                if (payload_bytes == 6u + count * 4u) {
                    is_float32 = true;
                } else if (payload_bytes != 6u + count * 8u) {
                    // Some ROOT versions add extra padding; check remaining room
                    if (cur + static_cast<size_t>(count) * 8 > data_end &&
                        cur + static_cast<size_t>(count) * 4 <= data_end) {
                        is_float32 = true;
                    }
                }
            }

            const size_t elem_size = is_float32 ? 4u : 8u;
            if (cur + static_cast<size_t>(count) * elem_size > data_end) {
                err_msg = "std::vector element count exceeds TBasket data bounds.";
                return false;
            }

            if (is_float32) {
                for (uint32_t k = 0; k < count; ++k) {
                    out_values.push_back(static_cast<double>(read_be_f32(raw.data() + cur)));
                    cur += 4;
                }
            } else {
                for (uint32_t k = 0; k < count; ++k) {
                    out_values.push_back(read_be_f64(raw.data() + cur));
                    cur += 8;
                }
            }
            out_offsets.push_back(static_cast<uint32_t>(out_values.size()));
        }
    }

    return true;
}

bool decode_int32_branch_baskets(const uint8_t* file_data,
                                 size_t file_size,
                                 const std::vector<BasketDesc>& baskets,
                                 std::vector<int32_t>& out_ids,
                                 std::string& err_msg) {
    out_ids.clear();
    size_t total_entries = 0;
    for (const auto& b : baskets) {
        if (b.nevbuf > kMaxTotalBranchEntries || total_entries + b.nevbuf > kMaxTotalBranchEntries) {
            err_msg = "Corrupt ROOT pixID TBasket: entry count exceeds safety limit.";
            return false;
        }
        total_entries += b.nevbuf;
    }
    out_ids.reserve(total_entries);

    std::vector<uint8_t> raw;
    for (size_t bi = 0; bi < baskets.size(); ++bi) {
        const BasketDesc& b = baskets[bi];
        if (b.file_offset + b.nbytes > file_size || b.keylen > b.nbytes) {
            err_msg = "pixID TBasket byte range out of file bounds.";
            return false;
        }
        const uint8_t* payload = file_data + b.file_offset + b.keylen;
        const size_t payload_len = static_cast<size_t>(b.nbytes - b.keylen);
        if (!decompress_root_payload(payload, payload_len, b.objlen, raw, err_msg)) {
            return false;
        }
        if (static_cast<size_t>(b.nevbuf) * 4 > raw.size()) {
            err_msg = "pixID TBasket buffer smaller than fNevBuf * 4.";
            return false;
        }
        for (uint32_t i = 0; i < b.nevbuf; ++i) {
            out_ids.push_back(read_be_i32(raw.data() + static_cast<size_t>(i) * 4));
        }
    }
    return true;
}

inline int64_t quantize_charge_key(double q) {
    return static_cast<int64_t>(std::llround(q * 1000.0));
}

int lookup_charge_idx(const std::vector<double>& unique_charges, double q) {
    auto it = std::lower_bound(unique_charges.begin(), unique_charges.end(), q - kChargeMergeTol);
    if (it != unique_charges.end() && std::fabs(*it - q) <= kChargeMergeTol) {
        return static_cast<int>(it - unique_charges.begin());
    }
    if (it != unique_charges.begin()) {
        --it;
        if (std::fabs(*it - q) <= kChargeMergeTol) {
            return static_cast<int>(it - unique_charges.begin());
        }
    }
    return -1;
}

bool atomic_rename_file(const std::string& tmp_path, const std::string& dst_path) {
#ifdef _WIN32
    return MoveFileExA(tmp_path.c_str(), dst_path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return std::rename(tmp_path.c_str(), dst_path.c_str()) == 0;
#endif
}

} // namespace

bool extract_root_builtin(const std::string& root_path,
                          const std::string& out_bin_path,
                          std::string& err_msg) {
    err_msg.clear();
    try {

    std::ifstream ifs(root_path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        err_msg = "Cannot open ROOT file for reading: " + root_path;
        return false;
    }
    const std::streamoff fsize_off = ifs.tellg();
    if (fsize_off < 100) {
        err_msg = "File is too small to be a valid CERN ROOT file: " + root_path;
        return false;
    }
    const size_t file_size = static_cast<size_t>(fsize_off);
    std::vector<uint8_t> file_data(file_size);
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(file_data.data()), static_cast<std::streamsize>(file_size))) {
        err_msg = "Failed to read ROOT file bytes: " + root_path;
        return false;
    }
    ifs.close();

    if (std::memcmp(file_data.data(), "root", 4) != 0) {
        err_msg = "Invalid ROOT file signature (expected 'root' magic header).";
        return false;
    }

    const int32_t f_version = read_be_i32(file_data.data() + 4);
    const int32_t f_begin = read_be_i32(file_data.data() + 8);
    const uint64_t f_end = (f_version < 1000000)
        ? static_cast<uint64_t>(read_be_i32(file_data.data() + 12))
        : static_cast<uint64_t>(read_be_i64(file_data.data() + 12));

    if (f_begin < 64 || static_cast<size_t>(f_begin) >= file_size) {
        err_msg = "Corrupt ROOT header (invalid fBEGIN offset).";
        return false;
    }
    if (f_end < static_cast<uint64_t>(f_begin) || f_end > static_cast<uint64_t>(file_size)) {
        err_msg = "Truncated or corrupt ROOT file (fEND exceeds file size).";
        return false;
    }
    const size_t scan_end = static_cast<size_t>(f_end);

    std::vector<BasketDesc> charges_baskets;
    std::vector<BasketDesc> tots_baskets;
    std::vector<BasketDesc> pixid_baskets;

    size_t pos = static_cast<size_t>(f_begin);
    while (pos + 26 <= scan_end) {
        const int32_t nbytes_signed = read_be_i32(file_data.data() + pos);
        if (nbytes_signed < 0) {
            const size_t skip = static_cast<size_t>(-static_cast<int64_t>(nbytes_signed));
            if (skip == 0 || pos + skip > scan_end) {
                err_msg = "Truncated or corrupt ROOT file (free gap extends past fEND).";
                return false;
            }
            pos += skip;
            continue;
        }
        if (nbytes_signed == 0) break;

        const uint32_t nbytes = static_cast<uint32_t>(nbytes_signed);
        if (nbytes < 26u || pos + nbytes > file_size) {
            err_msg = "Truncated or corrupt ROOT file (record extends past EOF).";
            return false;
        }

        const int16_t kver = read_be_i16(file_data.data() + pos + 4);
        const uint32_t objlen = read_be32(file_data.data() + pos + 6);
        const uint16_t keylen = read_be16(file_data.data() + pos + 14);

        size_t o = pos + (kver > 1000 ? 34u : 26u);
        const size_t key_end = (std::min)(file_size, pos + static_cast<size_t>(keylen));

        std::string cls_name, key_name, key_title;
        if (read_root_tstring(file_data.data(), key_end, o, cls_name) &&
            read_root_tstring(file_data.data(), key_end, o, key_name) &&
            read_root_tstring(file_data.data(), key_end, o, key_title)) {
            if (cls_name == "TBasket" && o + 18 <= key_end) {
                const uint32_t b_nevbuf = read_be32(file_data.data() + o + 10);
                const uint32_t b_last   = read_be32(file_data.data() + o + 14);
                const std::string lname = to_lower_str(key_name);

                BasketDesc bd{};
                bd.file_offset = pos;
                bd.nbytes = nbytes;
                bd.keylen = keylen;
                bd.objlen = objlen;
                bd.nevbuf = b_nevbuf;
                bd.last = b_last;

                if (lname == "charges" || lname == "charge") {
                    charges_baskets.push_back(bd);
                } else if (lname == "tots" || lname == "tot") {
                    tots_baskets.push_back(bd);
                } else if (lname == "pixid" || lname == "pixelid") {
                    pixid_baskets.push_back(bd);
                }
            }
        }

        pos += nbytes;
    }

    if (charges_baskets.empty() || tots_baskets.empty()) {
        err_msg = "No 'charges' / 'tots' CalibrationTree TBaskets found in ROOT file.";
        return false;
    }

    std::vector<uint32_t> q_offs, t_offs;
    std::vector<double> q_vals, t_vals;
    if (!decode_vector_branch_baskets(file_data.data(), file_size, charges_baskets, q_offs, q_vals, err_msg)) {
        return false;
    }
    if (!decode_vector_branch_baskets(file_data.data(), file_size, tots_baskets, t_offs, t_vals, err_msg)) {
        return false;
    }

    if (q_offs.size() != t_offs.size()) {
        err_msg = "Corrupt ROOT CalibrationTree: mismatched entry counts between 'charges' and 'tots' branches.";
        return false;
    }
    const size_t n_entries = q_offs.size() - 1;
    if (n_entries == 0) {
        err_msg = "ROOT CalibrationTree contains zero entries.";
        return false;
    }

    std::vector<int32_t> pix_ids;
    if (!pixid_baskets.empty()) {
        if (!decode_int32_branch_baskets(file_data.data(), file_size, pixid_baskets, pix_ids, err_msg)) {
            return false;
        }
        if (pix_ids.size() != n_entries) {
            err_msg = "Corrupt ROOT CalibrationTree: 'pixID' entry count does not match 'charges'/'tots'.";
            return false;
        }
    }

    // Release raw ROOT bytes before allocating dense .itkbin buffers to minimize peak RAM
    file_data.clear();
    file_data.shrink_to_fit();

    // Pass 1: discover and sort unique charge steps (tolerance 1e-3)
    std::map<int64_t, double> q_map;
    size_t min_vec_len = (std::numeric_limits<size_t>::max)();
    size_t max_vec_len = 0;

    for (size_t e = 0; e < n_entries; ++e) {
        const uint32_t q0 = q_offs[e];
        const uint32_t q1 = q_offs[e + 1];
        const size_t len = static_cast<size_t>(q1 - q0);
        if (len < min_vec_len) min_vec_len = len;
        if (len > max_vec_len) max_vec_len = len;
        for (uint32_t i = q0; i < q1; ++i) {
            const double q = q_vals[i];
            if (!std::isfinite(q)) continue;
            const int64_t key = quantize_charge_key(q);
            if (q_map.find(key) == q_map.end()) {
                q_map[key] = q;
            }
        }
    }

    if (q_map.empty()) {
        err_msg = "No finite injected charge values found in ROOT file.";
        return false;
    }

    std::vector<double> unique_charges;
    unique_charges.reserve(q_map.size());
    for (const auto& kv : q_map) {
        if (unique_charges.empty() || std::fabs(kv.second - unique_charges.back()) > kChargeMergeTol) {
            unique_charges.push_back(kv.second);
        }
    }

    const uint32_t n_cols = ITK_DEFAULT_COLS;
    const uint32_t n_rows = ITK_DEFAULT_ROWS;
    const uint64_t total_pixels = itk_total_pixels(n_cols, n_rows);
    const uint32_t n_charges = static_cast<uint32_t>(unique_charges.size());
    const uint32_t flags = (min_vec_len != n_charges || max_vec_len != n_charges)
        ? ITK_FLAG_PLATEAU_COMPRESSED : 0u;

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const size_t cube_elems = static_cast<size_t>(n_charges) * static_cast<size_t>(total_pixels);

    std::vector<float> tot_zoh(cube_elems, 0.0f);
    std::vector<float> tot_raw(cube_elems, qnan);
    std::vector<float> least_charge(static_cast<size_t>(total_pixels), qnan);
    std::vector<uint8_t> dead_mask(static_cast<size_t>(total_pixels), 1u);

    // Pass 2: populate charge-major ZOH & Raw cubes bit-identically to CERN ROOT extractor
    std::vector<float> pix_raw_row(n_charges, qnan);
    for (size_t e = 0; e < n_entries; ++e) {
        const int64_t pix = (e < pix_ids.size()) ? static_cast<int64_t>(pix_ids[e]) : static_cast<int64_t>(e);
        if (pix < 0 || static_cast<uint64_t>(pix) >= total_pixels) continue;

        const uint32_t q0 = q_offs[e], q1 = q_offs[e + 1];
        const uint32_t t0 = t_offs[e], t1 = t_offs[e + 1];
        const size_t n_pts = (std::min)(static_cast<size_t>(q1 - q0), static_cast<size_t>(t1 - t0));

        std::fill(pix_raw_row.begin(), pix_raw_row.end(), qnan);
        bool has_pos = false;
        double min_pos_q = std::numeric_limits<double>::infinity();

        for (size_t i = 0; i < n_pts; ++i) {
            const double q = q_vals[q0 + i];
            const double t = t_vals[t0 + i];
            const int k = lookup_charge_idx(unique_charges, q);
            if (k < 0) continue;
            pix_raw_row[static_cast<size_t>(k)] = static_cast<float>(t);
            if (std::isfinite(t) && t > 0.0) {
                has_pos = true;
                if (unique_charges[static_cast<size_t>(k)] < min_pos_q) {
                    min_pos_q = unique_charges[static_cast<size_t>(k)];
                }
            }
        }

        const size_t pix_u = static_cast<size_t>(pix);
        if (has_pos) {
            dead_mask[pix_u] = 0u;
            least_charge[pix_u] = static_cast<float>(min_pos_q);
            float last_tot = 0.0f;
            for (uint32_t k = 0; k < n_charges; ++k) {
                const float rv = pix_raw_row[k];
                const size_t idx = static_cast<size_t>(k) * static_cast<size_t>(total_pixels) + pix_u;
                tot_raw[idx] = rv;
                if (std::isfinite(rv)) {
                    last_tot = rv;
                }
                tot_zoh[idx] = last_tot;
            }
        } else {
            dead_mask[pix_u] = 1u;
            least_charge[pix_u] = qnan;
            for (uint32_t k = 0; k < n_charges; ++k) {
                const size_t idx = static_cast<size_t>(k) * static_cast<size_t>(total_pixels) + pix_u;
                tot_raw[idx] = pix_raw_row[k];
                tot_zoh[idx] = 0.0f;
            }
        }
    }

    uint32_t total_dead = 0;
    for (uint64_t p = 0; p < total_pixels; ++p) {
        total_dead += dead_mask[static_cast<size_t>(p)];
    }

    ITKBinHeader hdr{};
    std::memcpy(hdr.magic, ITK_BIN_MAGIC, 8);
    hdr.n_cols = n_cols;
    hdr.n_rows = n_rows;
    hdr.n_charges = n_charges;
    hdr.flags = flags;
    hdr.total_dead_pixels = total_dead;
    hdr.reserved = 0u;

    const std::string tmp_path = out_bin_path + ".tmp";
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            err_msg = "Cannot create temporary .itkbin cache file: " + tmp_path;
            return false;
        }
        ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        ofs.write(reinterpret_cast<const char*>(unique_charges.data()),
                  static_cast<std::streamsize>(unique_charges.size() * sizeof(double)));
        ofs.write(reinterpret_cast<const char*>(tot_zoh.data()),
                  static_cast<std::streamsize>(tot_zoh.size() * sizeof(float)));
        ofs.write(reinterpret_cast<const char*>(tot_raw.data()),
                  static_cast<std::streamsize>(tot_raw.size() * sizeof(float)));
        ofs.write(reinterpret_cast<const char*>(least_charge.data()),
                  static_cast<std::streamsize>(least_charge.size() * sizeof(float)));
        ofs.write(reinterpret_cast<const char*>(dead_mask.data()),
                  static_cast<std::streamsize>(dead_mask.size() * sizeof(uint8_t)));
        if (!ofs.good()) {
            ofs.close();
            std::remove(tmp_path.c_str());
            err_msg = "I/O write failure while writing .itkbin cache: " + tmp_path;
            return false;
        }
    }

    if (!atomic_rename_file(tmp_path, out_bin_path)) {
        std::remove(tmp_path.c_str());
        err_msg = "Failed to finalize .itkbin cache file: " + out_bin_path;
        return false;
    }

    return true;
    } catch (const std::bad_alloc&) {
        err_msg = "Out of memory while parsing corrupt or oversized ROOT file.";
        return false;
    } catch (const std::exception& ex) {
        err_msg = std::string("Unexpected error while parsing ROOT file: ") + ex.what();
        return false;
    }
}

} // namespace itk
