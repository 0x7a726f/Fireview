#ifndef ITK_BIN_FORMAT_H
#define ITK_BIN_FORMAT_H

#include <cstddef>
#include <cstdint>
#include <cstring>

#ifdef __cplusplus
extern "C" {
#endif

static const char     ITK_BIN_MAGIC[8]            = {'I', 'T', 'K', 'B', 'I', 'N', '0', '1'};
static const uint32_t ITK_DEFAULT_COLS            = 400u;
static const uint32_t ITK_DEFAULT_ROWS            = 384u;
static const uint32_t ITK_DEFAULT_TOTAL_PIXELS    = 153600u;
static const uint32_t ITK_FLAG_PLATEAU_COMPRESSED = 1u;
static const uint64_t ITK_HEADER_SIZE             = 32ULL;

/*
 * Packed little-endian binary cache header (.itkbin v1).
 *
 * Contiguous file layout (all little-endian):
 *   Offset  0                         : ITKBinHeader (32 bytes)
 *   Offset 32                         : double  charges[n_charges]
 *   Offset 32 + 8*n_charges           : float   tot_zoh[n_charges][n_cols][n_rows]
 *   Offset + 4*n_charges*n_cols*n_rows: float   tot_raw[n_charges][n_cols][n_rows]
 *   Offset + 4*n_charges*n_cols*n_rows: float   least_charge[n_cols][n_rows]
 *   Offset + 4*n_cols*n_rows          : uint8_t dead_mask[n_cols][n_rows]
 *
 * Pixel ordering (ATLAS ITkPixV2 / RD53C column-first ROOT convention):
 *   pixID = col * n_rows + row  (col in 0..399, row in 0..383)
 */
#if defined(_MSC_VER)
#pragma pack(push, 1)
#endif
struct
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((packed))
#endif
    ITKBinHeader {
    char     magic[8];
    uint32_t n_cols;
    uint32_t n_rows;
    uint32_t n_charges;
    uint32_t flags;
    uint32_t total_dead_pixels;
    uint32_t reserved;
};
#if defined(_MSC_VER)
#pragma pack(pop)
#endif

#ifdef __cplusplus
static_assert(sizeof(ITKBinHeader) == 32, "ITKBinHeader must be exactly 32 bytes");
#endif

static inline uint64_t itk_total_pixels(uint32_t n_cols, uint32_t n_rows) {
    return static_cast<uint64_t>(n_cols) * static_cast<uint64_t>(n_rows);
}

static inline uint64_t itk_offset_charges(void) {
    return ITK_HEADER_SIZE;
}

static inline uint64_t itk_offset_tot_zoh(uint32_t n_charges) {
    return ITK_HEADER_SIZE + static_cast<uint64_t>(n_charges) * sizeof(double);
}

static inline uint64_t itk_cube_bytes(uint32_t n_cols, uint32_t n_rows, uint32_t n_charges) {
    return static_cast<uint64_t>(n_charges) * itk_total_pixels(n_cols, n_rows) * sizeof(float);
}

static inline uint64_t itk_offset_tot_raw(uint32_t n_cols, uint32_t n_rows, uint32_t n_charges) {
    return itk_offset_tot_zoh(n_charges) + itk_cube_bytes(n_cols, n_rows, n_charges);
}

static inline uint64_t itk_offset_least_charge(uint32_t n_cols, uint32_t n_rows, uint32_t n_charges) {
    return itk_offset_tot_raw(n_cols, n_rows, n_charges) + itk_cube_bytes(n_cols, n_rows, n_charges);
}

static inline uint64_t itk_offset_dead_mask(uint32_t n_cols, uint32_t n_rows, uint32_t n_charges) {
    return itk_offset_least_charge(n_cols, n_rows, n_charges) +
           itk_total_pixels(n_cols, n_rows) * sizeof(float);
}

static inline uint64_t itk_total_file_size(uint32_t n_cols, uint32_t n_rows, uint32_t n_charges) {
    return itk_offset_dead_mask(n_cols, n_rows, n_charges) +
           itk_total_pixels(n_cols, n_rows) * sizeof(uint8_t);
}

static inline uint64_t itk_pix_index(uint32_t col, uint32_t row, uint32_t n_rows) {
    return static_cast<uint64_t>(col) * static_cast<uint64_t>(n_rows) + static_cast<uint64_t>(row);
}

static inline uint64_t itk_voxel_index(
    uint32_t charge_idx, uint32_t col, uint32_t row, uint32_t n_cols, uint32_t n_rows) {
    return (static_cast<uint64_t>(charge_idx) * static_cast<uint64_t>(n_cols) +
            static_cast<uint64_t>(col)) *
               static_cast<uint64_t>(n_rows) +
           static_cast<uint64_t>(row);
}

static inline int itk_validate_header(const ITKBinHeader* hdr, uint64_t actual_file_size) {
    if (!hdr) return 0;
    if (std::memcmp(hdr->magic, ITK_BIN_MAGIC, 8) != 0) return 0;
    if (hdr->n_cols == 0u || hdr->n_rows == 0u || hdr->n_charges == 0u) return 0;
    if (hdr->n_cols > 4096u || hdr->n_rows > 4096u || hdr->n_charges > 100000u) return 0;
    if (hdr->total_dead_pixels > itk_total_pixels(hdr->n_cols, hdr->n_rows)) return 0;
    if (actual_file_size != itk_total_file_size(hdr->n_cols, hdr->n_rows, hdr->n_charges)) return 0;
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* ITK_BIN_FORMAT_H */
