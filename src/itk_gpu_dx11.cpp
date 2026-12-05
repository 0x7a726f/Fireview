#ifdef _WIN32

#define NOMINMAX
#include "itk_gpu_dx11.hpp"

#include <d3dcompiler.h>
#include <dxgi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace itk {

namespace {

template <typename T>
inline void safe_release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

struct alignas(16) ColorizeCB {
    uint32_t n_cols;
    uint32_t n_rows;
    uint32_t tex_w;
    uint32_t tex_h;

    uint32_t layer;        // 0=ToT, 1=LeastCharge, 2=DeadPixels
    uint32_t use_raw;      // 0=ZOH, 1=Raw
    uint32_t slice_offset; // charge_idx * total_pixels
    uint32_t cmap_offset;  // colormap_id * 256

    uint32_t include_zero;
    uint32_t swap_axes;
    float    vmin;
    float    inv_span;

    uint32_t col_nan;
    uint32_t col_zero;
    uint32_t col_dead;
    uint32_t bg_base;

    uint32_t bg_grid;
    uint32_t bg_ref;
    uint32_t ref_col;
    uint32_t pad1;
};

struct alignas(16) MinMaxCB {
    uint32_t count;
    uint32_t slice_offset;
    uint32_t include_zero;
    uint32_t grid_stride;
};

static const char* kHlslColorize = R"HLSL(
cbuffer ColorizeParams : register(b0) {
    uint n_cols;
    uint n_rows;
    uint tex_w;
    uint tex_h;

    uint layer;
    uint use_raw;
    uint slice_offset;
    uint cmap_offset;

    uint include_zero;
    uint swap_axes;
    float vmin;
    float inv_span;

    uint col_nan;
    uint col_zero;
    uint col_dead;
    uint bg_base;

    uint bg_grid;
    uint bg_ref;
    uint ref_col;
    uint pad1;
};

StructuredBuffer<float> g_zoh   : register(t0);
StructuredBuffer<float> g_raw   : register(t1);
StructuredBuffer<float> g_least : register(t2);
StructuredBuffer<uint>  g_dead  : register(t3);
StructuredBuffer<uint>  g_lut   : register(t4);

RWTexture2D<unorm float4> g_out : register(u0);

float4 unpack_rgba(uint packed) {
    return float4(
        (float)(packed & 0xFFu) * (1.0f / 255.0f),
        (float)((packed >> 8u) & 0xFFu) * (1.0f / 255.0f),
        (float)((packed >> 16u) & 0xFFu) * (1.0f / 255.0f),
        (float)((packed >> 24u) & 0xFFu) * (1.0f / 255.0f)
    );
}

[numthreads(16, 16, 1)]
void main(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= tex_w || dtid.y >= tex_h) return;

    uint tx = dtid.x;
    uint ty = dtid.y;
    uint col = (swap_axes != 0u) ? tx : (n_cols - 1u - ty);
    uint row = (swap_axes != 0u) ? (n_rows - 1u - ty) : tx;
    uint pid = col * n_rows + row;

    uint px = col_nan;

    if (layer == 0u) {
        float v = (use_raw != 0u) ? g_raw[slice_offset + pid] : g_zoh[slice_offset + pid];
        if (!isnan(v) && !isinf(v)) {
            if ((include_zero == 0u && v <= 0.0f) || v < 0.0f) {
                px = col_zero;
            } else {
                float t = saturate((v - vmin) * inv_span);
                int idx = clamp((int)floor(t * 255.0f + 0.5f), 0, 255);
                px = g_lut[cmap_offset + (uint)idx];
            }
        }
    } else if (layer == 1u) {
        float v = g_least[pid];
        px = col_dead;
        if (!isnan(v) && !isinf(v) && v >= 0.0f) {
            float t = saturate((v - vmin) * inv_span);
            int idx = clamp((int)floor(t * 255.0f + 0.5f), 0, 255);
            px = g_lut[cmap_offset + (uint)idx];
        }
    } else {
        uint word = g_dead[pid >> 2u];
        uint is_dead = (word >> ((pid & 3u) * 8u)) & 0xFFu;
        px = bg_base;
        if (is_dead != 0u) {
            px = col_dead;
        } else if (ref_col != 0xFFFFFFFFu && col == ref_col) {
            px = bg_ref;
        } else if ((col % 50u) == 0u || (row % 48u) == 0u) {
            px = bg_grid;
        }
    }

    g_out[uint2(tx, ty)] = unpack_rgba(px);
}
)HLSL";

static const char* kHlslMinMaxPass1 = R"HLSL(
cbuffer MinMaxParams : register(b0) {
    uint count;
    uint slice_offset;
    uint include_zero;
    uint grid_stride;
};

StructuredBuffer<float> g_src : register(t0);
RWStructuredBuffer<float2> g_partial : register(u0);

groupshared float s_min[256];
groupshared float s_max[256];

[numthreads(256, 1, 1)]
void main(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, uint3 dtid : SV_DispatchThreadID) {
    const float kPosInf = 3.402823466e+38f;
    const float kNegInf = -3.402823466e+38f;
    float lo = kPosInf;
    float hi = kNegInf;

    uint stride = max(grid_stride, 256u);
    for (uint idx = dtid.x; idx < count; idx += stride) {
        float v = g_src[slice_offset + idx];
        if (!isnan(v) && !isinf(v) && ((include_zero != 0u && v >= 0.0f) || v > 0.0f)) {
            lo = min(lo, v);
            hi = max(hi, v);
        }
    }

    uint tid = gtid.x;
    s_min[tid] = lo;
    s_max[tid] = hi;
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint s = 128u; s > 0u; s >>= 1u) {
        if (tid < s) {
            s_min[tid] = min(s_min[tid], s_min[tid + s]);
            s_max[tid] = max(s_max[tid], s_max[tid + s]);
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (tid == 0u) {
        g_partial[gid.x] = float2(s_min[0], s_max[0]);
    }
}
)HLSL";

static const char* kHlslMinMaxPass2 = R"HLSL(
cbuffer MinMaxParams : register(b0) {
    uint count;
    uint slice_offset;
    uint include_zero;
    uint pad0;
};

StructuredBuffer<float2> g_partial : register(t0);
RWStructuredBuffer<float2> g_final : register(u0);

groupshared float s_min[256];
groupshared float s_max[256];

[numthreads(256, 1, 1)]
void main(uint3 gtid : SV_GroupThreadID) {
    const float kPosInf = 3.402823466e+38f;
    const float kNegInf = -3.402823466e+38f;
    float lo = kPosInf;
    float hi = kNegInf;

    uint tid = gtid.x;
    for (uint i = tid; i < count; i += 256u) {
        float2 mm = g_partial[i];
        lo = min(lo, mm.x);
        hi = max(hi, mm.y);
    }

    s_min[tid] = lo;
    s_max[tid] = hi;
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint s = 128u; s > 0u; s >>= 1u) {
        if (tid < s) {
            s_min[tid] = min(s_min[tid], s_min[tid + s]);
            s_max[tid] = max(s_max[tid], s_max[tid + s]);
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (tid == 0u) {
        g_final[0] = float2(s_min[0], s_max[0]);
    }
}
)HLSL";

bool compile_cs(ID3D11Device* device, const char* src, ID3D11ComputeShader** out_cs) {
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(
        src, std::strlen(src), nullptr, nullptr, nullptr,
        "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS, 0,
        &blob, &err);
    safe_release(err);
    if (FAILED(hr) || !blob) {
        safe_release(blob);
        return false;
    }
    hr = device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out_cs);
    safe_release(blob);
    return SUCCEEDED(hr) && (*out_cs != nullptr);
}

bool create_structured_srv(ID3D11Device* device,
                           const void* data,
                           size_t elem_size,
                           size_t elem_count,
                           ID3D11Buffer** out_buf,
                           ID3D11ShaderResourceView** out_srv) {
    if (!device || !data || elem_count == 0) return false;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = static_cast<UINT>(elem_size * elem_count);
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = static_cast<UINT>(elem_size);

    D3D11_SUBRESOURCE_DATA init = {};
    init.pSysMem = data;

    if (FAILED(device->CreateBuffer(&bd, &init, out_buf)) || !(*out_buf)) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_UNKNOWN;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0;
    sd.Buffer.NumElements = static_cast<UINT>(elem_count);

    if (FAILED(device->CreateShaderResourceView(*out_buf, &sd, out_srv)) || !(*out_srv)) {
        safe_release(*out_buf);
        return false;
    }
    return true;
}

std::string query_dxgi_adapter_name(ID3D11Device* device) {
    if (!device) return "DX11 GPU";
    IDXGIDevice* dxgi_dev = nullptr;
    if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev))) || !dxgi_dev) {
        return "DX11 GPU";
    }
    IDXGIAdapter* adapter = nullptr;
    std::string name = "DX11 GPU";
    if (SUCCEEDED(dxgi_dev->GetAdapter(&adapter)) && adapter) {
        DXGI_ADAPTER_DESC desc = {};
        if (SUCCEEDED(adapter->GetDesc(&desc))) {
            char buf[256] = {};
            int len = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, buf, sizeof(buf), nullptr, nullptr);
            if (len > 1) name = buf;
        }
        adapter->Release();
    }
    dxgi_dev->Release();
    return name;
}

} // namespace

bool DX11GpuEngine::init(ID3D11Device* device, ID3D11DeviceContext* ctx) {
    shutdown();
    if (!device || !ctx) return false;
    if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return false;

    device_ = device;
    ctx_ = ctx;
    adapter_name_ = query_dxgi_adapter_name(device);

    if (!compile_cs(device_, kHlslColorize, &cs_colorize_) ||
        !compile_cs(device_, kHlslMinMaxPass1, &cs_minmax_pass1_) ||
        !compile_cs(device_, kHlslMinMaxPass2, &cs_minmax_pass2_)) {
        shutdown();
        return false;
    }

    // Constant buffers
    {
        D3D11_BUFFER_DESC cbd = {};
        cbd.ByteWidth = sizeof(ColorizeCB);
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateBuffer(&cbd, nullptr, &cb_colorize_))) {
            shutdown();
            return false;
        }
        cbd.ByteWidth = sizeof(MinMaxCB);
        if (FAILED(device_->CreateBuffer(&cbd, nullptr, &cb_minmax_))) {
            shutdown();
            return false;
        }
    }

    // Upload all 5 colormap LUTs (5 x 256 packed RGBA8 uint32) once
    {
        std::vector<uint32_t> luts(5u * 256u);
        for (int cm = 0; cm < 5; ++cm) {
            const ColormapLUT& lut = get_colormap_lut(static_cast<ColormapId>(cm));
            std::memcpy(luts.data() + static_cast<size_t>(cm) * 256u, lut.rgba, 256u * sizeof(uint32_t));
        }
        if (!create_structured_srv(device_, luts.data(), sizeof(uint32_t), luts.size(), &lut_buf_, &lut_srv_)) {
            shutdown();
            return false;
        }
    }

    // Reduction scratch buffers (float2[kMaxReduceGroups] + float2[1] + staging float2[1])
    {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = static_cast<UINT>(sizeof(float) * 2u * static_cast<size_t>(kMaxReduceGroups));
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = sizeof(float) * 2u;
        if (FAILED(device_->CreateBuffer(&bd, nullptr, &reduce_part_buf_))) {
            shutdown();
            return false;
        }

        D3D11_UNORDERED_ACCESS_VIEW_DESC uavd = {};
        uavd.Format = DXGI_FORMAT_UNKNOWN;
        uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uavd.Buffer.FirstElement = 0;
        uavd.Buffer.NumElements = static_cast<UINT>(kMaxReduceGroups);
        if (FAILED(device_->CreateUnorderedAccessView(reduce_part_buf_, &uavd, &reduce_part_uav_))) {
            shutdown();
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC srvd = {};
        srvd.Format = DXGI_FORMAT_UNKNOWN;
        srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        srvd.Buffer.FirstElement = 0;
        srvd.Buffer.NumElements = static_cast<UINT>(kMaxReduceGroups);
        if (FAILED(device_->CreateShaderResourceView(reduce_part_buf_, &srvd, &reduce_part_srv_))) {
            shutdown();
            return false;
        }

        bd.ByteWidth = sizeof(float) * 2u;
        bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device_->CreateBuffer(&bd, nullptr, &reduce_final_buf_))) {
            shutdown();
            return false;
        }
        uavd.Buffer.NumElements = 1u;
        if (FAILED(device_->CreateUnorderedAccessView(reduce_final_buf_, &uavd, &reduce_final_uav_))) {
            shutdown();
            return false;
        }

        D3D11_BUFFER_DESC sbd = {};
        sbd.ByteWidth = sizeof(float) * 2u;
        sbd.Usage = D3D11_USAGE_STAGING;
        sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateBuffer(&sbd, nullptr, &reduce_staging_buf_))) {
            shutdown();
            return false;
        }
    }

    ready_ = true;
    return true;
}

void DX11GpuEngine::release_dataset() {
    safe_release(zoh_srv_);
    safe_release(zoh_buf_);
    safe_release(raw_srv_);
    safe_release(raw_buf_);
    safe_release(least_srv_);
    safe_release(least_buf_);
    safe_release(dead_srv_);
    safe_release(dead_buf_);
    dataset_uploaded_ = false;
    n_cols_ = 0;
    n_rows_ = 0;
    total_pixels_ = 0;
    n_charges_ = 0;
}

void DX11GpuEngine::shutdown() {
    release_dataset();
    safe_release(out_srv_);
    safe_release(out_uav_);
    safe_release(out_tex_);
    out_w_ = 0;
    out_h_ = 0;

    safe_release(reduce_staging_buf_);
    safe_release(reduce_final_uav_);
    safe_release(reduce_final_buf_);
    safe_release(reduce_part_srv_);
    safe_release(reduce_part_uav_);
    safe_release(reduce_part_buf_);

    safe_release(lut_srv_);
    safe_release(lut_buf_);
    safe_release(cb_minmax_);
    safe_release(cb_colorize_);
    safe_release(cs_minmax_pass2_);
    safe_release(cs_minmax_pass1_);
    safe_release(cs_colorize_);

    device_ = nullptr;
    ctx_ = nullptr;
    ready_ = false;
}

bool DX11GpuEngine::upload_dataset(const ITKDataset& ds) {
    release_dataset();
    if (!ready_ || !ds.is_loaded()) return false;

    const auto& info = ds.info();
    if (info.n_cols <= 0 || info.n_rows <= 0 || info.n_charges <= 0) return false;

    const size_t total_px = static_cast<size_t>(info.total_pixels);
    const size_t cube_elems = static_cast<size_t>(info.n_charges) * total_px;
    // Stay safely within DX11 structured buffer byte limit (< 2 GiB)
    if (cube_elems == 0u || cube_elems > (static_cast<size_t>(0x7FFFFFFFu) / sizeof(float))) {
        return false;
    }

    const float* zoh_ptr = ds.chip_map_ptr(0, DataMode::ZOH);
    const float* raw_ptr = ds.chip_map_ptr(0, DataMode::Raw);
    const float* least_ptr = ds.least_charge_ptr();
    const uint8_t* dead_ptr = ds.dead_mask_ptr();
    if (!zoh_ptr || !raw_ptr || !least_ptr || !dead_ptr) return false;

    // Pack uint8_t dead_mask into uint32_t words for 4-byte aligned StructuredBuffer<uint>
    const size_t dead_words = (total_px + 3u) / 4u;
    std::vector<uint32_t> dead_packed(dead_words, 0u);
    std::memcpy(dead_packed.data(), dead_ptr, total_px);

    if (!create_structured_srv(device_, zoh_ptr, sizeof(float), cube_elems, &zoh_buf_, &zoh_srv_) ||
        !create_structured_srv(device_, raw_ptr, sizeof(float), cube_elems, &raw_buf_, &raw_srv_) ||
        !create_structured_srv(device_, least_ptr, sizeof(float), total_px, &least_buf_, &least_srv_) ||
        !create_structured_srv(device_, dead_packed.data(), sizeof(uint32_t), dead_words, &dead_buf_, &dead_srv_)) {
        release_dataset();
        return false;
    }

    n_cols_ = info.n_cols;
    n_rows_ = info.n_rows;
    total_pixels_ = info.total_pixels;
    n_charges_ = info.n_charges;
    max_charge_ = info.charges.empty() ? 30000.0f : static_cast<float>(info.charges.back());
    dataset_uploaded_ = true;
    return true;
}

bool DX11GpuEngine::ensure_output_texture(int w, int h) {
    if (out_tex_ && out_w_ == w && out_h_ == h) return true;
    safe_release(out_srv_);
    safe_release(out_uav_);
    safe_release(out_tex_);
    out_w_ = 0;
    out_h_ = 0;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = static_cast<UINT>(w);
    td.Height = static_cast<UINT>(h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    if (FAILED(device_->CreateTexture2D(&td, nullptr, &out_tex_)) || !out_tex_) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd = {};
    srvd.Format = td.Format;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1;
    if (FAILED(device_->CreateShaderResourceView(out_tex_, &srvd, &out_srv_)) || !out_srv_) {
        safe_release(out_tex_);
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavd = {};
    uavd.Format = td.Format;
    uavd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    uavd.Texture2D.MipSlice = 0;
    if (FAILED(device_->CreateUnorderedAccessView(out_tex_, &uavd, &out_uav_)) || !out_uav_) {
        safe_release(out_srv_);
        safe_release(out_tex_);
        return false;
    }

    out_w_ = w;
    out_h_ = h;
    return true;
}

bool DX11GpuEngine::run_gpu_minmax(int source_kind, int charge_idx, bool include_zero,
                                   float& out_min, float& out_max) {
    if (!ready_ || !dataset_uploaded_ || total_pixels_ <= 0) return false;
    const uint32_t needed_groups = (static_cast<uint32_t>(total_pixels_) + 255u) / 256u;
    if (needed_groups == 0u) return false;
    const uint32_t groups = (std::min)(needed_groups, static_cast<uint32_t>(kMaxReduceGroups));

    ID3D11ShaderResourceView* src_srv = nullptr;
    uint32_t slice_off = 0u;
    if (source_kind == 0) {
        src_srv = zoh_srv_;
        slice_off = static_cast<uint32_t>(charge_idx) * static_cast<uint32_t>(total_pixels_);
    } else if (source_kind == 1) {
        src_srv = raw_srv_;
        slice_off = static_cast<uint32_t>(charge_idx) * static_cast<uint32_t>(total_pixels_);
    } else {
        src_srv = least_srv_;
        slice_off = 0u;
    }

    // Pass 1: arbitrary pixel count -> up to kMaxReduceGroups partial float2(min, max) via grid-stride loop
    {
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (FAILED(ctx_->Map(cb_minmax_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
        MinMaxCB cb{};
        cb.count = static_cast<uint32_t>(total_pixels_);
        cb.slice_offset = slice_off;
        cb.include_zero = include_zero ? 1u : 0u;
        cb.grid_stride = groups * 256u;
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        ctx_->Unmap(cb_minmax_, 0);
    }

    ID3D11ShaderResourceView* null_srv = nullptr;
    ID3D11UnorderedAccessView* null_uav = nullptr;

    ctx_->CSSetShader(cs_minmax_pass1_, nullptr, 0);
    ctx_->CSSetConstantBuffers(0, 1, &cb_minmax_);
    ctx_->CSSetShaderResources(0, 1, &src_srv);
    ctx_->CSSetUnorderedAccessViews(0, 1, &reduce_part_uav_, nullptr);
    ctx_->Dispatch(groups, 1, 1);
    ctx_->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
    ctx_->CSSetShaderResources(0, 1, &null_srv);

    // Pass 2: 600 -> 1 final float2(min, max)
    {
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (FAILED(ctx_->Map(cb_minmax_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
        MinMaxCB cb{};
        cb.count = groups;
        cb.slice_offset = 0u;
        cb.include_zero = include_zero ? 1u : 0u;
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        ctx_->Unmap(cb_minmax_, 0);
    }

    ctx_->CSSetShader(cs_minmax_pass2_, nullptr, 0);
    ctx_->CSSetConstantBuffers(0, 1, &cb_minmax_);
    ctx_->CSSetShaderResources(0, 1, &reduce_part_srv_);
    ctx_->CSSetUnorderedAccessViews(0, 1, &reduce_final_uav_, nullptr);
    ctx_->Dispatch(1, 1, 1);
    ctx_->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
    ctx_->CSSetShaderResources(0, 1, &null_srv);

    ctx_->CopyResource(reduce_staging_buf_, reduce_final_buf_);
    D3D11_MAPPED_SUBRESOURCE rmap = {};
    if (FAILED(ctx_->Map(reduce_staging_buf_, 0, D3D11_MAP_READ, 0, &rmap))) return false;
    float mm[2] = {0.0f, 15.0f};
    std::memcpy(mm, rmap.pData, sizeof(mm));
    ctx_->Unmap(reduce_staging_buf_, 0);

    if (mm[0] < 1.0e37f && mm[1] > -1.0e37f && mm[1] > mm[0] + 1e-4f) {
        out_min = mm[0];
        out_max = mm[1];
        return true;
    }
    return false;
}

GpuMapResult DX11GpuEngine::render_chip_map(const GpuMapParams& params) {
    GpuMapResult res{};
    if (!ready_ || !dataset_uploaded_) return res;

    const auto t0 = std::chrono::steady_clock::now();
    const int tex_w = params.swap_axes ? n_cols_ : n_rows_;
    const int tex_h = params.swap_axes ? n_rows_ : n_cols_;
    if (!ensure_output_texture(tex_w, tex_h)) return res;

    const int qi = std::clamp(params.charge_idx, 0, (std::max)(0, n_charges_ - 1));
    float vmin = 0.0f;
    float vmax = 15.0f;

    if (params.layer == 0) {
        if (!params.fixed_scale) {
            float lo = 0.0f, hi = 15.0f;
            if (run_gpu_minmax(params.data_mode == DataMode::Raw ? 1 : 0, qi, params.include_zero, lo, hi)) {
                vmin = lo;
                vmax = hi;
            }
        }
    } else if (params.layer == 1) {
        vmin = 0.0f;
        vmax = max_charge_;
        float lo = 0.0f, hi = max_charge_;
        if (run_gpu_minmax(2, 0, true, lo, hi)) {
            vmin = lo;
            vmax = hi;
        }
    } else {
        vmin = 0.0f;
        vmax = 1.0f;
    }

    ColorizeCB cb{};
    cb.n_cols = static_cast<uint32_t>(n_cols_);
    cb.n_rows = static_cast<uint32_t>(n_rows_);
    cb.tex_w = static_cast<uint32_t>(tex_w);
    cb.tex_h = static_cast<uint32_t>(tex_h);
    cb.layer = static_cast<uint32_t>(params.layer);
    cb.use_raw = (params.data_mode == DataMode::Raw) ? 1u : 0u;
    cb.slice_offset = static_cast<uint32_t>(qi) * static_cast<uint32_t>(total_pixels_);
    cb.cmap_offset = static_cast<uint32_t>(std::clamp(static_cast<int>(params.colormap), 0, 4)) * 256u;
    cb.include_zero = params.include_zero ? 1u : 0u;
    cb.swap_axes = params.swap_axes ? 1u : 0u;
    cb.vmin = vmin;
    cb.inv_span = (vmax > vmin + 1e-6f) ? (1.0f / (vmax - vmin)) : 0.0f;
    cb.col_nan = params.dark_mode ? ColormapLUT::pack_rgba(32, 32, 35, 255)
                                  : ColormapLUT::pack_rgba(220, 220, 224, 255);
    cb.col_zero = params.dark_mode ? ColormapLUT::pack_rgba(20, 20, 22, 255)
                                   : ColormapLUT::pack_rgba(235, 235, 238, 255);
    cb.col_dead = ColormapLUT::pack_rgba(217, 43, 43, 255);
    cb.bg_base = params.dark_mode ? ColormapLUT::pack_rgba(26, 27, 30, 255)
                                  : ColormapLUT::pack_rgba(244, 245, 247, 255);
    cb.bg_grid = params.dark_mode ? ColormapLUT::pack_rgba(40, 42, 47, 255)
                                  : ColormapLUT::pack_rgba(220, 223, 228, 255);
    cb.bg_ref = params.dark_mode ? ColormapLUT::pack_rgba(58, 62, 70, 255)
                                 : ColormapLUT::pack_rgba(195, 200, 208, 255);
    cb.ref_col = (params.ref_col >= 0 && params.ref_col < n_cols_)
        ? static_cast<uint32_t>(params.ref_col)
        : 0xFFFFFFFFu;

    {
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (FAILED(ctx_->Map(cb_colorize_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return res;
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        ctx_->Unmap(cb_colorize_, 0);
    }

    // Ensure PS SRV slot is unbound before UAV write to prevent DX11 hazard warning
    ID3D11ShaderResourceView* null_ps_srv = nullptr;
    ctx_->PSSetShaderResources(0, 1, &null_ps_srv);

    ID3D11ShaderResourceView* srvs[5] = {zoh_srv_, raw_srv_, least_srv_, dead_srv_, lut_srv_};
    ID3D11ShaderResourceView* null_srvs[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
    ID3D11UnorderedAccessView* null_uav = nullptr;

    ctx_->CSSetShader(cs_colorize_, nullptr, 0);
    ctx_->CSSetConstantBuffers(0, 1, &cb_colorize_);
    ctx_->CSSetShaderResources(0, 5, srvs);
    ctx_->CSSetUnorderedAccessViews(0, 1, &out_uav_, nullptr);

    const UINT gx = (static_cast<UINT>(tex_w) + 15u) / 16u;
    const UINT gy = (static_cast<UINT>(tex_h) + 15u) / 16u;
    ctx_->Dispatch(gx, gy, 1);

    ctx_->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
    ctx_->CSSetShaderResources(0, 5, null_srvs);
    ctx_->CSSetShader(nullptr, nullptr, 0);

    const auto t1 = std::chrono::steady_clock::now();
    last_dispatch_ms_ = std::chrono::duration<double, std::milli>(t1 - t0).count();

    res.ok = true;
    res.tex_id = static_cast<ImTextureID>(reinterpret_cast<intptr_t>(out_srv_));
    res.width = tex_w;
    res.height = tex_h;
    res.vmin = vmin;
    res.vmax = vmax;
    res.dispatch_ms = last_dispatch_ms_;
    return res;
}

} // namespace itk

#endif // _WIN32
