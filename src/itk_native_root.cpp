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
#include "itk_core.hpp"
#include "itk_bin_format.h"
#include "itk_thread_pool.hpp"
#include "miniz.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <new>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#endif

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
    int16_t cycle = 0;
    uint8_t branch_kind = 0; // 0=charges, 1=tots, 2=pixID
    std::string tree_name;
};

void dedup_and_sort_baskets(std::vector<BasketDesc>& vec) {
    if (vec.size() <= 1u || vec.size() >= 32000u) return;
    for (const auto& b : vec) {
        if (b.cycle < 0) return;
    }
    // Deduplicate by fCycle keeping the latest file_offset (handles AutoSave stale baskets)
    std::map<int16_t, BasketDesc> by_cycle;
    for (const auto& b : vec) {
        auto it = by_cycle.find(b.cycle);
        if (it == by_cycle.end() || b.file_offset >= it->second.file_offset) {
            by_cycle[b.cycle] = b;
        }
    }
    vec.clear();
    vec.reserve(by_cycle.size());
    for (auto& kv : by_cycle) {
        vec.push_back(std::move(kv.second));
    }
}

constexpr size_t kMaxDecompressedBasketBytes = 256u * 1024u * 1024u;
constexpr size_t kMaxTotalBranchEntries = 4000000u;
constexpr uint64_t kMaxCumulativeDecompressedBytes = 512ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMaxTotalBranchElements = 64ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxUniqueCharges = 2048u;

bool decompress_root_payload(const uint8_t* src,
                             size_t src_len,
                             size_t expected_objlen,
                             std::vector<uint8_t>& out,
                             std::string& err_msg,
                             std::atomic<uint64_t>* cum_decomp = nullptr,
                             uint64_t max_cum_decomp = kMaxCumulativeDecompressedBytes) {
    out.clear();
    if (expected_objlen > kMaxDecompressedBasketBytes) {
        err_msg = "Corrupt ROOT TBasket: decompressed size exceeds safety limit (256 MiB).";
        return false;
    }
    auto charge_budget = [&](uint64_t bytes) -> bool {
        if (cum_decomp != nullptr && bytes > 0ULL) {
            if (cum_decomp->fetch_add(bytes, std::memory_order_acq_rel) + bytes > max_cum_decomp) {
                err_msg = "Corrupt ROOT TBasket: cumulative decompressed size exceeds safety limit (512 MiB).";
                return false;
            }
        }
        return true;
    };
    if (src_len == expected_objlen) {
        if (!charge_budget(static_cast<uint64_t>(src_len))) {
            return false;
        }
        out.assign(src, src + src_len);
        return true;
    }

    if (!charge_budget(static_cast<uint64_t>(expected_objlen))) {
        return false;
    }
    out.resize(expected_objlen);
    size_t budgeted = expected_objlen;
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
        if (out_pos + chunk_dst > budgeted) {
            const size_t new_size = out_pos + chunk_dst;
            if (!charge_budget(static_cast<uint64_t>(new_size - budgeted))) {
                return false;
            }
            out.resize(new_size);
            budgeted = new_size;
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

    const size_t n_baskets = baskets.size();
    std::vector<std::vector<uint32_t>> per_lens(n_baskets);
    std::vector<std::vector<double>> per_vals(n_baskets);
    std::vector<std::string> per_errs(n_baskets);
    std::vector<uint8_t> per_ok(n_baskets, 0u);
    std::atomic<uint64_t> cum_decomp{0};
    std::atomic<uint64_t> cum_elems{0};
    std::atomic<bool> abort_flag{false};

    // Parallel ZLIB decompression and big-endian std::vector decoding across all CPU cores
    ThreadPool::instance().parallel_for(0u, n_baskets, [&](size_t bi) {
        if (abort_flag.load(std::memory_order_acquire)) return;
        const BasketDesc& b = baskets[bi];
        if (b.file_offset + b.nbytes > file_size || b.keylen > b.nbytes) {
            per_errs[bi] = "TBasket byte range out of file bounds.";
            abort_flag.store(true, std::memory_order_release);
            return;
        }

        std::vector<uint8_t> raw;
        const uint8_t* payload = file_data + b.file_offset + b.keylen;
        const size_t payload_len = static_cast<size_t>(b.nbytes - b.keylen);
        if (!decompress_root_payload(payload, payload_len, b.objlen, raw, per_errs[bi],
                                     &cum_decomp, kMaxCumulativeDecompressedBytes)) {
            abort_flag.store(true, std::memory_order_release);
            return;
        }

        const size_t data_end = (b.last >= b.keylen)
            ? (std::min)(raw.size(), static_cast<size_t>(b.last - b.keylen))
            : raw.size();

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

        auto& lens = per_lens[bi];
        auto& vals = per_vals[bi];
        lens.reserve(b.nevbuf);
        vals.reserve((std::min)(static_cast<size_t>(b.nevbuf) * 51u, data_end / 4u + 16u));

        size_t cur = 0;
        for (uint32_t e = 0; e < b.nevbuf; ++e) {
            if (has_offset_table) {
                cur = entry_starts[e];
            }
            const size_t entry_end = (has_offset_table && e + 1 < b.nevbuf)
                ? static_cast<size_t>(entry_starts[e + 1])
                : data_end;
            if (entry_end > data_end || entry_end < cur || cur + 6 > entry_end) {
                per_errs[bi] = "Unexpected end of TBasket while decoding std::vector entry.";
                abort_flag.store(true, std::memory_order_release);
                return;
            }

            uint32_t bc_word = read_be32(raw.data() + cur);
            uint32_t payload_bytes = 0;
            bool has_bc = false;
            if ((bc_word & kByteCountMask) != 0u) {
                has_bc = true;
                payload_bytes = bc_word & ~kByteCountMask;
                cur += 4;
                if (cur + 6 > entry_end) {
                    per_errs[bi] = "Truncated std::vector header after byte count.";
                    abort_flag.store(true, std::memory_order_release);
                    return;
                }
                cur += 2;
            } else {
                cur += 2;
            }

            const uint32_t count = read_be32(raw.data() + cur);
            cur += 4;

            bool is_float32 = false;
            if (count > 0) {
                const uint64_t c64 = static_cast<uint64_t>(count);
                if (has_bc) {
                    if (static_cast<uint64_t>(payload_bytes) == 6ULL + c64 * 4ULL) {
                        is_float32 = true;
                    } else if (static_cast<uint64_t>(payload_bytes) != 6ULL + c64 * 8ULL) {
                        if (has_offset_table && (entry_end - cur) == static_cast<size_t>(c64 * 4ULL)) {
                            is_float32 = true;
                        } else if (!has_offset_table &&
                                   cur + static_cast<size_t>(count) * 8 > data_end &&
                                   cur + static_cast<size_t>(count) * 4 <= data_end) {
                            is_float32 = true;
                        }
                    }
                } else {
                    if (has_offset_table) {
                        if (static_cast<uint64_t>(entry_end - cur) == c64 * 4ULL) {
                            is_float32 = true;
                        }
                    } else if (cur + static_cast<size_t>(count) * 8 > data_end &&
                               cur + static_cast<size_t>(count) * 4 <= data_end) {
                        is_float32 = true;
                    }
                }
            }

            const size_t elem_size = is_float32 ? 4u : 8u;
            if (static_cast<uint64_t>(count) * elem_size > static_cast<uint64_t>(entry_end - cur)) {
                per_errs[bi] = "std::vector element count exceeds TBasket entry bounds.";
                abort_flag.store(true, std::memory_order_release);
                return;
            }
            if (cum_elems.fetch_add(static_cast<uint64_t>(count), std::memory_order_acq_rel) + static_cast<uint64_t>(count) > kMaxTotalBranchElements) {
                per_errs[bi] = "Corrupt ROOT TBasket: total branch elements exceed safety limit (64M).";
                abort_flag.store(true, std::memory_order_release);
                return;
            }

            if (is_float32) {
                for (uint32_t k = 0; k < count; ++k) {
                    vals.push_back(static_cast<double>(read_be_f32(raw.data() + cur)));
                    cur += 4;
                }
            } else {
                for (uint32_t k = 0; k < count; ++k) {
                    vals.push_back(read_be_f64(raw.data() + cur));
                    cur += 8;
                }
            }
            lens.push_back(count);
        }
        per_ok[bi] = 1u;
    }, 1u);

    size_t total_vals = 0;
    for (size_t bi = 0; bi < n_baskets; ++bi) {
        if (!per_ok[bi]) {
            err_msg.clear();
            for (size_t k = 0; k < n_baskets; ++k) {
                if (!per_errs[k].empty()) {
                    err_msg = per_errs[k];
                    break;
                }
            }
            if (err_msg.empty()) err_msg = "Failed to decode TBasket.";
            return false;
        }
        if (per_vals[bi].size() > static_cast<size_t>((std::numeric_limits<uint32_t>::max)()) - total_vals) {
            err_msg = "Corrupt ROOT TBasket: total branch elements exceed 32-bit offset capacity.";
            return false;
        }
        total_vals += per_vals[bi].size();
    }

    out_offsets.resize(total_entries + 1u);
    out_values.resize(total_vals);
    out_offsets[0] = 0u;

    size_t off_cursor = 1u;
    size_t val_cursor = 0u;
    for (size_t bi = 0; bi < n_baskets; ++bi) {
        const auto& vals = per_vals[bi];
        const auto& lens = per_lens[bi];
        if (!vals.empty()) {
            std::memcpy(out_values.data() + val_cursor, vals.data(), vals.size() * sizeof(double));
        }
        uint32_t running = static_cast<uint32_t>(val_cursor);
        for (uint32_t c : lens) {
            running += c;
            out_offsets[off_cursor++] = running;
        }
        val_cursor += vals.size();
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
    std::vector<size_t> basket_starts(baskets.size(), 0u);
    for (size_t bi = 0; bi < baskets.size(); ++bi) {
        const auto& b = baskets[bi];
        if (b.nevbuf > kMaxTotalBranchEntries || total_entries + b.nevbuf > kMaxTotalBranchEntries) {
            err_msg = "Corrupt ROOT pixID TBasket: entry count exceeds safety limit.";
            return false;
        }
        basket_starts[bi] = total_entries;
        total_entries += b.nevbuf;
    }

    out_ids.resize(total_entries);
    const size_t n_baskets = baskets.size();
    std::vector<std::string> per_errs(n_baskets);
    std::vector<uint8_t> per_ok(n_baskets, 0u);
    std::atomic<uint64_t> cum_decomp{0};
    std::atomic<bool> abort_flag{false};

    ThreadPool::instance().parallel_for(0u, n_baskets, [&](size_t bi) {
        if (abort_flag.load(std::memory_order_acquire)) return;
        const BasketDesc& b = baskets[bi];
        if (b.file_offset + b.nbytes > file_size || b.keylen > b.nbytes) {
            per_errs[bi] = "pixID TBasket byte range out of file bounds.";
            abort_flag.store(true, std::memory_order_release);
            return;
        }
        std::vector<uint8_t> raw;
        const uint8_t* payload = file_data + b.file_offset + b.keylen;
        const size_t payload_len = static_cast<size_t>(b.nbytes - b.keylen);
        if (!decompress_root_payload(payload, payload_len, b.objlen, raw, per_errs[bi],
                                     &cum_decomp, kMaxCumulativeDecompressedBytes)) {
            abort_flag.store(true, std::memory_order_release);
            return;
        }
        const size_t data_end = (b.last >= b.keylen)
            ? (std::min)(raw.size(), static_cast<size_t>(b.last - b.keylen))
            : raw.size();
        const uint64_t n64 = static_cast<uint64_t>(b.nevbuf);
        int32_t* dst = out_ids.data() + basket_starts[bi];
        if (b.nevbuf > 0 && static_cast<uint64_t>(data_end) == n64 * 8ULL) {
            for (uint32_t i = 0; i < b.nevbuf; ++i) {
                const int64_t v = read_be_i64(raw.data() + static_cast<size_t>(i) * 8u);
                dst[i] = (v >= (std::numeric_limits<int32_t>::min)() &&
                          v <= (std::numeric_limits<int32_t>::max)())
                    ? static_cast<int32_t>(v) : -1;
            }
        } else if (static_cast<uint64_t>(data_end) == n64 * 4ULL ||
                   (b.last < b.keylen && static_cast<uint64_t>(raw.size()) >= n64 * 4ULL)) {
            for (uint32_t i = 0; i < b.nevbuf; ++i) {
                dst[i] = read_be_i32(raw.data() + static_cast<size_t>(i) * 4u);
            }
        } else {
            per_errs[bi] = "Unexpected pixID TBasket payload size (expected Int_t or Long64_t array).";
            abort_flag.store(true, std::memory_order_release);
            return;
        }
        per_ok[bi] = 1u;
    }, 1u);

    for (size_t bi = 0; bi < n_baskets; ++bi) {
        if (!per_ok[bi]) {
            err_msg.clear();
            for (size_t k = 0; k < n_baskets; ++k) {
                if (!per_errs[k].empty()) {
                    err_msg = per_errs[k];
                    break;
                }
            }
            if (err_msg.empty()) err_msg = "Failed to decode pixID TBasket.";
            return false;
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
    return MoveFileExW(utf8_to_wide_path(tmp_path).c_str(),
                       utf8_to_wide_path(dst_path).c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return std::rename(tmp_path.c_str(), dst_path.c_str()) == 0;
#endif
}

void remove_tmp_file(const std::string& p) {
#ifdef _WIN32
    DeleteFileW(utf8_to_wide_path(p).c_str());
#else
    std::remove(p.c_str());
#endif
}

} // namespace

bool extract_root_builtin(const std::string& root_path,
                          const std::string& out_bin_path,
                          std::string& err_msg) {
    err_msg.clear();
    try {

#ifdef _WIN32
    std::ifstream ifs(std::filesystem::path(utf8_to_wide_path(root_path)), std::ios::binary | std::ios::ate);
#else
    std::ifstream ifs(root_path, std::ios::binary | std::ios::ate);
#endif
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

    std::vector<BasketDesc> all_baskets;

    size_t pos = static_cast<size_t>(f_begin);
    while (pos + 26 <= scan_end) {
        const int32_t nbytes_signed = read_be_i32(file_data.data() + pos);
        if (nbytes_signed < 0) {
            const size_t skip = static_cast<size_t>(-static_cast<int64_t>(nbytes_signed));
            if (skip == 0 || skip > scan_end - pos) {
                err_msg = "Truncated or corrupt ROOT file (free gap extends past fEND).";
                return false;
            }
            pos += skip;
            continue;
        }
        if (nbytes_signed == 0) break;

        const uint32_t nbytes = static_cast<uint32_t>(nbytes_signed);
        if (nbytes < 26u || static_cast<size_t>(nbytes) > scan_end - pos) {
            err_msg = "Truncated or corrupt ROOT file (record extends past fEND).";
            return false;
        }

        const int16_t kver = read_be_i16(file_data.data() + pos + 4);
        const uint32_t objlen = read_be32(file_data.data() + pos + 6);
        const uint16_t keylen = read_be16(file_data.data() + pos + 14);
        const int16_t fcycle = read_be_i16(file_data.data() + pos + 16);
        const uint32_t min_hdr = (kver > 1000) ? 34u : 26u;

        if (keylen >= min_hdr && keylen <= nbytes) {
            size_t o = pos + min_hdr;
            const size_t key_end = pos + static_cast<size_t>(keylen);

            std::string cls_name, key_name, key_title;
            if (read_root_tstring(file_data.data(), key_end, o, cls_name) &&
                read_root_tstring(file_data.data(), key_end, o, key_name) &&
                read_root_tstring(file_data.data(), key_end, o, key_title)) {
                if (cls_name == "TBasket" && o + 18 <= key_end) {
                    const uint32_t b_nevbuf = read_be32(file_data.data() + o + 10);
                    const uint32_t b_last   = read_be32(file_data.data() + o + 14);
                    const std::string lname = to_lower_str(key_name);

                    int bkind = -1;
                    if (lname == "charges" || lname == "charge") bkind = 0;
                    else if (lname == "tots" || lname == "tot") bkind = 1;
                    else if (lname == "pixid" || lname == "pixelid") bkind = 2;

                    if (bkind >= 0) {
                        BasketDesc bd{};
                        bd.file_offset = pos;
                        bd.nbytes = nbytes;
                        bd.keylen = keylen;
                        bd.objlen = objlen;
                        bd.nevbuf = b_nevbuf;
                        bd.last = b_last;
                        bd.cycle = fcycle;
                        bd.branch_kind = static_cast<uint8_t>(bkind);
                        bd.tree_name = key_title;
                        all_baskets.push_back(std::move(bd));
                    }
                }
            }
        }

        pos += nbytes;
    }

    // Isolate baskets belonging to a single parent TTree (preferring CalibrationTree)
    std::string target_tree_lower;
    bool has_calib_tree = false;
    std::map<std::string, uint32_t> tree_branch_mask;
    std::vector<std::string> tree_order;
    for (const auto& b : all_baskets) {
        const std::string lt = to_lower_str(b.tree_name);
        if (lt == "calibrationtree") has_calib_tree = true;
        if (tree_branch_mask.find(lt) == tree_branch_mask.end()) {
            tree_order.push_back(lt);
        }
        tree_branch_mask[lt] |= (1u << b.branch_kind);
    }
    if (has_calib_tree) {
        target_tree_lower = "calibrationtree";
    } else {
        for (const auto& lt : tree_order) {
            if ((tree_branch_mask[lt] & 0x3u) == 0x3u) {
                target_tree_lower = lt;
                break;
            }
        }
    }

    std::vector<BasketDesc> charges_baskets;
    std::vector<BasketDesc> tots_baskets;
    std::vector<BasketDesc> pixid_baskets;
    for (auto& b : all_baskets) {
        if (!target_tree_lower.empty() && to_lower_str(b.tree_name) != target_tree_lower) {
            continue;
        }
        if (b.branch_kind == 0u) charges_baskets.push_back(std::move(b));
        else if (b.branch_kind == 1u) tots_baskets.push_back(std::move(b));
        else pixid_baskets.push_back(std::move(b));
    }
    dedup_and_sort_baskets(charges_baskets);
    dedup_and_sort_baskets(tots_baskets);
    dedup_and_sort_baskets(pixid_baskets);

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

    // Pass 1: parallel unique charge discovery using cache-resident flat tables (eliminates 7.8M std::map lookups)
    const size_t n_chunks = (std::min)(ThreadPool::instance().num_threads() * 2u, (n_entries + 4095u) / 4096u);
    const size_t actual_chunks = (std::max)(static_cast<size_t>(1u), n_chunks);
    std::vector<std::vector<std::pair<int64_t, double>>> chunk_qs(actual_chunks);
    std::vector<size_t> chunk_min_len(actual_chunks, (std::numeric_limits<size_t>::max)());
    std::vector<size_t> chunk_max_len(actual_chunks, 0u);
    std::atomic<bool> too_many_charges{false};

    ThreadPool::instance().parallel_for(0u, actual_chunks, [&](size_t ci) {
        if (too_many_charges.load(std::memory_order_acquire)) return;
        const size_t e_begin = (n_entries * ci) / actual_chunks;
        const size_t e_end   = (n_entries * (ci + 1u)) / actual_chunks;
        auto& lq = chunk_qs[ci];
        lq.reserve(64u);
        size_t lmin = (std::numeric_limits<size_t>::max)();
        size_t lmax = 0u;

        std::unordered_set<int64_t> seen_keys;
        for (size_t e = e_begin; e < e_end; ++e) {
            if (too_many_charges.load(std::memory_order_acquire)) return;
            const uint32_t q0 = q_offs[e];
            const uint32_t q1 = q_offs[e + 1];
            const size_t len = static_cast<size_t>(q1 - q0);
            if (len > 0) {
                if (len < lmin) lmin = len;
                if (len > lmax) lmax = len;
            }
            for (uint32_t i = 0; i < static_cast<uint32_t>(len); ++i) {
                const double q = q_vals[q0 + i];
                if (!std::isfinite(q) || std::fabs(q) > 1.0e12) continue;
                const int64_t key = quantize_charge_key(q);
                if (i < lq.size() && lq[i].first == key) continue;
                if (seen_keys.insert(key).second) {
                    lq.emplace_back(key, q);
                    if (lq.size() > kMaxUniqueCharges) {
                        too_many_charges.store(true, std::memory_order_release);
                        return;
                    }
                }
            }
        }
        chunk_min_len[ci] = lmin;
        chunk_max_len[ci] = lmax;
    }, 1u);

    if (too_many_charges.load(std::memory_order_acquire)) {
        err_msg = "Corrupt ROOT file: unique charge step count exceeds safety limit (2,048).";
        return false;
    }

    std::map<int64_t, double> q_map;
    size_t min_vec_len = (std::numeric_limits<size_t>::max)();
    size_t max_vec_len = 0;
    for (size_t ci = 0; ci < actual_chunks; ++ci) {
        if (chunk_min_len[ci] < min_vec_len) min_vec_len = chunk_min_len[ci];
        if (chunk_max_len[ci] > max_vec_len) max_vec_len = chunk_max_len[ci];
        for (const auto& kv : chunk_qs[ci]) {
            if (q_map.find(kv.first) == q_map.end()) {
                q_map[kv.first] = kv.second;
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
        unique_charges.push_back(kv.second);
    }
    std::sort(unique_charges.begin(), unique_charges.end());
    {
        std::vector<double> dedup;
        dedup.reserve(unique_charges.size());
        for (double q : unique_charges) {
            if (dedup.empty() || std::fabs(q - dedup.back()) > kChargeMergeTol) {
                dedup.push_back(q);
            }
        }
        unique_charges.swap(dedup);
    }
    if (unique_charges.size() > kMaxUniqueCharges) {
        err_msg = "Corrupt ROOT file: unique charge step count exceeds safety limit (2,048).";
        return false;
    }

    const uint32_t n_cols = ITK_DEFAULT_COLS;
    const uint32_t n_rows = ITK_DEFAULT_ROWS;
    const uint64_t total_pixels = itk_total_pixels(n_cols, n_rows);
    const uint32_t n_charges = static_cast<uint32_t>(unique_charges.size());
    if (min_vec_len == (std::numeric_limits<size_t>::max)()) {
        min_vec_len = n_charges;
    }
    const uint32_t flags = (min_vec_len != n_charges || max_vec_len != n_charges)
        ? ITK_FLAG_PLATEAU_COMPRESSED : 0u;

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const size_t cube_elems = static_cast<size_t>(n_charges) * static_cast<size_t>(total_pixels);

    std::vector<float> tot_zoh(cube_elems, 0.0f);
    std::vector<float> tot_raw(cube_elems, qnan);
    std::vector<float> least_charge(static_cast<size_t>(total_pixels), qnan);
    std::vector<uint8_t> dead_mask(static_cast<size_t>(total_pixels), 1u);

    // Check whether entries map to unique pixel IDs (allows lock-free parallel tiled Pass 2)
    bool unique_pix_ids = true;
    bool contiguous_pix_ids = true;
    if (!pix_ids.empty()) {
        std::vector<uint8_t> seen(static_cast<size_t>(total_pixels), 0u);
        for (size_t e = 0; e < n_entries; ++e) {
            const int64_t p = static_cast<int64_t>(pix_ids[e]);
            if (p != static_cast<int64_t>(e)) contiguous_pix_ids = false;
            if (p < 0 || static_cast<uint64_t>(p) >= total_pixels) continue;
            if (seen[static_cast<size_t>(p)]) {
                unique_pix_ids = false;
                break;
            }
            seen[static_cast<size_t>(p)] = 1u;
        }
    }

    // Pass 2: parallel cache-tiled ZOH & Raw cube construction (bit-identical to serial path)
    auto process_entry_tile = [&](size_t e_begin, size_t e_end) {
        constexpr size_t kTilePix = 64u;
        std::vector<float> tile_raw(kTilePix * static_cast<size_t>(n_charges), qnan);
        std::vector<float> tile_zoh(kTilePix * static_cast<size_t>(n_charges), 0.0f);
        size_t tile_pids[kTilePix];

        for (size_t base = e_begin; base < e_end; base += kTilePix) {
            const size_t stop = (std::min)(base + kTilePix, e_end);
            size_t tcnt = 0;

            for (size_t e = base; e < stop; ++e) {
                const int64_t pix = (e < pix_ids.size()) ? static_cast<int64_t>(pix_ids[e]) : static_cast<int64_t>(e);
                if (pix < 0 || static_cast<uint64_t>(pix) >= total_pixels) continue;

                const size_t pix_u = static_cast<size_t>(pix);
                tile_pids[tcnt] = pix_u;
                float* prow = tile_raw.data() + tcnt * static_cast<size_t>(n_charges);
                float* zrow = tile_zoh.data() + tcnt * static_cast<size_t>(n_charges);
                std::fill(prow, prow + n_charges, qnan);

                const uint32_t q0 = q_offs[e], q1 = q_offs[e + 1];
                const uint32_t t0 = t_offs[e], t1 = t_offs[e + 1];
                const size_t n_pts = (std::min)(static_cast<size_t>(q1 - q0), static_cast<size_t>(t1 - t0));

                for (size_t i = 0; i < n_pts; ++i) {
                    const double q = q_vals[q0 + i];
                    const double t = t_vals[t0 + i];
                    if (!std::isfinite(q) || std::fabs(q) > 1.0e12 || !std::isfinite(t)) continue;
                    // O(1) fast path when charge grid aligns directly with unique_charges[i]
                    int k = -1;
                    if (i < n_charges && std::fabs(unique_charges[i] - q) <= kChargeMergeTol) {
                        k = static_cast<int>(i);
                    } else {
                        k = lookup_charge_idx(unique_charges, q);
                    }
                    if (k < 0) continue;
                    prow[static_cast<size_t>(k)] = static_cast<float>(t);
                }

                // Derive has_pos and least_charge from final deduplicated prow values
                bool has_pos = false;
                double min_pos_q = std::numeric_limits<double>::infinity();
                for (uint32_t k = 0; k < n_charges; ++k) {
                    const float rv = prow[k];
                    if (std::isfinite(rv) && rv > 0.0f) {
                        has_pos = true;
                        min_pos_q = unique_charges[static_cast<size_t>(k)];
                        break;
                    }
                }

                if (has_pos) {
                    dead_mask[pix_u] = 0u;
                    least_charge[pix_u] = static_cast<float>(min_pos_q);
                    float last_tot = 0.0f;
                    for (uint32_t k = 0; k < n_charges; ++k) {
                        const float rv = prow[k];
                        if (std::isfinite(rv) && rv >= 0.0f) last_tot = rv;
                        zrow[k] = last_tot;
                    }
                } else {
                    dead_mask[pix_u] = 1u;
                    least_charge[pix_u] = qnan;
                    std::fill(zrow, zrow + n_charges, 0.0f);
                }
                ++tcnt;
            }

            // Stream L1-cached tile sequentially per charge slice into charge-major cubes
            if (contiguous_pix_ids && tcnt == (stop - base) && tcnt > 0) {
                const size_t p0 = tile_pids[0];
                for (uint32_t k = 0; k < n_charges; ++k) {
                    float* dst_raw = tot_raw.data() + static_cast<size_t>(k) * static_cast<size_t>(total_pixels) + p0;
                    float* dst_zoh = tot_zoh.data() + static_cast<size_t>(k) * static_cast<size_t>(total_pixels) + p0;
                    for (size_t j = 0; j < tcnt; ++j) {
                        dst_raw[j] = tile_raw[j * static_cast<size_t>(n_charges) + k];
                        dst_zoh[j] = tile_zoh[j * static_cast<size_t>(n_charges) + k];
                    }
                }
            } else {
                for (uint32_t k = 0; k < n_charges; ++k) {
                    const size_t slice_off = static_cast<size_t>(k) * static_cast<size_t>(total_pixels);
                    for (size_t j = 0; j < tcnt; ++j) {
                        const size_t p = tile_pids[j];
                        tot_raw[slice_off + p] = tile_raw[j * static_cast<size_t>(n_charges) + k];
                        tot_zoh[slice_off + p] = tile_zoh[j * static_cast<size_t>(n_charges) + k];
                    }
                }
            }
        }
    };

    if (unique_pix_ids && n_entries >= 4096u) {
        const size_t n_tiles = (n_entries + 4095u) / 4096u;
        ThreadPool::instance().parallel_for(0u, n_tiles, [&](size_t ti) {
            const size_t b = ti * 4096u;
            const size_t e = (std::min)(b + 4096u, n_entries);
            process_entry_tile(b, e);
        }, 1u);
    } else {
        process_entry_tile(0u, n_entries);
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

#ifdef _WIN32
    const std::string tmp_path = out_bin_path + ".tmp." + std::to_string(static_cast<unsigned long>(GetCurrentProcessId()));
#else
    const std::string tmp_path = out_bin_path + ".tmp." + std::to_string(static_cast<long>(::getpid()));
#endif
    {
#ifdef _WIN32
        std::ofstream ofs(std::filesystem::path(utf8_to_wide_path(tmp_path)), std::ios::binary | std::ios::trunc);
#else
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
#endif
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
            remove_tmp_file(tmp_path);
            err_msg = "I/O write failure while writing .itkbin cache: " + tmp_path;
            return false;
        }
    }

    if (!atomic_rename_file(tmp_path, out_bin_path)) {
        remove_tmp_file(tmp_path);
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
