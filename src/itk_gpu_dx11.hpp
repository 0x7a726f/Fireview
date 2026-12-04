#pragma once

#ifdef _WIN32

#include "itk_core.hpp"
#include "itk_colormaps.hpp"
#include "imgui.h"

#include <d3d11.h>
#include <cstdint>
#include <string>

namespace itk {

struct GpuMapParams {
    int layer = 0;          // 0 = ToT, 1 = LeastCharge, 2 = DeadPixels
    int charge_idx = 0;
    DataMode data_mode = DataMode::ZOH;
    ColormapId colormap = ColormapId::Viridis;
    bool include_zero = false;
    bool swap_axes = false;
    bool fixed_scale = true;
    bool dark_mode = true;
    int ref_col = -1;       // -1 = disabled; >= 0 highlights reference column on DeadPixels layer
};

struct GpuMapResult {
    bool ok = false;
    ImTextureID tex_id = (ImTextureID)0;
    int width = 0;
    int height = 0;
    float vmin = 0.0f;
    float vmax = 15.0f;
    double dispatch_ms = 0.0;
};

// DirectX 11 Compute Shader 5.0 GPU Accelerator for Fireview.
// Keeps the full 400x384xN dataset cubes and all colormap LUTs resident in GPU VRAM.
// Performs parallel GPU min/max reduction + 2D chip map colorization directly into
// an RWTexture2D bound to Dear ImGui with zero CPU pixel work and zero per-frame PCIe uploads.
class DX11GpuEngine {
public:
    DX11GpuEngine() = default;
    ~DX11GpuEngine() { shutdown(); }

    DX11GpuEngine(const DX11GpuEngine&) = delete;
    DX11GpuEngine& operator=(const DX11GpuEngine&) = delete;

    bool init(ID3D11Device* device, ID3D11DeviceContext* ctx);
    void shutdown();

    bool is_available() const { return ready_; }
    bool has_dataset() const { return ready_ && dataset_uploaded_; }
    const std::string& adapter_name() const { return adapter_name_; }
    double last_dispatch_ms() const { return last_dispatch_ms_; }

    // Upload the loaded ITKDataset's ZOH/Raw cubes, least-charge map, and dead mask to GPU VRAM once.
    bool upload_dataset(const ITKDataset& ds);
    void release_dataset();

    // Execute GPU compute shaders to produce the colorized chip texture directly in VRAM.
    GpuMapResult render_chip_map(const GpuMapParams& params);

private:
    bool ensure_output_texture(int w, int h);
    bool run_gpu_minmax(int source_kind, int charge_idx, bool include_zero, float& out_min, float& out_max);

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    bool ready_ = false;
    bool dataset_uploaded_ = false;
    std::string adapter_name_;
    double last_dispatch_ms_ = 0.0;

    // Compiled CS 5.0 compute shaders
    ID3D11ComputeShader* cs_colorize_ = nullptr;
    ID3D11ComputeShader* cs_minmax_pass1_ = nullptr;
    ID3D11ComputeShader* cs_minmax_pass2_ = nullptr;

    // Constant buffers
    ID3D11Buffer* cb_colorize_ = nullptr;
    ID3D11Buffer* cb_minmax_ = nullptr;

    // Static colormap LUT buffer (5 * 256 packed RGBA uint32)
    ID3D11Buffer* lut_buf_ = nullptr;
    ID3D11ShaderResourceView* lut_srv_ = nullptr;

    // Dataset VRAM buffers (uploaded once per file load)
    ID3D11Buffer* zoh_buf_ = nullptr;
    ID3D11ShaderResourceView* zoh_srv_ = nullptr;
    ID3D11Buffer* raw_buf_ = nullptr;
    ID3D11ShaderResourceView* raw_srv_ = nullptr;
    ID3D11Buffer* least_buf_ = nullptr;
    ID3D11ShaderResourceView* least_srv_ = nullptr;
    ID3D11Buffer* dead_buf_ = nullptr;
    ID3D11ShaderResourceView* dead_srv_ = nullptr;

    int n_cols_ = 0;
    int n_rows_ = 0;
    int total_pixels_ = 0;
    int n_charges_ = 0;
    float max_charge_ = 30000.0f;

    // GPU min/max reduction scratch + 8-byte staging readback
    static constexpr int kMaxReduceGroups = 1024;
    ID3D11Buffer* reduce_part_buf_ = nullptr;
    ID3D11UnorderedAccessView* reduce_part_uav_ = nullptr;
    ID3D11ShaderResourceView* reduce_part_srv_ = nullptr;
    ID3D11Buffer* reduce_final_buf_ = nullptr;
    ID3D11UnorderedAccessView* reduce_final_uav_ = nullptr;
    ID3D11Buffer* reduce_staging_buf_ = nullptr;

    // GPU output 2D texture (UAV for compute write + SRV for ImGui::Image read)
    ID3D11Texture2D* out_tex_ = nullptr;
    ID3D11UnorderedAccessView* out_uav_ = nullptr;
    ID3D11ShaderResourceView* out_srv_ = nullptr;
    int out_w_ = 0;
    int out_h_ = 0;
};

} // namespace itk

#endif // _WIN32
