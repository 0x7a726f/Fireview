// ============================================================================
// ATLAS ITkPixV2 (RD53C) — Pure Native C++17 Mathematical Verification Suite
// Tests synthetic exact-math ground truth (mean, population std, odd/even
// medians, 160-bin histograms, ZOH vs Raw, pixel deltas & z-scores, zero-fit
// macro export) AND optional real Scc7/Scc46 dataset benchmarks if present.
// ============================================================================

#include "itk_core.hpp"
#include "../engine/itk_bin_format.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_assertions = 0;

void check_true(bool cond, const char* msg) {
    ++g_assertions;
    if (!cond) {
        ++g_failures;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

void check_near(double got, double expected, double tol, const char* msg) {
    ++g_assertions;
    if (!std::isfinite(got) || std::fabs(got - expected) > tol) {
        ++g_failures;
        std::cerr << "[FAIL] " << msg << " (got=" << got << ", expected=" << expected
                  << ", diff=" << std::fabs(got - expected) << ")\n";
    }
}

bool write_synthetic_itkbin(const std::string& path) {
    const uint32_t n_cols = 4;
    const uint32_t n_rows = 4;
    const uint32_t n_charges = 3;
    const size_t npix = static_cast<size_t>(n_cols) * static_cast<size_t>(n_rows);
    const float qnan = std::numeric_limits<float>::quiet_NaN();

    const double charges[3] = {1000.0, 6000.0, 12000.0};
    std::vector<float> zoh(n_charges * npix, 0.0f);
    std::vector<float> raw(n_charges * npix, qnan);
    std::vector<float> least(npix, qnan);
    std::vector<uint8_t> dead(npix, 0u);

    // Pixel (0,0): active, raw omitted at charge 2 (plateau held at 6.0)
    // Pixel (0,1): active [2.0, 8.0, 10.0]
    // Pixel (0,2): active [4.0, 4.0, 12.0]
    // Pixel (0,3): dead across all pulses (0.0 in ZOH, 0.0 at Q=1000 raw, NaN later)
    // Remaining cols 1..3: active [1.0, 7.0, 11.0]
    for (uint32_t c = 0; c < n_cols; ++c) {
        for (uint32_t r = 0; r < n_rows; ++r) {
            const size_t p = static_cast<size_t>(c) * n_rows + r;
            if (c == 0 && r == 0) {
                zoh[0 * npix + p] = 2.0f; raw[0 * npix + p] = 2.0f;
                zoh[1 * npix + p] = 6.0f; raw[1 * npix + p] = 6.0f;
                zoh[2 * npix + p] = 6.0f; raw[2 * npix + p] = qnan; // ZOH hold
                least[p] = 1000.0f;
            } else if (c == 0 && r == 1) {
                zoh[0 * npix + p] = 2.0f;  raw[0 * npix + p] = 2.0f;
                zoh[1 * npix + p] = 8.0f;  raw[1 * npix + p] = 8.0f;
                zoh[2 * npix + p] = 10.0f; raw[2 * npix + p] = 10.0f;
                least[p] = 1000.0f;
            } else if (c == 0 && r == 2) {
                zoh[0 * npix + p] = 4.0f;  raw[0 * npix + p] = 4.0f;
                zoh[1 * npix + p] = 4.0f;  raw[1 * npix + p] = 4.0f;
                zoh[2 * npix + p] = 12.0f; raw[2 * npix + p] = 12.0f;
                least[p] = 1000.0f;
            } else if (c == 0 && r == 3) {
                zoh[0 * npix + p] = 0.0f; raw[0 * npix + p] = 0.0f;
                zoh[1 * npix + p] = 0.0f; raw[1 * npix + p] = qnan;
                zoh[2 * npix + p] = 0.0f; raw[2 * npix + p] = qnan;
                dead[p] = 1u;
                least[p] = qnan;
            } else {
                zoh[0 * npix + p] = 1.0f;  raw[0 * npix + p] = 1.0f;
                zoh[1 * npix + p] = 7.0f;  raw[1 * npix + p] = 7.0f;
                zoh[2 * npix + p] = 11.0f; raw[2 * npix + p] = 11.0f;
                least[p] = 1000.0f;
            }
        }
    }

    ITKBinHeader hdr{};
    std::memcpy(hdr.magic, ITK_BIN_MAGIC, 8);
    hdr.n_cols = n_cols;
    hdr.n_rows = n_rows;
    hdr.n_charges = n_charges;
    hdr.flags = ITK_FLAG_PLATEAU_COMPRESSED;
    hdr.total_dead_pixels = 1;
    hdr.reserved = 0;

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    out.write(reinterpret_cast<const char*>(charges), sizeof(charges));
    out.write(reinterpret_cast<const char*>(zoh.data()), static_cast<std::streamsize>(zoh.size() * sizeof(float)));
    out.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size() * sizeof(float)));
    out.write(reinterpret_cast<const char*>(least.data()), static_cast<std::streamsize>(least.size() * sizeof(float)));
    out.write(reinterpret_cast<const char*>(dead.data()), static_cast<std::streamsize>(dead.size()));
    return out.good();
}

void test_synthetic_exact_math() {
    const std::string tmp_path = "build/test_synth_exact.itkbin";
    check_true(write_synthetic_itkbin(tmp_path), "Write synthetic .itkbin");

    itk::ITKDataset ds;
    std::string err;
    check_true(ds.load(tmp_path, false, err), "Load synthetic .itkbin");
    check_true(ds.info().n_cols == 4 && ds.info().n_rows == 4, "Synthetic geometry 4x4");
    check_true(ds.info().total_dead_pixels == 1, "Synthetic dead count == 1");
    check_true(ds.dead_pixels().size() == 1 && ds.dead_pixels()[0].col == 0 && ds.dead_pixels()[0].row == 3,
               "Synthetic dead pixel at (0, 3)");

    // Region A: col 0, rows 0..3 -> at Q=6000 (idx 1): ZOH values [6, 8, 4, 0]
    // Active only: [4, 6, 8] -> mean=6.0, median=6.0, std=sqrt(8/3)
    // Include zero: [0, 4, 6, 8] -> mean=4.5, median=5.0 (even N!), std=sqrt((20.25+0.25+2.25+12.25)/4)=sqrt(8.75)
    itk::RegionDef regA;
    regA.id = 1; regA.name = "Col0"; regA.col_min = 0; regA.col_max = 0; regA.row_min = 0; regA.row_max = 3;
    itk::RegionDef regB;
    regB.id = 2; regB.name = "Cols1_3"; regB.col_min = 1; regB.col_max = 3; regB.row_min = 0; regB.row_max = 3;

    auto res_act = ds.compare_regions({regA, regB}, {1, 2}, itk::DataMode::ZOH, false);
    const auto& sA_act = res_act.regions[0].at_charges[0].summary;
    check_near(sA_act.mean, 6.0, 1e-12, "Col0 ZOH active mean @6000");
    check_near(sA_act.median, 6.0, 1e-12, "Col0 ZOH active odd median @6000");
    check_near(sA_act.std_dev, std::sqrt(8.0 / 3.0), 1e-12, "Col0 ZOH active population std @6000");
    check_true(sA_act.active_count == 3 && sA_act.zero_count == 1 && sA_act.missing_count == 0, "Col0 ZOH counts");

    // Histogram density integral == 1.0
    double integral = 0.0;
    for (double d : res_act.regions[0].at_charges[0].hist_density) integral += d * itk::HIST_WIDTH;
    check_near(integral, 1.0, 1e-12, "Histogram density integral == 1.0");

    // Pairwise delta B - A = 7.0 - 6.0 = 1.0, ratio = 7/6
    check_true(res_act.pairwise.size() == 2, "Pairwise count == 2 charges");
    check_near(res_act.pairwise[0].delta, 1.0, 1e-12, "Pairwise delta @6000");
    check_near(res_act.pairwise[0].ratio, 7.0 / 6.0, 1e-12, "Pairwise ratio @6000");

    // Even-N median test (include_zero=true -> [0, 4, 6, 8], median = 5.0)
    auto res_all = ds.compare_regions({regA}, {1}, itk::DataMode::ZOH, true);
    const auto& sA_all = res_all.regions[0].at_charges[0].summary;
    check_near(sA_all.mean, 4.5, 1e-12, "Col0 ZOH include_zero mean");
    check_near(sA_all.median, 5.0, 1e-12, "Col0 ZOH include_zero even-N median");
    check_near(sA_all.std_dev, std::sqrt(8.75), 1e-12, "Col0 ZOH include_zero population std");

    // Raw mode @ Q=12000 (idx 2): pixel (0,0) is NaN (missing), (0,1)=10, (0,2)=12, (0,3)=NaN
    auto res_raw = ds.compare_regions({regA}, {2}, itk::DataMode::Raw, false);
    const auto& sA_raw = res_raw.regions[0].at_charges[0].summary;
    check_true(sA_raw.active_count == 2 && sA_raw.missing_count == 2, "Col0 Raw @12000 counts");
    check_near(sA_raw.mean, 11.0, 1e-12, "Col0 Raw @12000 mean");
    check_near(sA_raw.median, 11.0, 1e-12, "Col0 Raw @12000 even-N median");

    // Specific pixel inspection: (0,1) @ Q=6000 -> tot=8.0 vs Col0 (mean=6, std=sqrt(8/3))
    itk::PixelPin pin{}; pin.col = 0; pin.row = 1; pin.pix_id = 1;
    auto pix_rep = ds.inspect_pixels({pin}, {1, 2}, {regA}, itk::DataMode::ZOH, false);
    check_true(pix_rep.size() == 1, "Pixel report count == 1");
    check_near(pix_rep[0].at_charges[0].tot, 8.0, 1e-12, "Pin (0,1) ToT @6000");
    check_near(pix_rep[0].at_charges[0].vs_regions[0].delta, 2.0, 1e-12, "Pin (0,1) delta vs Col0");
    check_near(pix_rep[0].at_charges[0].vs_regions[0].zscore, 2.0 / std::sqrt(8.0 / 3.0), 1e-12, "Pin (0,1) zscore");

    // Zero-fit check on exported CERN ROOT macro
    std::string macro = ds.generate_root_macro({1}, {regA, regB}, {pin}, itk::DataMode::ZOH);
    check_true(!macro.empty(), "Exported ROOT macro non-empty");
    check_true(macro.find("TF1") == std::string::npos && macro.find("->Fit(") == std::string::npos,
               "Exported ROOT macro has ZERO fit functions");

    ds.close();
    std::remove(tmp_path.c_str());
}

void test_real_benchmarks_if_cached() {
    // Check Scc7 and Scc46 if present in parent workspace
    const std::string scc7 = "../pixel_calib_scc7_7tot_6000e_1500Th.root";
    const std::string scc46 = "../pixel_calib_scc46_7tot_6000e_1500Th.root";

    itk::ITKDataset ds;
    std::string err;
    if (ds.load(scc7, false, err)) {
        check_true(ds.info().total_dead_pixels == 15, "Scc7 dead pixels == 15");
        auto raw6 = ds.compute_chip_summary(16, itk::DataMode::Raw, false);
        check_true(raw6.summary.active_count == 135357, "Scc7 Raw @6000 active == 135357");
        check_near(raw6.summary.mean, 6.694716, 1e-4, "Scc7 Raw @6000 mean == 6.69472");
        auto zoh6 = ds.compute_chip_summary(16, itk::DataMode::ZOH, false);
        check_true(zoh6.summary.active_count == 153585, "Scc7 ZOH @6000 active == 153585");
        check_near(zoh6.summary.mean, 6.575733, 1e-4, "Scc7 ZOH @6000 mean == 6.5757");
        std::cout << "[INFO] Verified real Scc7 benchmarks (" << ds.info().load_time_ms << " ms mmap)\n";
        ds.close();
    }
    if (ds.load(scc46, false, err)) {
        check_true(ds.info().total_dead_pixels == 3615, "Scc46 dead pixels == 3615");
        auto act6 = ds.compute_chip_summary(16, itk::DataMode::ZOH, false);
        check_true(act6.summary.active_count == 147866 && act6.summary.zero_count == 5734, "Scc46 @6000 counts");
        check_near(act6.summary.mean, 6.967844, 1e-4, "Scc46 @6000 active mean == 6.9678");
        auto all6 = ds.compute_chip_summary(16, itk::DataMode::ZOH, true);
        check_near(all6.summary.mean, 6.707730, 1e-4, "Scc46 @6000 all-pixel mean == 6.7077");
        std::cout << "[INFO] Verified real Scc46 benchmarks (" << ds.info().load_time_ms << " ms mmap)\n";
        ds.close();
    }
}

} // namespace

int main() {
    test_synthetic_exact_math();
    test_real_benchmarks_if_cached();
    std::cout << "\n[ITK_TestCore] Assertions: " << g_assertions << " | Failures: " << g_failures << "\n";
    return (g_failures == 0) ? 0 : 1;
}
