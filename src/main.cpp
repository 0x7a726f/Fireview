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
#include <cmath>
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
bool                     g_imgui_dx11_initialized = false;

// App state for Win32 WndProc handlers
itk::MasterboardApp*     g_app = nullptr;
HWND                     g_hwnd = nullptr;
std::vector<std::vector<std::string>> g_pending_drop_batches;
bool                     g_dpi_changed = false;
float                    g_pending_dpi_scale = 1.0f;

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
    if (g_pd3dDeviceContext) {
        g_pd3dDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);
    }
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

// Native Windows Open File Dialog for .root / .json / .itkbin files (supports multi-select for JSON sweeps)
std::vector<std::string> open_files_dialog() {
    std::vector<wchar_t> file_buf(65536, L'\0');
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter =
        L"Calibration Files (*.root;*.json;*.itkbin)\0*.root;*.json;*.itkbin\0"
        L"YARR ToT Scan JSON (*.json)\0*.json\0"
        L"CERN ROOT Files (*.root)\0*.root\0"
        L"ITK Binary Cache (*.itkbin)\0*.itkbin\0"
        L"All Files (*.*)\0*.*\0";
    ofn.lpstrFile = file_buf.data();
    ofn.nMaxFile = static_cast<DWORD>(file_buf.size());
    ofn.lpstrTitle = L"Open ATLAS ITkPixV2 Calibration File(s) (.root / .json / .itkbin)";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER | OFN_ALLOWMULTISELECT;
    std::vector<std::string> results;
    if (GetOpenFileNameW(&ofn)) {
        const wchar_t* p = file_buf.data();
        std::wstring first(p);
        p += first.size() + 1;
        if (*p == L'\0') {
            results.push_back(itk::wide_to_utf8_path(first));
        } else {
            std::filesystem::path dir(first);
            while (*p != L'\0') {
                std::wstring fname(p);
                results.push_back(itk::wide_to_utf8_path((dir / fname).wstring()));
                p += fname.size() + 1;
            }
        }
    }
    return results;
}

std::string open_file_dialog_root() {
    auto files = open_files_dialog();
    return files.empty() ? std::string() : files.front();
}

// Native Windows Save File Dialog for .csv export files (Unicode UTF-8)
std::string save_file_dialog(const std::string& default_name,
                             const std::string& filter_label,
                             const std::string& ext) {
    wchar_t file_buf[4096] = {};
    if (!default_name.empty()) {
        std::wstring wdef = itk::utf8_to_wide_path(default_name);
        std::wcsncpy(file_buf, wdef.c_str(), (sizeof(file_buf) / sizeof(file_buf[0])) - 1);
    }

    std::wstring wlabel = itk::utf8_to_wide_path(filter_label);
    std::wstring wext = itk::utf8_to_wide_path(ext);
    std::wstring wpattern = L"*." + wext;
    std::vector<wchar_t> filter;
    filter.insert(filter.end(), wlabel.begin(), wlabel.end());
    filter.push_back(L'\0');
    filter.insert(filter.end(), wpattern.begin(), wpattern.end());
    filter.push_back(L'\0');
    const wchar_t all_label[] = L"All Files (*.*)";
    const wchar_t all_pat[] = L"*.*";
    filter.insert(filter.end(), all_label, all_label + sizeof(all_label) / sizeof(wchar_t));
    filter.insert(filter.end(), all_pat, all_pat + sizeof(all_pat) / sizeof(wchar_t));
    filter.push_back(L'\0');

    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = filter.data();
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = static_cast<DWORD>(sizeof(file_buf) / sizeof(file_buf[0]));
    ofn.lpstrDefExt = wext.c_str();
    ofn.lpstrTitle = L"Save Export File";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_EXPLORER;
    if (GetSaveFileNameW(&ofn)) {
        return itk::wide_to_utf8_path(file_buf);
    }
    return {};
}

// Native Windows Folder Picker (modern COM IFileOpenDialog with SHBrowseForFolderW fallback)
std::string pick_folder_dialog(const std::string& initial_dir,
                               const wchar_t* wtitle = L"Select Output Folder for Exported Diagrams") {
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
            pfd->SetTitle(wtitle ? wtitle : L"Select Folder");

            if (!initial_dir.empty()) {
                std::error_code ec;
                std::filesystem::path init_path(itk::utf8_to_wide_path(initial_dir));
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
                        result = itk::wide_to_utf8_path(psz_path);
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
        BROWSEINFOW bi = {};
        bi.hwndOwner = g_hwnd;
        bi.lpszTitle = wtitle ? wtitle : L"Select Folder";
        bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
        if (pidl) {
            wchar_t path_buf[MAX_PATH] = {};
            if (SHGetPathFromIDListW(pidl, path_buf)) {
                result = itk::wide_to_utf8_path(path_buf);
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
    std::wstring wfolder = itk::utf8_to_wide_path(folder_path);
    ShellExecuteW(nullptr, L"open", wfolder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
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
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = 800;
        mmi->ptMinTrackSize.y = 540;
        return 0;
    }
    case WM_DPICHANGED: {
        UINT new_dpi = HIWORD(wParam);
        if (new_dpi > 0) {
            g_pending_dpi_scale = std::clamp(static_cast<float>(new_dpi) / 96.0f, 0.75f, 3.0f);
            g_dpi_changed = true;
        }
        const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
        if (suggested) {
            SetWindowPos(hWnd, nullptr,
                         suggested->left, suggested->top,
                         suggested->right - suggested->left,
                         suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) {
            return 0; // Disable ALT application menu
        }
        break;
    case WM_DROPFILES: {
        HDROP hDrop = reinterpret_cast<HDROP>(wParam);
        UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
        if (count > 0) {
            std::vector<std::string> batch;
            batch.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                wchar_t path_buf[4096] = {};
                if (DragQueryFileW(hDrop, i, path_buf, static_cast<UINT>(sizeof(path_buf) / sizeof(path_buf[0]))) > 0) {
                    batch.push_back(itk::wide_to_utf8_path(path_buf));
                }
            }
            if (!batch.empty()) {
                g_pending_drop_batches.push_back(std::move(batch));
            }
        }
        DragFinish(hDrop);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

std::string get_executable_dir() {
    wchar_t buf[4096] = {};
    DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (len == 0 || len >= sizeof(buf) / sizeof(buf[0])) {
        return ".";
    }
    std::filesystem::path p(buf);
    return itk::wide_to_utf8_path(p.parent_path().wstring());
}

std::vector<std::string> parse_cli_paths(int argc, char** argv) {
    std::vector<std::string> args_utf8;
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv && wargc > 0) {
        args_utf8.reserve(static_cast<size_t>(wargc));
        for (int i = 0; i < wargc; ++i) {
            args_utf8.push_back(wargv[i] ? itk::wide_to_utf8_path(wargv[i]) : std::string());
        }
        LocalFree(wargv);
    } else {
        args_utf8.reserve(static_cast<size_t>(argc));
        for (int i = 0; i < argc; ++i) {
            args_utf8.push_back(argv[i] ? std::string(argv[i]) : std::string());
        }
    }

    std::vector<std::string> out;
    std::error_code ec;
    for (size_t i = 1; i < args_utf8.size(); ++i) {
        const std::string& arg = args_utf8[i];
        if ((arg == "--file" || arg == "-f") && i + 1 < args_utf8.size()) {
            out.push_back(args_utf8[++i]);
            continue;
        }
        if (arg.size() > 7 && arg.rfind("--file=", 0) == 0) {
            out.push_back(arg.substr(7));
            continue;
        }
        if (!arg.empty() && arg[0] != '-') {
            std::string low = arg;
            std::transform(low.begin(), low.end(), low.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if ((low.size() >= 5 && low.rfind(".root") == low.size() - 5) ||
                (low.size() >= 5 && low.rfind(".json") == low.size() - 5) ||
                (low.size() >= 7 && low.rfind(".itkbin") == low.size() - 7) ||
                std::filesystem::is_directory(std::filesystem::path(itk::utf8_to_wide_path(arg)), ec)) {
                out.push_back(arg);
            }
        }
    }
    return out;
}

ImFont* init_fonts() {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();

    ImFontConfig font_cfg;
    font_cfg.OversampleH = 2;
    font_cfg.OversampleV = 2;
    font_cfg.PixelSnapH = true;

    wchar_t win_dir[MAX_PATH] = {};
    UINT wlen = GetWindowsDirectoryW(win_dir, MAX_PATH);
    std::wstring fonts_dir = (wlen > 0 && wlen < MAX_PATH) ? (std::wstring(win_dir) + L"\\Fonts\\")
                                                          : L"C:\\Windows\\Fonts\\";

    auto try_add_ttf = [&](const wchar_t* file_name, float px) -> ImFont* {
        std::error_code ec;
        std::filesystem::path p(fonts_dir + file_name);
        if (!std::filesystem::exists(p, ec) || ec) return nullptr;
        std::string utf8 = itk::wide_to_utf8_path(p.wstring());
        if (utf8.empty()) return nullptr;
        return io.Fonts->AddFontFromFileTTF(utf8.c_str(), px, &font_cfg);
    };

    if (!try_add_ttf(L"segoeui.ttf", 15.0f)) {
        io.Fonts->AddFontDefault();
    }

    ImFont* mono_font = try_add_ttf(L"consola.ttf", 14.0f);
    if (!mono_font) mono_font = try_add_ttf(L"lucon.ttf", 14.0f);
    if (!mono_font) mono_font = io.Fonts->AddFontDefault();
    return mono_font;
}

bool recreate_dx11_device(HWND hwnd, itk::MasterboardApp& app) {
    g_gpuEngine.shutdown();
    if (g_imgui_dx11_initialized) {
        ImGui_ImplDX11_Shutdown();
        g_imgui_dx11_initialized = false;
    }
    CleanupDeviceD3D();
    if (!CreateDeviceD3D(hwnd)) {
        return false;
    }
    g_imgui_dx11_initialized = ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);
    if (!g_imgui_dx11_initialized) {
        return false;
    }
    g_gpuEngine.init(g_pd3dDevice, g_pd3dDeviceContext);
    app.on_graphics_reset();
    return true;
}

} // namespace

int main(int argc, char** argv) {
    ImGui_ImplWin32_EnableDpiAwareness();

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hIcon = static_cast<HICON>(LoadImageW(wc.hInstance, MAKEINTRESOURCEW(101), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED));
    wc.hIconSm = static_cast<HICON>(LoadImageW(wc.hInstance, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"Fireview_ATLAS_ITkPixV2_DX11";
    RegisterClassExW(&wc);

    // Clamp initial window size cleanly to primary monitor work area, scaled by monitor DPI
    RECT work_area = {0, 0, 1920, 1080};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0);
    int avail_w = work_area.right - work_area.left;
    int avail_h = work_area.bottom - work_area.top;
    HMONITOR prim_mon = MonitorFromPoint(POINT{work_area.left, work_area.top}, MONITOR_DEFAULTTOPRIMARY);
    float init_dpi = prim_mon ? ImGui_ImplWin32_GetDpiScaleForMonitor(prim_mon) : 1.0f;
    if (init_dpi < 0.75f || init_dpi > 3.0f) init_dpi = 1.0f;
    int win_w = (std::min)(static_cast<int>(std::lround(1560.0f * init_dpi)), (std::max)(900, avail_w - 40));
    int win_h = (std::min)(static_cast<int>(std::lround(940.0f * init_dpi)), (std::max)(640, avail_h - 40));
    int pos_x = work_area.left + (avail_w - win_w) / 2;
    int pos_y = work_area.top + (avail_h - win_h) / 2;

    HWND hwnd = CreateWindowExW(
        WS_EX_ACCEPTFILES,
        wc.lpszClassName,
        L"Fireview v1.6.1 - ATLAS ITkPixV2 Calibration Viewer",
        WS_OVERLAPPEDWINDOW,
        pos_x, pos_y, win_w, win_h,
        nullptr, nullptr, wc.hInstance, nullptr);
    g_hwnd = hwnd;
    if (!hwnd) {
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    if (!CreateDeviceD3D(hwnd)) {
        CleanupDeviceD3D();
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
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
    ImFont* mono_font = init_fonts();

    const bool win32_ok = ImGui_ImplWin32_Init(hwnd);
    g_imgui_dx11_initialized = win32_ok && ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);
    if (!win32_ok || !g_imgui_dx11_initialized) {
        if (g_imgui_dx11_initialized) ImGui_ImplDX11_Shutdown();
        if (win32_ok) ImGui_ImplWin32_Shutdown();
        ImPlot::DestroyContext();
        ImGui::DestroyContext();
        CleanupDeviceD3D();
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    const bool gpu_ready = g_gpuEngine.init(g_pd3dDevice, g_pd3dDeviceContext);

    // Setup Viewer application and platform hooks
    itk::MasterboardApp app;
    g_app = &app;
    app.set_mono_font(mono_font);
    app.set_dpi_scale(dpi_scale);

    itk::PlatformHooks hooks;
    hooks.open_root_dialog = []() -> std::string {
        return open_file_dialog_root();
    };
    hooks.open_files_dialog = []() -> std::vector<std::string> {
        return open_files_dialog();
    };
    hooks.open_json_folder_dialog = [](const std::string& initial_dir) -> std::string {
        return pick_folder_dialog(initial_dir, L"Select YARR JSON Sweep or Production Module Folder");
    };
    hooks.save_file_dialog = [](const std::string& def_name,
                                const std::string& filter_label,
                                const std::string& ext) -> std::string {
        return save_file_dialog(def_name, filter_label, ext);
    };
    hooks.pick_folder_dialog = [](const std::string& initial_dir) -> std::string {
        return pick_folder_dialog(initial_dir, L"Select Output Folder for Exported Diagrams");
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
            SetWindowTextW(g_hwnd, itk::utf8_to_wide_path(title).c_str());
        }
    };
    hooks.request_quit = []() {
        PostQuitMessage(0);
    };

    std::string app_dir = get_executable_dir();
    std::vector<std::string> cli_paths = parse_cli_paths(argc, argv);
    app.init_with_paths(app_dir, hooks, cli_paths);

    // Main render loop (VSync 60+ FPS)
    auto last_time = std::chrono::steady_clock::now();
    bool done = false;
    while (!done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) {
                done = true;
            }
        }
        if (done) break;

        if (!g_pending_drop_batches.empty()) {
            std::vector<std::vector<std::string>> batches;
            batches.swap(g_pending_drop_batches);
            for (const auto& batch : batches) {
                app.on_paths_dropped(batch);
            }
        }

        if (IsIconic(hwnd)) {
            Sleep(25);
            continue;
        }

        if (g_swapChainOccluded && g_pSwapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED) {
            Sleep(10);
            continue;
        }
        g_swapChainOccluded = false;

        if (g_dpi_changed) {
            g_dpi_changed = false;
            app.set_dpi_scale(g_pending_dpi_scale);
        }

        if (g_resizeWidth != 0 && g_resizeHeight != 0) {
            CleanupRenderTarget();
            HRESULT rhr = g_pSwapChain->ResizeBuffers(0, g_resizeWidth, g_resizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeWidth = g_resizeHeight = 0;
            if (rhr == DXGI_ERROR_DEVICE_REMOVED || rhr == DXGI_ERROR_DEVICE_RESET) {
                if (!recreate_dx11_device(hwnd, app)) {
                    done = true;
                    break;
                }
            } else if (SUCCEEDED(rhr)) {
                CreateRenderTarget();
            } else {
                CreateRenderTarget();
                if (!g_mainRenderTargetView && !recreate_dx11_device(hwnd, app)) {
                    done = true;
                    break;
                }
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
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            if (!recreate_dx11_device(hwnd, app)) {
                done = true;
            }
            g_swapChainOccluded = false;
        } else {
            g_swapChainOccluded = (hr == DXGI_STATUS_OCCLUDED);
        }
    }

    // Reverse-order clean shutdown
    g_app = nullptr;
    g_gpuEngine.shutdown();
    if (g_imgui_dx11_initialized) {
        ImGui_ImplDX11_Shutdown();
        g_imgui_dx11_initialized = false;
    }
    ImGui_ImplWin32_Shutdown();
    ImPlot::DestroyContext();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    return 0;
}

#ifdef _WIN32
// Allow linking cleanly under both /SUBSYSTEM:CONSOLE and /SUBSYSTEM:WINDOWS
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    return main(__argc, __argv);
}
#endif
