/*
 * Native CERN ROOT macro wrapper to extract ATLAS ITkPixV2 (RD53C)
 * CalibrationTree into the little-endian .itkbin binary cache format.
 *
 * Usage:
 *   root -l -b -q 'extract_root_to_cache.C("in.root","out.itkbin")'
 *
 * Strictly empirical extraction — zero curve fitting or parametric models.
 */

#include "itk_bin_format.h"

#include <TFile.h>
#include <TTree.h>
#include <TTreeReader.h>
#include <TTreeReaderValue.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace itk_macro_detail {

static const double kChargeTol = 1e-3;

inline int64_t quantize_charge(double q) {
    return static_cast<int64_t>(std::llround(q * 1000.0));
}

int find_charge_index(const std::vector<double>& unique_charges, double q) {
    auto it = std::lower_bound(unique_charges.begin(), unique_charges.end(), q - kChargeTol);
    if (it != unique_charges.end() && std::fabs(*it - q) <= kChargeTol) {
        return static_cast<int>(it - unique_charges.begin());
    }
    if (it != unique_charges.begin()) {
        --it;
        if (std::fabs(*it - q) <= kChargeTol) {
            return static_cast<int>(it - unique_charges.begin());
        }
    }
    return -1;
}

}  // namespace itk_macro_detail

void extract_root_to_cache(const char* rootPath,
                           const char* outBinPath,
                           const char* treeName = "CalibrationTree") {
    using namespace itk_macro_detail;

    if (!rootPath || !outBinPath) {
        std::cerr << "ERROR: rootPath and outBinPath are required.\n";
        return;
    }

    const auto t0 = std::chrono::steady_clock::now();

    std::unique_ptr<TFile> file(TFile::Open(rootPath, "READ"));
    if (!file || file->IsZombie()) {
        std::cerr << "ERROR: Failed to open ROOT file: " << rootPath << "\n";
        return;
    }

    TTree* tree = dynamic_cast<TTree*>(file->Get(treeName));
    if (!tree) {
        std::cerr << "ERROR: TTree '" << treeName << "' not found in " << rootPath << "\n";
        return;
    }

    const bool has_pix_id = (tree->GetBranch("pixID") != nullptr);
    const uint32_t n_cols = ITK_DEFAULT_COLS;
    const uint32_t n_rows = ITK_DEFAULT_ROWS;
    const uint64_t total_pixels = itk_total_pixels(n_cols, n_rows);

    // Pass 1: Collect unique charges (tolerance 1e-3) & detect plateau compression
    std::map<int64_t, double> quantized_charges;
    size_t min_vec_len = std::numeric_limits<size_t>::max();
    size_t max_vec_len = 0;
    uint64_t n_entries = 0;

    {
        TTreeReader reader(tree);
        TTreeReaderValue<std::vector<double>> charges_val(reader, "charges");
        while (reader.Next()) {
            const auto& cvec = *charges_val;
            const size_t len = cvec.size();
            if (len < min_vec_len) min_vec_len = len;
            if (len > max_vec_len) max_vec_len = len;
            for (size_t i = 0; i < len; ++i) {
                const double q = cvec[i];
                if (!std::isfinite(q)) continue;
                const int64_t key = quantize_charge(q);
                if (quantized_charges.find(key) == quantized_charges.end()) {
                    quantized_charges[key] = q;
                }
            }
            ++n_entries;
        }
    }

    if (quantized_charges.empty()) {
        std::cerr << "ERROR: No valid charges found in TTree '" << treeName << "'.\n";
        return;
    }

    std::vector<double> unique_charges;
    unique_charges.reserve(quantized_charges.size());
    for (const auto& kv : quantized_charges) {
        if (unique_charges.empty() || std::fabs(kv.second - unique_charges.back()) > kChargeTol) {
            unique_charges.push_back(kv.second);
        }
    }

    const uint32_t n_charges = static_cast<uint32_t>(unique_charges.size());
    const uint32_t flags =
        (min_vec_len != n_charges || max_vec_len != n_charges) ? ITK_FLAG_PLATEAU_COMPRESSED : 0u;

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const size_t cube_elems = static_cast<size_t>(n_charges) * static_cast<size_t>(total_pixels);

    std::vector<float>   tot_zoh(cube_elems, 0.0f);
    std::vector<float>   tot_raw(cube_elems, qnan);
    std::vector<float>   least_charge(static_cast<size_t>(total_pixels), qnan);
    std::vector<uint8_t> dead_mask(static_cast<size_t>(total_pixels), 1u);

    // Pass 2: Populate tot_raw, tot_zoh, least_charge, dead_mask
    {
        TTreeReader reader(tree);
        TTreeReaderValue<std::vector<double>> charges_val(reader, "charges");
        TTreeReaderValue<std::vector<double>> tots_val(reader, "tots");
        std::unique_ptr<TTreeReaderValue<Int_t>> pix_id_val;
        if (has_pix_id) {
            pix_id_val.reset(new TTreeReaderValue<Int_t>(reader, "pixID"));
        }

        std::vector<std::pair<double, double>> sorted_pairs;
        uint64_t entry_idx = 0;

        while (reader.Next()) {
            const int64_t pid = has_pix_id ? static_cast<int64_t>(**pix_id_val)
                                           : static_cast<int64_t>(entry_idx);
            ++entry_idx;

            if (pid < 0 || static_cast<uint64_t>(pid) >= total_pixels) {
                continue;
            }
            const size_t pix = static_cast<size_t>(pid);

            const auto& cvec = *charges_val;
            const auto& tvec = *tots_val;
            const size_t len = std::min(cvec.size(), tvec.size());
            if (len == 0) {
                continue;
            }

            bool is_sorted = true;
            for (size_t i = 1; i < len; ++i) {
                if (cvec[i] < cvec[i - 1]) {
                    is_sorted = false;
                    break;
                }
            }

            const double* q_ptr = cvec.data();
            const double* t_ptr = tvec.data();
            std::vector<double> q_sorted;
            std::vector<double> t_sorted;

            if (!is_sorted) {
                sorted_pairs.resize(len);
                for (size_t i = 0; i < len; ++i) {
                    sorted_pairs[i] = std::make_pair(cvec[i], tvec[i]);
                }
                std::sort(sorted_pairs.begin(), sorted_pairs.end(),
                          [](const std::pair<double, double>& a, const std::pair<double, double>& b) {
                              return a.first < b.first;
                          });
                q_sorted.resize(len);
                t_sorted.resize(len);
                for (size_t i = 0; i < len; ++i) {
                    q_sorted[i] = sorted_pairs[i].first;
                    t_sorted[i] = sorted_pairs[i].second;
                }
                q_ptr = q_sorted.data();
                t_ptr = t_sorted.data();
            }

            bool has_positive = false;
            float first_pos_charge = qnan;

            for (size_t i = 0; i < len; ++i) {
                const double q = q_ptr[i];
                const double t = t_ptr[i];
                const int k = find_charge_index(unique_charges, q);
                if (k >= 0) {
                    tot_raw[static_cast<size_t>(k) * static_cast<size_t>(total_pixels) + pix] =
                        static_cast<float>(t);
                }
                if (!has_positive && t > 0.0) {
                    has_positive = true;
                    first_pos_charge = static_cast<float>(q);
                }
            }

            if (!has_positive) {
                dead_mask[pix] = 1u;
                least_charge[pix] = qnan;
                continue;
            }

            dead_mask[pix] = 0u;
            least_charge[pix] = first_pos_charge;

            size_t ptr = 0;
            float last_tot = 0.0f;
            for (uint32_t k = 0; k < n_charges; ++k) {
                const double target_q = unique_charges[k];
                while (ptr < len && q_ptr[ptr] < target_q - kChargeTol) {
                    last_tot = static_cast<float>(t_ptr[ptr]);
                    ++ptr;
                }
                if (ptr < len && std::fabs(q_ptr[ptr] - target_q) <= kChargeTol) {
                    last_tot = static_cast<float>(t_ptr[ptr]);
                    ++ptr;
                }
                tot_zoh[static_cast<size_t>(k) * static_cast<size_t>(total_pixels) + pix] = last_tot;
            }
        }
    }

    uint32_t total_dead = 0u;
    for (size_t i = 0; i < static_cast<size_t>(total_pixels); ++i) {
        total_dead += dead_mask[i];
    }

    ITKBinHeader hdr;
    std::memcpy(hdr.magic, ITK_BIN_MAGIC, 8);
    hdr.n_cols            = n_cols;
    hdr.n_rows            = n_rows;
    hdr.n_charges         = n_charges;
    hdr.flags             = flags;
    hdr.total_dead_pixels = total_dead;
    hdr.reserved          = 0u;

    const std::string out_str(outBinPath);
    const std::string tmp_path = out_str + ".tmp";
    std::ofstream ofs(tmp_path.c_str(), std::ios::binary | std::ios::trunc);
    if (!ofs) {
        std::cerr << "ERROR: Failed to open output file: " << tmp_path << "\n";
        return;
    }

    ofs.write(reinterpret_cast<const char*>(&hdr), static_cast<std::streamsize>(sizeof(ITKBinHeader)));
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
    ofs.flush();
    ofs.close();

    std::remove(outBinPath);
    std::rename(tmp_path.c_str(), outBinPath);

    const auto t1 = std::chrono::steady_clock::now();
    const double elapsed_ms =
        std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(t1 - t0).count();

    std::cout << "[extract_root_to_cache] Wrote " << outBinPath
              << " (" << n_entries << " entries, " << n_charges
              << " charges, dead=" << total_dead
              << ", plateau_compressed=" << ((flags & ITK_FLAG_PLATEAU_COMPRESSED) ? 1 : 0)
              << ", elapsed=" << elapsed_ms << " ms)\n";
}
