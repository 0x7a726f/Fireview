#ifndef _WIN32
#error "Fireview's native GUI currently targets Windows (Win32 + DirectX 11)."
#endif

#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <objbase.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <d3d11.h>
#include <dxgi.h>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include "implot.h"

#include "itk_ui.hpp"
#include "itk_gpu_dx11.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#endif

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

// DirectX 11 global state
ID3D11Device*            g_pd3dDevice = nullptr;
ID3D11DeviceContext*     g_pd3dDeviceContext = nullptr;
IDXGISwapChain*          g_pSwapChain = nullptr;
ID3D11RenderTargetView*  g_mainRenderTargetView = nullptr;
bool                     g_swapChainOccluded = false;
UINT                     g_resizeWidth = 0;
UINT                     g_resizeHeight = 0;

// App pointer for WM_DROPFILES
itk::MasterboardApp*     g_app = nullptr;
HWND                     g_hwnd = nullptr;

// Reusable GPU 2D RGBA8 texture for the 400x384 ITkPixV2 chip map
class DX11Texture {
public:
    DX11Texture() = default;
    ~DX11Texture() { release(); }

    DX11Texture(const DX11Texture&) = delete;
    DX11Texture& operator=(const DX11Texture&) = delete;

    void release() {
        if (srv_) { srv_->Release(); srv_ = nullptr; }
        if (tex_) { tex_->Release(); tex_ = nullptr; }
        width_ = 0;
        height_ = 0;
    }

    ImTextureID update(ID3D11Device* device,
                       ID3D11DeviceContext* ctx,
                       const uint32_t* rgba,
                       int w,
                       int h) {
        if (!device || !ctx || !rgba || w <= 0 || h <= 0) {
            return (ImTextureID)0;
        }

        if (!tex_ || width_ != w || height_ != h) {
            release();
            D3D11_TEXTURE2D_DESC desc = {};
            desc.Width = static_cast<UINT>(w);
            desc.Height = static_cast<UINT>(h);
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.SampleDesc.Quality = 0;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = 0;

            D3D11_SUBRESOURCE_DATA init_data = {};
            init_data.pSysMem = rgba;
            init_data.SysMemPitch = static_cast<UINT>(w * 4);

            HRESULT hr = device->CreateTexture2D(&desc, &init_data, &tex_);
            if (FAILED(hr) || !tex_) {
                release();
                return (ImTextureID)0;
            }

            D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
            srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv_desc.Texture2D.MipLevels = 1;
            srv_desc.Texture2D.MostDetailedMip = 0;

            hr = device->CreateShaderResourceView(tex_, &srv_desc, &srv_);
            if (FAILED(hr) || !srv_) {
                release();
                return (ImTextureID)0;
            }

            width_ = w;
            height_ = h;
            return static_cast<ImTextureID>(reinterpret_cast<intptr_t>(srv_));
        }

        ctx->UpdateSubresource(tex_, 0, nullptr, rgba, static_cast<UINT>(w * 4), 0);
        return static_cast<ImTextureID>(reinterpret_cast<intptr_t>(srv_));
    }

private:
    ID3D11Texture2D*          tex_ = nullptr;
    ID3D11ShaderResourceView* srv_ = nullptr;
    int width_ = 0;
    int height_ = 0;
};

DX11Texture g_chipTexture;
itk::DX11GpuEngine g_gpuEngine;

void CreateRenderTarget() {
    ID3D11Texture2D* pBackBuffer = nullptr;
    if (SUCCEEDED(g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer))) && pBackBuffer) {
        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
        pBackBuffer->Release();
    }
}

void CleanupRenderTarget() {
    if (g_mainRenderTargetView) {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    UINT createDeviceFlags = 0;
    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevelArray[2] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_0
    };

    HRESULT res = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, createDeviceFlags,
        featureLevelArray, 2, D3D11_SDK_VERSION,
        &sd, &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    if (res == DXGI_ERROR_UNSUPPORTED) {
        res = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, createDeviceFlags,
            featureLevelArray, 2, D3D11_SDK_VERSION,
            &sd, &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    }
    if (res != S_OK) {
        return false;
    }

    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D() {
    g_chipTexture.release();
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

// Native Windows Open File Dialog for .root / .itkbin files
std::string open_file_dialog_root() {
    char file_buf[4096] = {};
    OPENFILENAMEA ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = "CERN ROOT / ITK Cache (*.root;*.itkbin)\0*.root;*.itkbin\0CERN ROOT Files (*.root)\0*.root\0ITK Binary Cache (*.itkbin)\0*.itkbin\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = sizeof(file_buf);
    ofn.lpstrTitle = "Open ATLAS ITkPixV2 Calibration File (.root / .itkbin)";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
    if (GetOpenFileNameA(&ofn)) {
        return std::string(file_buf);
    }
    return {};
}

// Native Windows Save File Dialog for .csv and .C CERN ROOT macros
std::string save_file_dialog(const std::string& default_name,
                             const std::string& filter_label,
                             const std::string& ext) {
    char file_buf[4096] = {};
    if (!default_name.empty()) {
        std::snprintf(file_buf, sizeof(file_buf), "%s", default_name.c_str());
    }

    std::string pattern = "*." + ext;
    std::vector<char> filter;
    filter.insert(filter.end(), filter_label.begin(), filter_label.end());
    filter.push_back('\0');
    filter.insert(filter.end(), pattern.begin(), pattern.end());
    filter.push_back('\0');
    const char all_label[] = "All Files (*.*)";
    const char all_pat[] = "*.*";
    filter.insert(filter.end(), all_label, all_label + sizeof(all_label));
    filter.insert(filter.end(), all_pat, all_pat + sizeof(all_pat));
    filter.push_back('\0');

    OPENFILENAMEA ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = filter.data();
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = sizeof(file_buf);
    ofn.lpstrDefExt = ext.c_str();
    ofn.lpstrTitle = "Save Export File";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_EXPLORER;
    if (GetSaveFileNameA(&ofn)) {
        return std::string(file_buf);
    }
    return {};
}

// Native Windows Folder Picker (modern COM IFileOpenDialog with SHBrowseForFolderA fallback)
std::string pick_folder_dialog(const std::string& initial_dir) {
    std::string result;
    bool use_fallback = true;

    HRESULT hr_co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool should_uninit = SUCCEEDED(hr_co);

    if (SUCCEEDED(hr_co)) {
        IFileOpenDialog* pfd = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pfd));
        if (SUCCEEDED(hr) && pfd) {
            DWORD opts = 0;
            if (SUCCEEDED(pfd->GetOptions(&opts))) {
                pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
            } else {
                pfd->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
            }
            pfd->SetTitle(L"Select Output Folder for CERN Publication Diagrams");

            if (!initial_dir.empty()) {
                std::error_code ec;
                std::filesystem::path init_path(initial_dir);
                if (!std::filesystem::exists(init_path, ec) && init_path.has_parent_path()) {
                    init_path = init_path.parent_path();
                }
                if (std::filesystem::exists(init_path, ec)) {
                    IShellItem* init_item = nullptr;
                    std::wstring wdir = init_path.wstring();
                    if (SUCCEEDED(SHCreateItemFromParsingName(wdir.c_str(), nullptr, IID_PPV_ARGS(&init_item))) && init_item) {
                        pfd->SetFolder(init_item);
                        init_item->Release();
                    }
                }
            }

            HRESULT hr_show = pfd->Show(g_hwnd);
            if (SUCCEEDED(hr_show)) {
                use_fallback = false;
                IShellItem* psi = nullptr;
                if (SUCCEEDED(pfd->GetResult(&psi)) && psi) {
                    PWSTR psz_path = nullptr;
                    if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &psz_path)) && psz_path) {
                        result = std::filesystem::path(psz_path).string();
                        CoTaskMemFree(psz_path);
                    }
                    psi->Release();
                }
            } else if (hr_show == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
                // User cancelled modern dialog — do not pop up fallback dialog
                use_fallback = false;
            }
            pfd->Release();
        }
    }

    if (use_fallback) {
        BROWSEINFOA bi = {};
        bi.hwndOwner = g_hwnd;
        bi.lpszTitle = "Select Output Folder for CERN Publication Diagrams";
        bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        PIDLIST_ABSOLUTE pidl = SHBrowseForFolderA(&bi);
        if (pidl) {
            char path_buf[MAX_PATH] = {};
            if (SHGetPathFromIDListA(pidl, path_buf)) {
                result = path_buf;
            }
            CoTaskMemFree(pidl);
        }
    }

    if (should_uninit) {
        CoUninitialize();
    }
    return result;
}

// Open a folder directly in Windows File Explorer
void open_folder_in_explorer(const std::string& folder_path) {
    if (folder_path.empty()) return;
    ShellExecuteA(nullptr, "open", folder_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) {
        return true;
    }

    switch (msg) {
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED) {
            return 0;
        }
        g_resizeWidth = static_cast<UINT>(LOWORD(lParam));
        g_resizeHeight = static_cast<UINT>(HIWORD(lParam));
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) {
            return 0; // Disable ALT application menu
        }
        break;
    case WM_DROPFILES: {
        HDROP hDrop = reinterpret_cast<HDROP>(wParam);
        UINT count = DragQueryFileA(hDrop, 0xFFFFFFFF, nullptr, 0);
        if (count > 0 && g_app) {
            char path_buf[4096] = {};
            if (DragQueryFileA(hDrop, 0, path_buf, sizeof(path_buf)) > 0) {
                g_app->on_file_dropped(std::string(path_buf));
            }
        }
        DragFinish(hDrop);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hWnd, msg, wParam, lParam);
}

std::string get_executable_dir() {
    char buf[4096] = {};
    DWORD len = GetModuleFileNameA(nullptr, buf, sizeof(buf));
    if (len == 0 || len >= sizeof(buf)) {
        return ".";
    }
    std::filesystem::path p(buf);
    return p.parent_path().string();
}

std::string parse_cli_file_arg(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i] ? argv[i] : "";
        if ((arg == "--file" || arg == "-f") && i + 1 < argc) {
            return std::string(argv[i + 1]);
        }
        if (arg.size() > 7 && arg.rfind("--file=", 0) == 0) {
            return arg.substr(7);
        }
        if (!arg.empty() && arg[0] != '-') {
            std::string low = arg;
            std::transform(low.begin(), low.end(), low.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if ((low.size() >= 5 && low.rfind(".root") == low.size() - 5) ||
                (low.size() >= 7 && low.rfind(".itkbin") == low.size() - 7)) {
                return arg;
            }
        }
    }
    return {};
}

} // namespace

int main(int argc, char** argv) {
    ImGui_ImplWin32_EnableDpiAwareness();

    WNDCLASSEXA wc = {};
    wc.cbSize = sizeof(WNDCLASSEXA);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.hIcon = static_cast<HICON>(LoadImageA(wc.hInstance, MAKEINTRESOURCEA(101), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED));
    wc.hIconSm = static_cast<HICON>(LoadImageA(wc.hInstance, MAKEINTRESOURCEA(101), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = "Fireview_ATLAS_ITkPixV2_DX11";
    RegisterClassExA(&wc);

    // Clamp initial window size cleanly to primary monitor work area
    RECT work_area = {0, 0, 1920, 1080};
    SystemParametersInfoA(SPI_GETWORKAREA, 0, &work_area, 0);
    int avail_w = work_area.right - work_area.left;
    int avail_h = work_area.bottom - work_area.top;
    int win_w = (std::min)(1560, (std::max)(1100, avail_w - 40));
    int win_h = (std::min)(940, (std::max)(720, avail_h - 40));
    int pos_x = work_area.left + (avail_w - win_w) / 2;
    int pos_y = work_area.top + (avail_h - win_h) / 2;

    HWND hwnd = CreateWindowExA(
        WS_EX_ACCEPTFILES,
        wc.lpszClassName,
        "Fireview - ATLAS ITkPixV2 Calibration Masterboard",
        WS_OVERLAPPEDWINDOW,
        pos_x, pos_y, win_w, win_h,
        nullptr, nullptr, wc.hInstance, nullptr);
    g_hwnd = hwnd;

    if (!CreateDeviceD3D(hwnd)) {
        CleanupDeviceD3D();
        DestroyWindow(hwnd);
        UnregisterClassA(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    DragAcceptFiles(hwnd, TRUE);
    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);

    // Initialize Dear ImGui & ImPlot
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr; // Keep workspace clean without imgui.ini clutter

    // Dual typography: Segoe UI for controls + Consolas for tabular readouts and tables
    float dpi_scale = ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd);
    if (dpi_scale < 0.75f || dpi_scale > 3.0f) dpi_scale = 1.0f;
    float ui_font_px = std::round(15.0f * dpi_scale);
    float mono_font_px = std::round(14.0f * dpi_scale);

    ImFontConfig font_cfg;
    font_cfg.OversampleH = 2;
    font_cfg.OversampleV = 2;
    font_cfg.PixelSnapH = true;

    const char* segoe_path = "C:\\Windows\\Fonts\\segoeui.ttf";
    if (std::filesystem::exists(segoe_path)) {
        io.Fonts->AddFontFromFileTTF(segoe_path, ui_font_px, &font_cfg);
    } else {
        io.Fonts->AddFontDefault();
    }

    ImFont* mono_font = nullptr;
    const char* consola_path = "C:\\Windows\\Fonts\\consola.ttf";
    const char* lucon_path = "C:\\Windows\\Fonts\\lucon.ttf";
    if (std::filesystem::exists(consola_path)) {
        mono_font = io.Fonts->AddFontFromFileTTF(consola_path, mono_font_px, &font_cfg);
    } else if (std::filesystem::exists(lucon_path)) {
        mono_font = io.Fonts->AddFontFromFileTTF(lucon_path, mono_font_px, &font_cfg);
    } else {
        mono_font = io.Fonts->AddFontDefault();
    }

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    const bool gpu_ready = g_gpuEngine.init(g_pd3dDevice, g_pd3dDeviceContext);

    // Setup Masterboard application and platform hooks
    itk::MasterboardApp app;
    g_app = &app;
    app.set_mono_font(mono_font);

    itk::PlatformHooks hooks;
    hooks.open_root_dialog = []() -> std::string {
        return open_file_dialog_root();
    };
    hooks.save_file_dialog = [](const std::string& def_name,
                                const std::string& filter_label,
                                const std::string& ext) -> std::string {
        return save_file_dialog(def_name, filter_label, ext);
    };
    hooks.pick_folder_dialog = [](const std::string& initial_dir) -> std::string {
        return pick_folder_dialog(initial_dir);
    };
    hooks.open_folder = [](const std::string& folder_path) {
        open_folder_in_explorer(folder_path);
    };
    hooks.upload_chip_texture = [](const uint32_t* rgba, int w, int h) -> ImTextureID {
        return g_chipTexture.update(g_pd3dDevice, g_pd3dDeviceContext, rgba, w, h);
    };
    if (gpu_ready) {
        hooks.gpu_label = "DX11 CS5.0 (" + g_gpuEngine.adapter_name() + ")";
        hooks.gpu_upload_dataset = [](const itk::ITKDataset& ds) -> bool {
            return g_gpuEngine.upload_dataset(ds);
        };
        hooks.gpu_release_dataset = []() {
            g_gpuEngine.release_dataset();
        };
        hooks.gpu_render_chip_map = [](int layer, int charge_idx, itk::DataMode mode,
                                       itk::ColormapId cmap, bool include_zero, bool swap_axes,
                                       bool fixed_scale, bool dark_mode, int ref_col,
                                       ImTextureID& out_tex, int& out_w, int& out_h,
                                       float& out_vmin, float& out_vmax, double& out_ms) -> bool {
            itk::GpuMapParams p{};
            p.layer = layer;
            p.charge_idx = charge_idx;
            p.data_mode = mode;
            p.colormap = cmap;
            p.include_zero = include_zero;
            p.swap_axes = swap_axes;
            p.fixed_scale = fixed_scale;
            p.dark_mode = dark_mode;
            p.ref_col = ref_col;
            auto r = g_gpuEngine.render_chip_map(p);
            if (!r.ok) return false;
            out_tex = r.tex_id;
            out_w = r.width;
            out_h = r.height;
            out_vmin = r.vmin;
            out_vmax = r.vmax;
            out_ms = r.dispatch_ms;
            return true;
        };
    }
    hooks.set_window_title = [](const std::string& title) {
        if (g_hwnd) {
            SetWindowTextA(g_hwnd, title.c_str());
        }
    };
    hooks.request_quit = []() {
        PostQuitMessage(0);
    };

    std::string app_dir = get_executable_dir();
    std::string cli_file = parse_cli_file_arg(argc, argv);
    app.init(app_dir, hooks, cli_file);

    // Main render loop (VSync 60+ FPS)
    auto last_time = std::chrono::steady_clock::now();
    bool done = false;
    while (!done) {
        MSG msg;
        while (PeekMessageA(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
            if (msg.message == WM_QUIT) {
                done = true;
            }
        }
        if (done) break;

        if (g_swapChainOccluded && g_pSwapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED) {
            Sleep(10);
            continue;
        }
        g_swapChainOccluded = false;

        if (g_resizeWidth != 0 && g_resizeHeight != 0) {
            CleanupRenderTarget();
            HRESULT rhr = g_pSwapChain->ResizeBuffers(0, g_resizeWidth, g_resizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeWidth = g_resizeHeight = 0;
            if (SUCCEEDED(rhr)) {
                CreateRenderTarget();
            }
        }

        auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - last_time).count();
        last_time = now;
        if (dt < 0.0f) dt = 0.0f;
        if (dt > 0.25f) dt = 0.25f;

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        app.render_frame(dt);

        ImGui::Render();
        const float clear_dark[4]  = {0.118f, 0.118f, 0.118f, 1.0f}; // #1E1E1E Dark Graphite
        const float clear_light[4] = {0.937f, 0.937f, 0.937f, 1.0f}; // #EFEFEF Lab Light
        const float* clear_col = app.is_dark_mode() ? clear_dark : clear_light;

        if (g_mainRenderTargetView) {
            g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
            g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clear_col);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        }

        HRESULT hr = g_pSwapChain->Present(1, 0); // VSync
        g_swapChainOccluded = (hr == DXGI_STATUS_OCCLUDED);
    }

    // Reverse-order clean shutdown
    g_app = nullptr;
    g_gpuEngine.shutdown();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImPlot::DestroyContext();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    DestroyWindow(hwnd);
    UnregisterClassA(wc.lpszClassName, wc.hInstance);

    return 0;
}

#ifdef _WIN32
// Allow linking cleanly under both /SUBSYSTEM:CONSOLE and /SUBSYSTEM:WINDOWS
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    return main(__argc, __argv);
}
#endif
