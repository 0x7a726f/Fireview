// ============================================================================
// ATLAS ITkPixV2 (RD53C) — Pure Native C++17 CERN / ATLAS Publication Exporter
// Dual Rendering Engine:
//   1) High-Resolution Antialiased PNG via native Win32 GDI+
//   2) Cross-Platform Pure C++17 Vector SVG (with lossless PNG-encoded 2D maps)
//   3) Selective CERN ROOT ATLASStyle Macro (strictly empirical, zero models)
// ============================================================================

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
// NOTE: Do NOT define WIN32_LEAN_AND_MEAN before <gdiplus.h> — GDI+ requires
// full Windows COM/OLE definitions (IStream, PROPID) from <windows.h>/<objidl.h>.
// Windows SDK <GdiplusTypes.h> uses unqualified min/max under NOMINMAX;
// inject std::min/std::max into namespace Gdiplus cleanly.
#include <algorithm>
namespace Gdiplus {
using std::min;
using std::max;
}
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <direct.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#endif

#include "itk_pub_export.hpp"
#include "itk_thread_pool.hpp"
#include "miniz.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace itk {

namespace {

// ============================================================================
// Color & Style Primitives
// ============================================================================

struct ColorRGBA {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint8_t a = 255;

    static constexpr ColorRGBA rgb(uint8_t rr, uint8_t gg, uint8_t bb, uint8_t aa = 255) {
        return ColorRGBA{rr, gg, bb, aa};
    }

    ColorRGBA with_alpha(uint8_t aa) const {
        return ColorRGBA{r, g, b, aa};
    }
};

constexpr ColorRGBA kColWhite     = ColorRGBA::rgb(255, 255, 255);
constexpr ColorRGBA kColBlack     = ColorRGBA::rgb(0, 0, 0);
constexpr ColorRGBA kColTextDark  = ColorRGBA::rgb(22, 24, 28);
constexpr ColorRGBA kColTextMuted = ColorRGBA::rgb(68, 74, 84);
constexpr ColorRGBA kColGridGray  = ColorRGBA::rgb(200, 200, 200);
constexpr ColorRGBA kColLabBg     = ColorRGBA::rgb(243, 244, 246);
constexpr ColorRGBA kColMissing   = ColorRGBA::rgb(232, 235, 240);
constexpr ColorRGBA kColCrimson   = ColorRGBA::rgb(200, 16, 46);
constexpr ColorRGBA kColCrimsonDk = ColorRGBA::rgb(96, 8, 22);
constexpr ColorRGBA kColNavy      = ColorRGBA::rgb(0, 68, 136);
constexpr ColorRGBA kColCharcoal  = ColorRGBA::rgb(42, 46, 54);
constexpr ColorRGBA kColZeroDash  = ColorRGBA::rgb(90, 96, 108);

// Colorblind-safe CERN/ATLAS publication palette for pure white canvas
static const ColorRGBA kPubPalette[8] = {
    ColorRGBA::rgb(0, 68, 136),    // ATLAS Navy
    ColorRGBA::rgb(200, 16, 46),   // ATLAS Crimson
    ColorRGBA::rgb(0, 122, 83),    // Deep Teal Green
    ColorRGBA::rgb(217, 95, 2),    // Burnt Orange
    ColorRGBA::rgb(117, 64, 181),  // Royal Purple
    ColorRGBA::rgb(0, 119, 187),   // Cerulean Blue
    ColorRGBA::rgb(170, 51, 119),  // Deep Magenta
    ColorRGBA::rgb(64, 64, 64)     // Slate Charcoal
};

// Convert GUI dark-theme RGBA [0..1] into high-contrast white-paper publication color
ColorRGBA pub_color_from_float4(const float c[4], size_t fallback_idx) {
    float r = std::clamp(c[0], 0.0f, 1.0f);
    float g = std::clamp(c[1], 0.0f, 1.0f);
    float b = std::clamp(c[2], 0.0f, 1.0f);
    float a = std::clamp(c[3], 0.0f, 1.0f);
    if (a < 0.05f) {
        return kPubPalette[fallback_idx % 8];
    }
    // Ensure strong contrast against pure white #FFFFFF background
    const float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    if (lum > 0.62f) {
        const float factor = 0.56f / lum;
        r *= factor;
        g *= factor;
        b *= factor;
    }
    return ColorRGBA::rgb(
        static_cast<uint8_t>(std::clamp(r * 255.0f + 0.5f, 0.0f, 255.0f)),
        static_cast<uint8_t>(std::clamp(g * 255.0f + 0.5f, 0.0f, 255.0f)),
        static_cast<uint8_t>(std::clamp(b * 255.0f + 0.5f, 0.0f, 255.0f)),
        255);
}

std::string color_to_hex(ColorRGBA c) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", c.r, c.g, c.b);
    return std::string(buf);
}

enum class DashStyle {
    Solid = 0,
    Dotted = 1,
    Dashed = 2,
    DashDot = 3
};

enum class MarkerShape {
    None = 0,
    Circle = 1,
    Square = 2,
    Diamond = 3,
    Triangle = 4,
    Cross = 5
};

enum class AlignH { Left = 0, Center = 1, Right = 2 };
enum class AlignV { Top = 0, Middle = 1, Bottom = 2 };
enum class LegendCorner { UpperLeft = 0, UpperRight = 1, LowerRight = 2, LowerLeft = 3 };

struct Pt2 {
    double x = 0.0;
    double y = 0.0;
};

// ============================================================================
// String, Path, Base64 & Formatting Helpers
// ============================================================================

std::string xml_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char ch : s) {
        switch (ch) {
            case '&':  out += "&amp;"; break;
            case '<':  out += "&lt;"; break;
            case '>':  out += "&gt;"; break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:   out.push_back(ch); break;
        }
    }
    return out;
}

std::string root_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char ch : s) {
        if (ch == '\\') out += "/";
        else if (ch == '"') out += "\\\"";
        else out.push_back(ch);
    }
    return out;
}

std::string base64_encode(const uint8_t* data, size_t len) {
    static const char kTbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= len) {
        uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8) |
                     static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        out.push_back(kTbl[(v >> 6) & 0x3F]);
        out.push_back(kTbl[v & 0x3F]);
        i += 3;
    }
    if (i < len) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3F] : '=');
        out.push_back('=');
    }
    return out;
}

std::string path_join_clean(const std::string& dir, const std::string& file) {
    if (dir.empty()) return file;
    char last = dir.back();
    if (last == '/' || last == '\\') return dir + file;
#ifdef _WIN32
    return dir + "\\" + file;
#else
    return dir + "/" + file;
#endif
}

bool make_single_dir(const std::string& p) {
    if (p.empty()) return true;
#ifdef _WIN32
    const std::wstring wp = utf8_to_wide_path(p);
    if (CreateDirectoryW(wp.c_str(), nullptr)) return true;
    DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) {
        DWORD attr = GetFileAttributesW(wp.c_str());
        return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
    }
    return false;
#else
    struct stat st{};
    if (stat(p.c_str(), &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    return mkdir(p.c_str(), 0755) == 0;
#endif
}

bool ensure_directory_recursive(const std::string& dir) {
    if (dir.empty()) return false;
    std::string norm = dir;
    while (norm.size() > 1 && (norm.back() == '/' || norm.back() == '\\')) {
        if (norm.size() == 3 && norm[1] == ':') break;
        norm.pop_back();
    }
    if (make_single_dir(norm)) return true;

    std::string cur;
    size_t start = 0;
    if (norm.size() >= 2 && norm[1] == ':') {
        cur = norm.substr(0, 2);
        start = 2;
        if (start < norm.size() && (norm[start] == '\\' || norm[start] == '/')) {
            cur.push_back(norm[start]);
            ++start;
        }
    } else if (norm.size() >= 2 &&
               ((norm[0] == '\\' && norm[1] == '\\') || (norm[0] == '/' && norm[1] == '/'))) {
        // Windows UNC path (\\server\share\sub...): preserve \\server\share before creating subdirectories
        size_t pos = 2;
        while (pos < norm.size() && norm[pos] != '/' && norm[pos] != '\\') ++pos;
        if (pos < norm.size()) ++pos;
        while (pos < norm.size() && norm[pos] != '/' && norm[pos] != '\\') ++pos;
        cur = norm.substr(0, pos);
        start = pos;
    } else if (!norm.empty() && (norm[0] == '/' || norm[0] == '\\')) {
        cur.push_back(norm[0]);
        start = 1;
    }

    if (start >= norm.size()) {
        return false;
    }

    for (size_t i = start; i <= norm.size(); ++i) {
        if (i == norm.size() || norm[i] == '/' || norm[i] == '\\') {
            if (i > start) {
                if (!cur.empty() && cur.back() != '/' && cur.back() != '\\') {
#ifdef _WIN32
                    cur.push_back('\\');
#else
                    cur.push_back('/');
#endif
                }
                cur += norm.substr(start, i - start);
                if (!make_single_dir(cur)) return false;
            }
            start = i + 1;
        }
    }
    return true;
}

std::string fmt_int_commas(int64_t val) {
    const bool neg = val < 0;
    uint64_t u = neg ? (static_cast<uint64_t>(-(val + 1)) + 1ULL) : static_cast<uint64_t>(val);
    std::string s = std::to_string(u);
    std::string out;
    int n = static_cast<int>(s.size());
    for (int i = 0; i < n; ++i) {
        if (i > 0 && ((n - i) % 3 == 0)) out.push_back(',');
        out.push_back(s[static_cast<size_t>(i)]);
    }
    return neg ? ("-" + out) : out;
}

std::string fmt_fixed(double v, int prec) {
    if (!std::isfinite(v)) return "N/A";
    if (std::fabs(v) < 1e-12) v = 0.0;
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    return oss.str();
}

std::string fmt_charge_e(double q) {
    if (!std::isfinite(q)) return "N/A";
    if (std::fabs(q) > 1.0e15) {
        std::ostringstream oss;
        oss << std::setprecision(4) << q << " e-";
        return oss.str();
    }
    if (std::fabs(q - std::round(q)) < 0.05) {
        return fmt_int_commas(static_cast<int64_t>(std::llround(q))) + " e-";
    }
    return fmt_fixed(q, 1) + " e-";
}

std::string fmt_svg_num(double v) {
    if (!std::isfinite(v)) return "0";
    if (std::fabs(v) < 1e-9) v = 0.0;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.2f", v);
    std::string s(buf);
    while (s.size() > 1 && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

std::string truncate_label(const std::string& s, size_t max_chars) {
    if (s.size() <= max_chars) return s;
    if (max_chars <= 3) return s.substr(0, max_chars);
    return s.substr(0, max_chars - 3) + "...";
}

// Deterministic Arial / Helvetica proportional text width estimator (matches PNG & SVG)
double estimate_text_width(const std::string& text, double font_size, bool bold = false, bool mono = false) {
    if (text.empty()) return 0.0;
    if (mono) {
        return static_cast<double>(text.size()) * font_size * 0.60 * (bold ? 1.04 : 1.0);
    }
    double units = 0.0;
    for (unsigned char ch : text) {
        if (ch == ' ') units += 0.28;
        else if (ch == 'i' || ch == 'l' || ch == 'I' || ch == 'j' || ch == '.' ||
                 ch == ',' || ch == ':' || ch == ';' || ch == '|' || ch == '!') units += 0.28;
        else if (ch == 'f' || ch == 't' || ch == 'r' || ch == '(' || ch == ')' ||
                 ch == '[' || ch == ']' || ch == '/' || ch == '-') units += 0.36;
        else if (ch == 'W' || ch == 'M' || ch == 'm' || ch == 'w' || ch == '%') units += 0.84;
        else if (ch >= 'A' && ch <= 'Z') units += 0.68;
        else if (ch >= '0' && ch <= '9') units += 0.56;
        else units += 0.54;
    }
    return units * font_size * (bold ? 1.07 : 1.03);
}

// ============================================================================
// Nice Human-Readable Tick Calculator (1, 2, 2.5, 5 x 10^n)
// ============================================================================

struct TickSpec {
    double step = 1.0;
    std::vector<double> major;
    std::vector<double> minor;
};

TickSpec compute_nice_ticks(double vmin, double vmax, int target_ticks, bool integer_only = false) {
    TickSpec spec{};
    if (!std::isfinite(vmin) || !std::isfinite(vmax) || vmax <= vmin) {
        vmin = 0.0;
        vmax = 1.0;
    }
    const double span = vmax - vmin;
    const int tgt = std::max(2, target_ticks);
    const double rough = span / static_cast<double>(tgt);
    const double exp10 = std::floor(std::log10(rough));
    const double mag = std::pow(10.0, exp10);
    const double norm = rough / mag;

    double nice = 1.0;
    if (norm <= 1.2) nice = 1.0;
    else if (norm <= 2.15) nice = 2.0;
    else if (norm <= 3.2) nice = 2.5;
    else if (norm <= 6.8) nice = 5.0;
    else nice = 10.0;

    double step = nice * mag;
    if (integer_only) {
        if (step < 1.0) step = 1.0;
        else if (std::fabs(step - std::round(step)) > 1e-6) step = std::ceil(step);
    }
    spec.step = step;

    const double eps = step * 1e-7;
    const double first_major = std::ceil((vmin - eps) / step) * step;
    for (int i = 0; i < 64; ++i) {
        double v = first_major + static_cast<double>(i) * step;
        if (v > vmax + eps) break;
        if (std::fabs(v) < eps) v = 0.0;
        if (v >= vmin - eps) spec.major.push_back(v);
    }

    // Minor subdivisions per major interval (keep integer steps free of fractional minor ticks)
    int n_sub = 5;
    if (integer_only) {
        const long long istep = static_cast<long long>(std::llround(step));
        if (istep <= 1) n_sub = 1;
        else if (istep <= 5) n_sub = static_cast<int>(istep);
        else if ((istep % 5) == 0) n_sub = 5;
        else if ((istep % 4) == 0) n_sub = 4;
        else if ((istep % 2) == 0) n_sub = 2;
        else n_sub = 1;
    }
    if (n_sub > 1) {
        const double mstep = step / static_cast<double>(n_sub);
        const double first_minor = std::ceil((vmin - eps) / mstep) * mstep;
        for (int i = 0; i < 400; ++i) {
            double v = first_minor + static_cast<double>(i) * mstep;
            if (v > vmax + eps) break;
            if (v < vmin - eps) continue;
            bool is_maj = false;
            for (double mv : spec.major) {
                if (std::fabs(v - mv) < mstep * 0.15) {
                    is_maj = true;
                    break;
                }
            }
            if (!is_maj) spec.minor.push_back(v);
        }
    }
    return spec;
}

std::string format_tick_label(double v, double step) {
    if (!std::isfinite(v)) return "";
    if (std::fabs(v) < step * 1e-7) v = 0.0;
    if (step >= 0.999 && std::fabs(v - std::round(v)) < 1e-5) {
        return std::to_string(static_cast<int64_t>(std::llround(v)));
    }
    int prec = 0;
    if (step < 1e-4) {
        double s100k = step * 100000.0;
        prec = (std::fabs(s100k - std::round(s100k)) > 1e-4) ? 6 : 5;
    } else if (step < 1e-3) {
        double s10k = step * 10000.0;
        prec = (std::fabs(s10k - std::round(s10k)) > 1e-4) ? 5 : 4;
    } else if (step < 1e-2) {
        double s1k = step * 1000.0;
        prec = (std::fabs(s1k - std::round(s1k)) > 1e-4) ? 4 : 3;
    } else if (step < 0.1) {
        double s100 = step * 100.0;
        prec = (std::fabs(s100 - std::round(s100)) > 1e-4) ? 3 : 2;
    } else if (step < 1.0) {
        double s10 = step * 10.0;
        prec = (std::fabs(s10 - std::round(s10)) > 1e-4) ? 2 : 1;
    } else {
        prec = (std::fabs(v - std::round(v)) < 1e-5) ? 0 : 1;
    }
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    std::string out = oss.str();
    if (!out.empty() && out[0] == '-' && out.find_first_not_of("-0.") == std::string::npos) {
        out.erase(0, 1);
    }
    return out;
}

// ============================================================================
// Dual Native Rendering Canvas (Win32 GDI+ Antialiased PNG + Pure Vector SVG)
// ============================================================================

#ifdef _WIN32
struct GdiplusRuntime {
    ULONG_PTR token = 0;
    bool active = false;

    GdiplusRuntime() {
        Gdiplus::GdiplusStartupInput input;
        if (Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok) {
            active = true;
        }
    }
    ~GdiplusRuntime() {
        if (active) {
            Gdiplus::GdiplusShutdown(token);
        }
    }
};

bool ensure_gdiplus_started() {
    static std::mutex init_mtx;
    std::lock_guard<std::mutex> lk(init_mtx);
    static GdiplusRuntime runtime;
    return runtime.active;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return std::wstring(s.begin(), s.end());
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], len);
    return out;
}

bool get_png_encoder_clsid(CLSID& out_clsid) {
    static std::mutex clsid_mtx;
    static bool initialized = false;
    static bool cached_ok = false;
    static CLSID cached_clsid{};

    std::lock_guard<std::mutex> lk(clsid_mtx);
    if (!initialized) {
        initialized = true;
        UINT num = 0;
        UINT size = 0;
        if (Gdiplus::GetImageEncodersSize(&num, &size) == Gdiplus::Ok && size > 0) {
            std::vector<uint8_t> buf(size);
            auto* encoders = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
            if (Gdiplus::GetImageEncoders(num, size, encoders) == Gdiplus::Ok) {
                for (UINT i = 0; i < num; ++i) {
                    if (encoders[i].MimeType && std::wcscmp(encoders[i].MimeType, L"image/png") == 0) {
                        cached_clsid = encoders[i].Clsid;
                        cached_ok = true;
                        break;
                    }
                }
            }
        }
    }
    out_clsid = cached_clsid;
    return cached_ok;
}
#endif

class PubCanvas {
public:
    PubCanvas(int w, int h, bool want_png, bool want_svg)
        : w_(std::clamp(w, 600, 6000)),
          h_(std::clamp(h, 400, 4000)),
          scale_(std::min(static_cast<double>(w_) / 1800.0, static_cast<double>(h_) / 1200.0)),
          want_png_(want_png),
          want_svg_(want_svg) {
#ifdef _WIN32
        if (want_png_) {
            bmp_ = std::make_unique<Gdiplus::Bitmap>(w_, h_, PixelFormat32bppARGB);
            gfx_ = std::make_unique<Gdiplus::Graphics>(bmp_.get());
            gfx_->SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
            gfx_->SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
            gfx_->SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
            gfx_->SetCompositingQuality(Gdiplus::CompositingQualityHighQuality);
            gfx_->Clear(Gdiplus::Color(255, 255, 255, 255));
            static std::mutex font_mtx;
            std::lock_guard<std::mutex> lk(font_mtx);
            font_sans_ = std::make_unique<Gdiplus::FontFamily>(L"Arial");
            if (!font_sans_->IsAvailable()) {
                font_sans_.reset(Gdiplus::FontFamily::GenericSansSerif()->Clone());
            }
            font_mono_ = std::make_unique<Gdiplus::FontFamily>(L"Consolas");
            if (!font_mono_->IsAvailable()) {
                font_mono_.reset(Gdiplus::FontFamily::GenericMonospace()->Clone());
            }
        }
#else
        (void)want_png_;
#endif
        if (want_svg_) {
            svg_body_ << "  <rect x=\"0\" y=\"0\" width=\"" << w_ << "\" height=\"" << h_
                      << "\" fill=\"#FFFFFF\"/>\n";
        }
    }

    int width() const { return w_; }
    int height() const { return h_; }
    double scale() const { return scale_; }

    void push_clip(double x, double y, double w, double h) {
#ifdef _WIN32
        if (gfx_) {
            clip_states_.push_back(gfx_->Save());
            gfx_->SetClip(Gdiplus::RectF(
                static_cast<Gdiplus::REAL>(x),
                static_cast<Gdiplus::REAL>(y),
                static_cast<Gdiplus::REAL>(w),
                static_cast<Gdiplus::REAL>(h)));
        }
#endif
        if (want_svg_) {
            const int cid = ++clip_counter_;
            svg_defs_ << "    <clipPath id=\"clip" << cid << "\"><rect x=\"" << fmt_svg_num(x)
                      << "\" y=\"" << fmt_svg_num(y) << "\" width=\"" << fmt_svg_num(w)
                      << "\" height=\"" << fmt_svg_num(h) << "\"/></clipPath>\n";
            svg_body_ << "  <g clip-path=\"url(#clip" << cid << ")\">\n";
        }
    }

    void pop_clip() {
#ifdef _WIN32
        if (gfx_ && !clip_states_.empty()) {
            gfx_->Restore(clip_states_.back());
            clip_states_.pop_back();
        }
#endif
        if (want_svg_) {
            svg_body_ << "  </g>\n";
        }
    }

    void fill_rect(double x, double y, double w, double h, ColorRGBA col) {
        if (w <= 0.0 || h <= 0.0) return;
#ifdef _WIN32
        if (gfx_) {
            Gdiplus::SolidBrush br(Gdiplus::Color(col.a, col.r, col.g, col.b));
            gfx_->FillRectangle(&br,
                static_cast<Gdiplus::REAL>(x), static_cast<Gdiplus::REAL>(y),
                static_cast<Gdiplus::REAL>(w), static_cast<Gdiplus::REAL>(h));
        }
#endif
        if (want_svg_) {
            svg_body_ << "  <rect x=\"" << fmt_svg_num(x) << "\" y=\"" << fmt_svg_num(y)
                      << "\" width=\"" << fmt_svg_num(w) << "\" height=\"" << fmt_svg_num(h)
                      << "\" fill=\"" << color_to_hex(col) << "\"";
            if (col.a < 255) {
                svg_body_ << " fill-opacity=\"" << fmt_fixed(col.a / 255.0, 3) << "\"";
            }
            svg_body_ << "/>\n";
        }
    }

    void stroke_rect(double x, double y, double w, double h, ColorRGBA col, double stroke_w,
                     DashStyle dash = DashStyle::Solid) {
        if (w <= 0.0 || h <= 0.0) return;
#ifdef _WIN32
        if (gfx_) {
            Gdiplus::Pen pen(Gdiplus::Color(col.a, col.r, col.g, col.b),
                             static_cast<Gdiplus::REAL>(stroke_w));
            apply_gdi_dash(pen, dash);
            gfx_->DrawRectangle(&pen,
                static_cast<Gdiplus::REAL>(x), static_cast<Gdiplus::REAL>(y),
                static_cast<Gdiplus::REAL>(w), static_cast<Gdiplus::REAL>(h));
        }
#endif
        if (want_svg_) {
            svg_body_ << "  <rect x=\"" << fmt_svg_num(x) << "\" y=\"" << fmt_svg_num(y)
                      << "\" width=\"" << fmt_svg_num(w) << "\" height=\"" << fmt_svg_num(h)
                      << "\" fill=\"none\" stroke=\"" << color_to_hex(col)
                      << "\" stroke-width=\"" << fmt_svg_num(stroke_w) << "\"";
            emit_svg_stroke_extra(col.a, dash, stroke_w);
            svg_body_ << "/>\n";
        }
    }

    void draw_line(double x1, double y1, double x2, double y2, ColorRGBA col, double stroke_w,
                   DashStyle dash = DashStyle::Solid) {
#ifdef _WIN32
        if (gfx_) {
            Gdiplus::Pen pen(Gdiplus::Color(col.a, col.r, col.g, col.b),
                             static_cast<Gdiplus::REAL>(stroke_w));
            apply_gdi_dash(pen, dash);
            gfx_->DrawLine(&pen,
                static_cast<Gdiplus::REAL>(x1), static_cast<Gdiplus::REAL>(y1),
                static_cast<Gdiplus::REAL>(x2), static_cast<Gdiplus::REAL>(y2));
        }
#endif
        if (want_svg_) {
            svg_body_ << "  <line x1=\"" << fmt_svg_num(x1) << "\" y1=\"" << fmt_svg_num(y1)
                      << "\" x2=\"" << fmt_svg_num(x2) << "\" y2=\"" << fmt_svg_num(y2)
                      << "\" stroke=\"" << color_to_hex(col)
                      << "\" stroke-width=\"" << fmt_svg_num(stroke_w) << "\"";
            emit_svg_stroke_extra(col.a, dash, stroke_w);
            svg_body_ << "/>\n";
        }
    }

    void draw_polyline(const std::vector<Pt2>& pts, ColorRGBA col, double stroke_w,
                       DashStyle dash = DashStyle::Solid) {
        if (pts.size() < 2) return;
#ifdef _WIN32
        if (gfx_) {
            std::vector<Gdiplus::PointF> gpts(pts.size());
            for (size_t i = 0; i < pts.size(); ++i) {
                gpts[i].X = static_cast<Gdiplus::REAL>(pts[i].x);
                gpts[i].Y = static_cast<Gdiplus::REAL>(pts[i].y);
            }
            Gdiplus::Pen pen(Gdiplus::Color(col.a, col.r, col.g, col.b),
                             static_cast<Gdiplus::REAL>(stroke_w));
            pen.SetLineJoin(Gdiplus::LineJoinRound);
            apply_gdi_dash(pen, dash);
            gfx_->DrawLines(&pen, gpts.data(), static_cast<INT>(gpts.size()));
        }
#endif
        if (want_svg_) {
            svg_body_ << "  <polyline fill=\"none\" stroke=\"" << color_to_hex(col)
                      << "\" stroke-width=\"" << fmt_svg_num(stroke_w)
                      << "\" stroke-linejoin=\"round\"";
            emit_svg_stroke_extra(col.a, dash, stroke_w);
            svg_body_ << " points=\"";
            for (size_t i = 0; i < pts.size(); ++i) {
                if (i > 0) svg_body_ << ' ';
                svg_body_ << fmt_svg_num(pts[i].x) << ',' << fmt_svg_num(pts[i].y);
            }
            svg_body_ << "\"/>\n";
        }
    }

    void fill_polygon(const std::vector<Pt2>& pts, ColorRGBA col) {
        if (pts.size() < 3) return;
#ifdef _WIN32
        if (gfx_) {
            std::vector<Gdiplus::PointF> gpts(pts.size());
            for (size_t i = 0; i < pts.size(); ++i) {
                gpts[i].X = static_cast<Gdiplus::REAL>(pts[i].x);
                gpts[i].Y = static_cast<Gdiplus::REAL>(pts[i].y);
            }
            Gdiplus::SolidBrush br(Gdiplus::Color(col.a, col.r, col.g, col.b));
            gfx_->FillPolygon(&br, gpts.data(), static_cast<INT>(gpts.size()));
        }
#endif
        if (want_svg_) {
            svg_body_ << "  <polygon fill=\"" << color_to_hex(col) << "\"";
            if (col.a < 255) {
                svg_body_ << " fill-opacity=\"" << fmt_fixed(col.a / 255.0, 3) << "\"";
            }
            svg_body_ << " points=\"";
            for (size_t i = 0; i < pts.size(); ++i) {
                if (i > 0) svg_body_ << ' ';
                svg_body_ << fmt_svg_num(pts[i].x) << ',' << fmt_svg_num(pts[i].y);
            }
            svg_body_ << "\"/>\n";
        }
    }

    void draw_marker(double cx, double cy, double r, MarkerShape shape,
                     ColorRGBA fill_col, ColorRGBA stroke_col, double stroke_w = 1.4,
                     bool hollow = false) {
        if (shape == MarkerShape::None || r <= 0.0) return;
        const ColorRGBA actual_fill = hollow ? kColWhite : fill_col;
        if (shape == MarkerShape::Circle) {
#ifdef _WIN32
            if (gfx_) {
                Gdiplus::SolidBrush br(Gdiplus::Color(actual_fill.a, actual_fill.r, actual_fill.g, actual_fill.b));
                gfx_->FillEllipse(&br,
                    static_cast<Gdiplus::REAL>(cx - r), static_cast<Gdiplus::REAL>(cy - r),
                    static_cast<Gdiplus::REAL>(2.0 * r), static_cast<Gdiplus::REAL>(2.0 * r));
                if (stroke_w > 0.0) {
                    Gdiplus::Pen pen(Gdiplus::Color(stroke_col.a, stroke_col.r, stroke_col.g, stroke_col.b),
                                     static_cast<Gdiplus::REAL>(stroke_w));
                    gfx_->DrawEllipse(&pen,
                        static_cast<Gdiplus::REAL>(cx - r), static_cast<Gdiplus::REAL>(cy - r),
                        static_cast<Gdiplus::REAL>(2.0 * r), static_cast<Gdiplus::REAL>(2.0 * r));
                }
            }
#endif
            if (want_svg_) {
                svg_body_ << "  <circle cx=\"" << fmt_svg_num(cx) << "\" cy=\"" << fmt_svg_num(cy)
                          << "\" r=\"" << fmt_svg_num(r) << "\" fill=\"" << color_to_hex(actual_fill) << "\"";
                if (stroke_w > 0.0) {
                    svg_body_ << " stroke=\"" << color_to_hex(stroke_col)
                              << "\" stroke-width=\"" << fmt_svg_num(stroke_w) << "\"";
                }
                svg_body_ << "/>\n";
            }
        } else if (shape == MarkerShape::Square) {
            fill_rect(cx - r, cy - r, 2.0 * r, 2.0 * r, actual_fill);
            if (stroke_w > 0.0) {
                stroke_rect(cx - r, cy - r, 2.0 * r, 2.0 * r, stroke_col, stroke_w);
            }
        } else if (shape == MarkerShape::Diamond) {
            const double d = r * 1.28;
            std::vector<Pt2> poly = {{cx, cy - d}, {cx + d, cy}, {cx, cy + d}, {cx - d, cy}};
            fill_polygon(poly, actual_fill);
            if (stroke_w > 0.0) {
                poly.push_back(poly.front());
                draw_polyline(poly, stroke_col, stroke_w);
            }
        } else if (shape == MarkerShape::Triangle) {
            const double h = r * 1.15;
            const double w = r * 1.25;
            std::vector<Pt2> poly = {{cx, cy - h}, {cx + w, cy + h * 0.85}, {cx - w, cy + h * 0.85}};
            fill_polygon(poly, actual_fill);
            if (stroke_w > 0.0) {
                poly.push_back(poly.front());
                draw_polyline(poly, stroke_col, stroke_w);
            }
        } else if (shape == MarkerShape::Cross) {
            const double sw = std::max(1.5, stroke_w);
            draw_line(cx - r, cy, cx + r, cy, stroke_col, sw);
            draw_line(cx, cy - r, cx, cy + r, stroke_col, sw);
        }
    }

    void draw_text(double x, double y, const std::string& text, double font_size, ColorRGBA col,
                   AlignH ah = AlignH::Left, AlignV av = AlignV::Middle,
                   bool bold = false, bool italic = false, bool mono = false) {
        if (text.empty()) return;
#ifdef _WIN32
        if (gfx_) {
            INT style = Gdiplus::FontStyleRegular;
            if (bold && italic) style = Gdiplus::FontStyleBoldItalic;
            else if (bold) style = Gdiplus::FontStyleBold;
            else if (italic) style = Gdiplus::FontStyleItalic;

            Gdiplus::FontFamily* fam = mono ? font_mono_.get() : font_sans_.get();
            Gdiplus::Font font(fam, static_cast<Gdiplus::REAL>(font_size), style, Gdiplus::UnitPixel);
            Gdiplus::SolidBrush br(Gdiplus::Color(col.a, col.r, col.g, col.b));
            Gdiplus::StringFormat sf(Gdiplus::StringFormat::GenericTypographic());
            sf.SetFormatFlags(sf.GetFormatFlags() | Gdiplus::StringFormatFlagsMeasureTrailingSpaces |
                              Gdiplus::StringFormatFlagsNoWrap);
            sf.SetAlignment(ah == AlignH::Left ? Gdiplus::StringAlignmentNear :
                            ah == AlignH::Center ? Gdiplus::StringAlignmentCenter :
                                                   Gdiplus::StringAlignmentFar);
            sf.SetLineAlignment(av == AlignV::Top ? Gdiplus::StringAlignmentNear :
                                av == AlignV::Middle ? Gdiplus::StringAlignmentCenter :
                                                       Gdiplus::StringAlignmentFar);
            const std::wstring wtxt = utf8_to_wide(text);
            gfx_->DrawString(wtxt.c_str(), -1, &font,
                             Gdiplus::PointF(static_cast<Gdiplus::REAL>(x),
                                             static_cast<Gdiplus::REAL>(y)),
                             &sf, &br);
        }
#endif
        if (want_svg_) {
            double baseline_y = y;
            if (av == AlignV::Top) baseline_y = y + font_size * 0.85;
            else if (av == AlignV::Middle) baseline_y = y + font_size * 0.35;
            else baseline_y = y - font_size * 0.15;

            const char* anchor = (ah == AlignH::Left) ? "start" :
                                 (ah == AlignH::Center) ? "middle" : "end";
            const char* fam_css = mono ? "Consolas, 'Courier New', monospace"
                                       : "Helvetica, Arial, sans-serif";
            svg_body_ << "  <text x=\"" << fmt_svg_num(x) << "\" y=\"" << fmt_svg_num(baseline_y)
                      << "\" font-family=\"" << fam_css
                      << "\" font-size=\"" << fmt_svg_num(font_size)
                      << "\" fill=\"" << color_to_hex(col)
                      << "\" text-anchor=\"" << anchor << "\"";
            if (bold) svg_body_ << " font-weight=\"bold\"";
            if (italic) svg_body_ << " font-style=\"italic\"";
            svg_body_ << ">" << xml_escape(text) << "</text>\n";
        }
    }

    // Rotated -90 degrees (reading bottom-to-top). With ah = Right, text is top-aligned at y!
    void draw_text_rotated_ccw90(double x, double y, const std::string& text, double font_size,
                                 ColorRGBA col, AlignH ah = AlignH::Right,
                                 AlignV av = AlignV::Middle, bool bold = false) {
        if (text.empty()) return;
#ifdef _WIN32
        if (gfx_) {
            Gdiplus::GraphicsState st = gfx_->Save();
            gfx_->TranslateTransform(static_cast<Gdiplus::REAL>(x), static_cast<Gdiplus::REAL>(y));
            gfx_->RotateTransform(-90.0f);
            INT style = bold ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular;
            Gdiplus::Font font(font_sans_.get(), static_cast<Gdiplus::REAL>(font_size),
                               style, Gdiplus::UnitPixel);
            Gdiplus::SolidBrush br(Gdiplus::Color(col.a, col.r, col.g, col.b));
            Gdiplus::StringFormat sf(Gdiplus::StringFormat::GenericTypographic());
            sf.SetFormatFlags(sf.GetFormatFlags() | Gdiplus::StringFormatFlagsNoWrap);
            sf.SetAlignment(ah == AlignH::Left ? Gdiplus::StringAlignmentNear :
                            ah == AlignH::Center ? Gdiplus::StringAlignmentCenter :
                                                   Gdiplus::StringAlignmentFar);
            sf.SetLineAlignment(av == AlignV::Top ? Gdiplus::StringAlignmentNear :
                                av == AlignV::Middle ? Gdiplus::StringAlignmentCenter :
                                                       Gdiplus::StringAlignmentFar);
            const std::wstring wtxt = utf8_to_wide(text);
            gfx_->DrawString(wtxt.c_str(), -1, &font, Gdiplus::PointF(0.0f, 0.0f), &sf, &br);
            gfx_->Restore(st);
        }
#endif
        if (want_svg_) {
            double dy = 0.0;
            if (av == AlignV::Top) dy = font_size * 0.85;
            else if (av == AlignV::Middle) dy = font_size * 0.35;
            else dy = -font_size * 0.15;
            const char* anchor = (ah == AlignH::Left) ? "start" :
                                 (ah == AlignH::Center) ? "middle" : "end";
            svg_body_ << "  <text transform=\"translate(" << fmt_svg_num(x) << "," << fmt_svg_num(y)
                      << ") rotate(-90)\" x=\"0\" y=\"" << fmt_svg_num(dy)
                      << "\" font-family=\"Helvetica, Arial, sans-serif\" font-size=\""
                      << fmt_svg_num(font_size) << "\" fill=\"" << color_to_hex(col)
                      << "\" text-anchor=\"" << anchor << "\"";
            if (bold) svg_body_ << " font-weight=\"bold\"";
            svg_body_ << ">" << xml_escape(text) << "</text>\n";
        }
    }

    // Crisp pixel-exact RGBA raster (top-to-bottom scanlines, 4 bytes/pixel: R, G, B, A)
    void draw_raster_rgba(double x, double y, double w, double h,
                          const uint8_t* rgba, int img_w, int img_h) {
        if (!rgba || img_w <= 0 || img_h <= 0 || w <= 0.0 || h <= 0.0) return;
#ifdef _WIN32
        if (gfx_) {
            Gdiplus::Bitmap src(img_w, img_h, PixelFormat32bppARGB);
            Gdiplus::Rect lock_rc(0, 0, img_w, img_h);
            Gdiplus::BitmapData bd{};
            if (src.LockBits(&lock_rc, Gdiplus::ImageLockModeWrite, PixelFormat32bppARGB, &bd) == Gdiplus::Ok) {
                for (int row = 0; row < img_h; ++row) {
                    uint8_t* dst_row = reinterpret_cast<uint8_t*>(bd.Scan0) +
                                       static_cast<ptrdiff_t>(row) * static_cast<ptrdiff_t>(bd.Stride);
                    const uint8_t* src_row = rgba + static_cast<size_t>(row) * static_cast<size_t>(img_w) * 4;
                    for (int col = 0; col < img_w; ++col) {
                        // GDI+ 32bppARGB little-endian memory order is B, G, R, A
                        dst_row[col * 4 + 0] = src_row[col * 4 + 2];
                        dst_row[col * 4 + 1] = src_row[col * 4 + 1];
                        dst_row[col * 4 + 2] = src_row[col * 4 + 0];
                        dst_row[col * 4 + 3] = src_row[col * 4 + 3];
                    }
                }
                src.UnlockBits(&bd);
            }
            Gdiplus::GraphicsState st = gfx_->Save();
            gfx_->SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
            gfx_->SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
            Gdiplus::ImageAttributes attrs;
            attrs.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
            gfx_->DrawImage(&src,
                Gdiplus::RectF(static_cast<Gdiplus::REAL>(x), static_cast<Gdiplus::REAL>(y),
                               static_cast<Gdiplus::REAL>(w), static_cast<Gdiplus::REAL>(h)),
                0.0f, 0.0f, static_cast<Gdiplus::REAL>(img_w), static_cast<Gdiplus::REAL>(img_h),
                Gdiplus::UnitPixel, &attrs);
            gfx_->Restore(st);
        }
#endif
        if (want_svg_) {
            size_t png_len = 0;
            void* png_buf = tdefl_write_image_to_png_file_in_memory(rgba, img_w, img_h, 4, &png_len);
            if (png_buf && png_len > 0) {
                const std::string b64 = base64_encode(reinterpret_cast<const uint8_t*>(png_buf), png_len);
                mz_free(png_buf);
                svg_body_ << "  <image x=\"" << fmt_svg_num(x) << "\" y=\"" << fmt_svg_num(y)
                          << "\" width=\"" << fmt_svg_num(w) << "\" height=\"" << fmt_svg_num(h)
                          << "\" preserveAspectRatio=\"none\" image-rendering=\"pixelated\" "
                          << "style=\"image-rendering:pixelated;image-rendering:crisp-edges;\" "
                          << "href=\"data:image/png;base64," << b64 << "\"/>\n";
            }
        }
    }

    bool save_png(const std::string& path, std::string& err_msg) const {
#ifdef _WIN32
        if (!bmp_) {
            err_msg = "GDI+ bitmap not initialized.";
            return false;
        }
        CLSID png_clsid{};
        if (!get_png_encoder_clsid(png_clsid)) {
            err_msg = "Failed to locate Windows GDI+ image/png encoder CLSID.";
            return false;
        }
        const std::wstring wpath = utf8_to_wide_path(path);
        const Gdiplus::Status st = bmp_->Save(wpath.c_str(), &png_clsid, nullptr);
        if (st != Gdiplus::Ok) {
            err_msg = "GDI+ Bitmap::Save failed for " + path + " (status=" + std::to_string(static_cast<int>(st)) + ")";
            return false;
        }
        return true;
#else
        (void)path;
        err_msg = "Native GDI+ PNG export is only available on Win32.";
        return false;
#endif
    }

    bool save_svg(const std::string& path, std::string& err_msg) const {
        if (!want_svg_) return false;
#ifdef _WIN32
        std::ofstream ofs(std::filesystem::path(utf8_to_wide_path(path)), std::ios::binary | std::ios::trunc);
#else
        std::ofstream ofs(path.c_str(), std::ios::binary | std::ios::trunc);
#endif
        if (!ofs) {
            err_msg = "Failed to open SVG file for writing: " + path;
            return false;
        }
        ofs << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
        ofs << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" << w_ << "\" height=\"" << h_
            << "\" viewBox=\"0 0 " << w_ << " " << h_ << "\">\n";
        const std::string defs = svg_defs_.str();
        if (!defs.empty()) {
            ofs << "  <defs>\n" << defs << "  </defs>\n";
        }
        ofs << svg_body_.str();
        ofs << "</svg>\n";
        if (!ofs.good()) {
            err_msg = "I/O error while writing SVG: " + path;
            return false;
        }
        return true;
    }

private:
#ifdef _WIN32
    static void apply_gdi_dash(Gdiplus::Pen& pen, DashStyle dash) {
        if (dash == DashStyle::Solid) {
            pen.SetDashStyle(Gdiplus::DashStyleSolid);
        } else if (dash == DashStyle::Dotted) {
            static const Gdiplus::REAL pat[2] = {2.0f, 5.0f};
            pen.SetDashPattern(pat, 2);
        } else if (dash == DashStyle::Dashed) {
            static const Gdiplus::REAL pat[2] = {7.0f, 4.5f};
            pen.SetDashPattern(pat, 2);
        } else if (dash == DashStyle::DashDot) {
            static const Gdiplus::REAL pat[4] = {7.0f, 3.5f, 2.0f, 3.5f};
            pen.SetDashPattern(pat, 4);
        }
    }
#endif

    void emit_svg_stroke_extra(uint8_t alpha, DashStyle dash, double sw) {
        if (alpha < 255) {
            svg_body_ << " stroke-opacity=\"" << fmt_fixed(alpha / 255.0, 3) << "\"";
        }
        const double u = std::max(1.0, sw);
        if (dash == DashStyle::Dotted) {
            svg_body_ << " stroke-dasharray=\"" << fmt_svg_num(2.0 * u) << "," << fmt_svg_num(5.0 * u) << "\"";
        } else if (dash == DashStyle::Dashed) {
            svg_body_ << " stroke-dasharray=\"" << fmt_svg_num(7.0 * u) << "," << fmt_svg_num(4.5 * u) << "\"";
        } else if (dash == DashStyle::DashDot) {
            svg_body_ << " stroke-dasharray=\"" << fmt_svg_num(7.0 * u) << "," << fmt_svg_num(3.5 * u)
                      << "," << fmt_svg_num(2.0 * u) << "," << fmt_svg_num(3.5 * u) << "\"";
        }
    }

    int w_ = 1800;
    int h_ = 1200;
    double scale_ = 1.0;
    bool want_png_ = false;
    bool want_svg_ = false;
    int clip_counter_ = 0;
    std::ostringstream svg_defs_;
    std::ostringstream svg_body_;
#ifdef _WIN32
    std::unique_ptr<Gdiplus::Bitmap> bmp_;
    std::unique_ptr<Gdiplus::Graphics> gfx_;
    std::unique_ptr<Gdiplus::FontFamily> font_sans_;
    std::unique_ptr<Gdiplus::FontFamily> font_mono_;
    std::vector<Gdiplus::GraphicsState> clip_states_;
#endif
};

// ============================================================================
// CERN / ATLAS Publication Frame, Header, Colorbar, Legend & External Stats
// ============================================================================

struct PlotFrame {
    double x = 0.0;
    double y = 0.0;
    double w = 100.0;
    double h = 100.0;
    double xmin = 0.0;
    double xmax = 1.0;
    double ymin = 0.0;
    double ymax = 1.0;

    double tx(double vx) const {
        const double span = xmax - xmin;
        if (span <= 0.0) return x;
        return x + ((vx - xmin) / span) * w;
    }

    double ty(double vy) const {
        const double span = ymax - ymin;
        if (span <= 0.0) return y + h;
        return y + h - ((vy - ymin) / span) * h;
    }
};

std::string build_auto_subtitle(const ITKDataset& ds, const PubExportConfig& cfg,
                                const PubExportContext& ctx, bool include_q_mode) {
    if (!cfg.subtitle.empty()) return cfg.subtitle;
    const auto& info = ds.info();
    std::ostringstream oss;
    oss << "ITkPixV2 (RD53C)";
    if (!info.filename.empty()) {
        oss << " | " << info.filename;
    }
    if (include_q_mode) {
        const int qi = std::clamp(ctx.charge_idx, 0, std::max(0, info.n_charges - 1));
        if (!info.charges.empty()) {
            oss << " | Q = " << fmt_charge_e(info.charges[static_cast<size_t>(qi)]);
        }
        oss << " | " << (ctx.data_mode == DataMode::ZOH ? "ZOH" : "Raw")
            << ", " << (ctx.include_zero ? "All Pixels (incl. ToT = 0)" : "Active (ToT > 0)");
    } else {
        oss << " | " << (ctx.data_mode == DataMode::ZOH ? "ZOH" : "Raw")
            << ", " << (ctx.include_zero ? "All Pixels (incl. ToT = 0)" : "Active (ToT > 0)");
    }
    return oss.str();
}

std::string build_dataset_only_subtitle(const ITKDataset& ds, const PubExportConfig& cfg) {
    if (!cfg.subtitle.empty()) return cfg.subtitle;
    const auto& info = ds.info();
    std::ostringstream oss;
    oss << "ITkPixV2 (RD53C)";
    if (!info.filename.empty()) {
        oss << " | " << info.filename;
    }
    return oss.str();
}

void draw_atlas_header(PubCanvas& cv, const PubExportConfig& cfg, const std::string& subtitle,
                       double left_x, double right_x, const std::string& diagram_tag = "") {
    (void)right_x;
    (void)diagram_tag; // Official CERN ATLASStyle (SetOptTitle(0)) omits top-right title banners
    if (!cfg.show_atlas_header) return;
    const double s = cv.scale();
    const double y_line1 = 44.0 * s;
    const double y_line2 = 82.0 * s;
    const double stamp_sz = 34.0 * s;
    const double status_sz = 31.0 * s;
    const double sub_sz = 19.5 * s;

    const std::string exp_tag = cfg.experiment_tag;
    double cur_x = left_x;
    if (!exp_tag.empty()) {
        cv.draw_text(cur_x, y_line1, exp_tag, stamp_sz, kColBlack, AlignH::Left, AlignV::Middle, true, true);
        cur_x += estimate_text_width(exp_tag, stamp_sz, true) + 12.0 * s;
    }
    if (!cfg.status_tag.empty()) {
        cv.draw_text(cur_x, y_line1, cfg.status_tag, status_sz,
                     kColBlack, AlignH::Left, AlignV::Middle, false, false);
    }
    if (!subtitle.empty()) {
        cv.draw_text(left_x, y_line2, subtitle, sub_sz, kColTextDark,
                     AlignH::Left, AlignV::Middle, false, false);
    }
}

void draw_axis_frame(PubCanvas& cv, const PlotFrame& f,
                     const TickSpec& xticks, const TickSpec& yticks,
                     const std::string& x_title, const std::string& y_title,
                     bool draw_grid, bool draw_bg_lab = false,
                     double tick_font_scale = 1.0, bool show_x_title = true,
                     bool show_x_labels = true) {
    const double s = cv.scale();
    const double maj_len = 12.0 * s;
    const double min_len = 6.0 * s;
    const double frame_w = 2.0 * s;
    const double maj_w = 1.6 * s;
    const double min_w = 1.1 * s;
    const double tick_fs = 20.0 * s * tick_font_scale;
    const double title_fs = 24.5 * s * tick_font_scale;

    if (draw_bg_lab) {
        cv.fill_rect(f.x, f.y, f.w, f.h, kColLabBg);
    }

    // Official CERN ATLASStyle uses clean white plot interior with no gridlines (SetPadGridX(0), SetPadGridY(0))
    (void)draw_grid;

    // Inward-pointing major & minor ticks on ALL 4 borders (CERN ROOT ATLASStyle)
    for (double vx : xticks.minor) {
        const double px = f.tx(vx);
        if (px < f.x - 0.5 || px > f.x + f.w + 0.5) continue;
        cv.draw_line(px, f.y + f.h, px, f.y + f.h - min_len, kColBlack, min_w);
        cv.draw_line(px, f.y,       px, f.y + min_len,       kColBlack, min_w);
    }
    for (double vx : xticks.major) {
        const double px = f.tx(vx);
        if (px < f.x - 0.5 || px > f.x + f.w + 0.5) continue;
        cv.draw_line(px, f.y + f.h, px, f.y + f.h - maj_len, kColBlack, maj_w);
        cv.draw_line(px, f.y,       px, f.y + maj_len,       kColBlack, maj_w);
        if (show_x_labels) {
            cv.draw_text(px, f.y + f.h + 14.0 * s * tick_font_scale,
                         format_tick_label(vx, xticks.step),
                         tick_fs, kColBlack, AlignH::Center, AlignV::Top);
        }
    }

    for (double vy : yticks.minor) {
        const double py = f.ty(vy);
        if (py < f.y - 0.5 || py > f.y + f.h + 0.5) continue;
        cv.draw_line(f.x,       py, f.x + min_len,       py, kColBlack, min_w);
        cv.draw_line(f.x + f.w, py, f.x + f.w - min_len, py, kColBlack, min_w);
    }
    for (double vy : yticks.major) {
        const double py = f.ty(vy);
        if (py < f.y - 0.5 || py > f.y + f.h + 0.5) continue;
        cv.draw_line(f.x,       py, f.x + maj_len,       py, kColBlack, maj_w);
        cv.draw_line(f.x + f.w, py, f.x + f.w - maj_len, py, kColBlack, maj_w);
        cv.draw_text(f.x - 12.0 * s, py,
                     format_tick_label(vy, yticks.step),
                     tick_fs, kColBlack, AlignH::Right, AlignV::Middle);
    }

    // 2px solid black frame rectangle
    cv.stroke_rect(f.x, f.y, f.w, f.h, kColBlack, frame_w);

    // Standard CERN ROOT ATLASStyle axis title alignments:
    // X-axis title: right-aligned directly below bottom-right of frame
    if (show_x_title && !x_title.empty()) {
        cv.draw_text(f.x + f.w, f.y + f.h + 64.0 * s * tick_font_scale,
                     x_title, title_fs, kColBlack, AlignH::Right, AlignV::Middle);
    }
    // Y-axis title: top-aligned, rotated -90 deg along top-left of Y-axis frame
    if (!y_title.empty()) {
        cv.draw_text_rotated_ccw90(f.x - 90.0 * s, f.y, y_title, title_fs, kColBlack,
                                   AlignH::Right, AlignV::Middle);
    }
}

void draw_colorbar(PubCanvas& cv, double x, double y, double w, double h,
                   const ColormapLUT& lut, double zmin, double zmax,
                   const std::string& z_title) {
    const double s = cv.scale();
    // 1x256 vertical gradient raster (top = index 255, bottom = index 0)
    std::vector<uint8_t> rgba(256 * 4);
    for (int row = 0; row < 256; ++row) {
        const int idx = 255 - row;
        const uint32_t p = lut.rgba[idx];
        rgba[static_cast<size_t>(row) * 4 + 0] = static_cast<uint8_t>(p & 0xFFu);
        rgba[static_cast<size_t>(row) * 4 + 1] = static_cast<uint8_t>((p >> 8) & 0xFFu);
        rgba[static_cast<size_t>(row) * 4 + 2] = static_cast<uint8_t>((p >> 16) & 0xFFu);
        rgba[static_cast<size_t>(row) * 4 + 3] = 255u;
    }
    cv.draw_raster_rgba(x, y, w, h, rgba.data(), 1, 256);

    const TickSpec zticks = compute_nice_ticks(zmin, zmax, 6, false);
    const double span = (zmax > zmin) ? (zmax - zmin) : 1.0;
    const double tick_fs = 18.5 * s;
    double max_lbl_w = 0.0;
    for (double vz : zticks.major) {
        const double py = y + h - ((vz - zmin) / span) * h;
        if (py < y - 0.5 || py > y + h + 0.5) continue;
        cv.draw_line(x + w, py, x + w - 7.0 * s, py, kColBlack, 1.4 * s);
        const std::string lbl = format_tick_label(vz, zticks.step);
        max_lbl_w = std::max(max_lbl_w, estimate_text_width(lbl, tick_fs));
        cv.draw_text(x + w + 8.0 * s, py, lbl, tick_fs, kColBlack, AlignH::Left, AlignV::Middle);
    }
    cv.stroke_rect(x, y, w, h, kColBlack, 1.8 * s);

    if (!z_title.empty()) {
        const double zt_x = x + w + max_lbl_w + 30.0 * s;
        cv.draw_text_rotated_ccw90(zt_x, y, z_title, 22.0 * s, kColBlack,
                                   AlignH::Right, AlignV::Middle);
    }
}

struct LegendItem {
    std::string label;
    ColorRGBA color = kColNavy;
    MarkerShape marker = MarkerShape::Circle;
    DashStyle dash = DashStyle::Solid;
    bool draw_line = true;
    bool is_box = false;
    bool hollow = false;
};

void draw_legend(PubCanvas& cv, const PlotFrame& f, const std::vector<LegendItem>& items,
                 LegendCorner corner, const std::string& header = "") {
    if (items.empty()) return;
    const double s = cv.scale();
    const double fs = 18.5 * s;
    const double pad_x = 14.0 * s;
    const double pad_y = 11.0 * s;
    const double row_h = 27.0 * s;
    const double sym_w = 36.0 * s;
    const double gap_x = 10.0 * s;

    double max_txt_w = header.empty() ? 0.0 : estimate_text_width(header, fs, true);
    for (const auto& it : items) {
        max_txt_w = std::max(max_txt_w, estimate_text_width(it.label, fs, false));
    }

    const double box_w = std::min(f.w * 0.58, pad_x * 2.0 + sym_w + gap_x + max_txt_w + 8.0 * s);
    const double max_txt_px = std::max(24.0 * s, box_w - pad_x * 2.0 - sym_w - gap_x - 8.0 * s);
    const int n_rows = static_cast<int>(items.size()) + (header.empty() ? 0 : 1);
    const double box_h = pad_y * 2.0 + static_cast<double>(n_rows) * row_h;
    const double inset = 18.0 * s;

    double bx = f.x + inset;
    double by = f.y + inset;
    if (corner == LegendCorner::UpperRight) {
        bx = f.x + f.w - box_w - inset;
        by = f.y + inset;
    } else if (corner == LegendCorner::LowerRight) {
        bx = f.x + f.w - box_w - inset;
        by = f.y + f.h - box_h - inset;
    } else if (corner == LegendCorner::LowerLeft) {
        bx = f.x + inset;
        by = f.y + f.h - box_h - inset;
    }

    // Official CERN ATLASStyle uses borderless legends (SetLegendBorderSize(0), SetFillStyle(0))
    cv.fill_rect(bx, by, box_w, box_h, kColWhite.with_alpha(232));
    cv.push_clip(bx, by, box_w, box_h);

    double cy = by + pad_y + row_h * 0.5;
    if (!header.empty()) {
        cv.draw_text(bx + pad_x, cy, header, fs, kColBlack, AlignH::Left, AlignV::Middle, true);
        cy += row_h;
    }

    for (const auto& it : items) {
        const double sx0 = bx + pad_x;
        const double sx1 = sx0 + sym_w;
        const double smid = (sx0 + sx1) * 0.5;
        if (it.is_box) {
            cv.fill_rect(sx0 + 3.0 * s, cy - 7.5 * s, sym_w - 6.0 * s, 15.0 * s, it.color.with_alpha(55));
            cv.stroke_rect(sx0 + 3.0 * s, cy - 7.5 * s, sym_w - 6.0 * s, 15.0 * s, it.color, 2.0 * s);
        } else {
            if (it.draw_line) {
                cv.draw_line(sx0, cy, sx1, cy, it.color, 2.4 * s, it.dash);
            }
            if (it.marker != MarkerShape::None) {
                cv.draw_marker(smid, cy, 4.8 * s, it.marker, it.color, it.color, 1.6 * s, it.hollow);
            }
        }
        std::string lbl_fit = it.label;
        if (estimate_text_width(lbl_fit, fs, false) > max_txt_px && lbl_fit.size() > 6) {
            while (lbl_fit.size() > 4 && estimate_text_width(lbl_fit + "...", fs, false) > max_txt_px) {
                lbl_fit.pop_back();
            }
            lbl_fit += "...";
        }
        cv.draw_text(sx1 + gap_x, cy, lbl_fit, fs, kColBlack, AlignH::Left, AlignV::Middle);
        cy += row_h;
    }
    cv.pop_clip();
}

struct StatsSection {
    std::string header;
    ColorRGBA accent = kColBlack;
    bool has_accent = false;
    std::vector<std::pair<std::string, std::string>> rows;
};

void draw_external_stats_panel(PubCanvas& cv, double x, double y, double w, double max_h,
                               const std::string& title, const std::vector<StatsSection>& sections) {
    if (w <= 40.0 || max_h <= 40.0) return;
    const double s = cv.scale();
    const double pad_x = 14.0 * s;
    const double pad_y = 12.0 * s;
    const double title_h = 28.0 * s;
    const double sec_hdr_h = 24.0 * s;
    const double row_h = 21.5 * s;
    const double sec_gap = 8.0 * s;

    // Measure required height and scale down subtly if many sections
    double need_h = pad_y * 2.0 + title_h + 6.0 * s;
    for (size_t si = 0; si < sections.size(); ++si) {
        if (si > 0) need_h += sec_gap;
        if (!sections[si].header.empty()) need_h += sec_hdr_h;
        need_h += static_cast<double>(sections[si].rows.size()) * row_h;
    }
    const double shrink = (need_h > max_h) ? std::max(0.68, max_h / need_h) : 1.0;
    const double box_h = std::min(max_h, need_h * shrink);

    cv.fill_rect(x, y, w, box_h, kColWhite);
    cv.stroke_rect(x, y, w, box_h, kColBlack, 1.5 * s);
    cv.push_clip(x + 2.0 * s, y + 2.0 * s, w - 4.0 * s, box_h - 4.0 * s);

    double cy = y + pad_y * shrink + (title_h * shrink) * 0.5;
    cv.draw_text(x + pad_x, cy, title, 18.5 * s * shrink, kColBlack,
                 AlignH::Left, AlignV::Middle, true);
    cy += (title_h * shrink) * 0.5 + 3.0 * s * shrink;
    cv.draw_line(x + pad_x, cy, x + w - pad_x, cy, kColBlack, 1.2 * s);
    cy += 6.0 * s * shrink;

    const double key_fs = 15.8 * s * shrink;
    const double val_fs = 15.5 * s * shrink;
    const double hdr_fs = 16.8 * s * shrink;

    for (size_t si = 0; si < sections.size(); ++si) {
        const auto& sec = sections[si];
        if (si > 0) {
            cy += sec_gap * shrink * 0.5;
            cv.draw_line(x + pad_x, cy, x + w - pad_x, cy, kColGridGray, 1.0 * s);
            cy += sec_gap * shrink * 0.5;
        }
        if (!sec.header.empty()) {
            const double hy = cy + (sec_hdr_h * shrink) * 0.5;
            double hx = x + pad_x;
            if (sec.has_accent) {
                cv.fill_rect(hx, hy - 5.5 * s * shrink, 10.0 * s * shrink, 11.0 * s * shrink, sec.accent);
                hx += 15.0 * s * shrink;
            }
            cv.draw_text(hx, hy, truncate_label(sec.header, 32), hdr_fs, kColTextDark,
                         AlignH::Left, AlignV::Middle, true);
            cy += sec_hdr_h * shrink;
        }
        for (const auto& kv : sec.rows) {
            const double ry = cy + (row_h * shrink) * 0.5;
            if (ry > y + box_h - 4.0 * s) break;
            cv.draw_text(x + pad_x, ry, kv.first, key_fs, kColTextMuted,
                         AlignH::Left, AlignV::Middle, false, false, false);
            cv.draw_text(x + w - pad_x, ry, kv.second, val_fs, kColBlack,
                         AlignH::Right, AlignV::Middle, false, false, true);
            cy += row_h * shrink;
        }
    }

    cv.pop_clip();
}

// ============================================================================
// Common Geometry & Effective Region Helpers
// ============================================================================

RegionDef make_whole_chip_region(const DatasetInfo& info) {
    RegionDef wc{};
    wc.id = 0;
    wc.name = "Whole Chip";
    wc.color[0] = 0.0f; wc.color[1] = 0.27f; wc.color[2] = 0.53f; wc.color[3] = 1.0f;
    wc.col_min = 0;
    wc.col_max = std::max(0, info.n_cols - 1);
    wc.row_min = 0;
    wc.row_max = std::max(0, info.n_rows - 1);
    wc.visible = true;
    return wc;
}

std::vector<RegionDef> get_effective_visible_regions(const ITKDataset& ds, const PubExportContext& ctx) {
    std::vector<RegionDef> out;
    for (const auto& r : ctx.visible_regions) {
        if (r.visible) out.push_back(r);
    }
    if (out.empty()) {
        out.push_back(make_whole_chip_region(ds.info()));
    }
    return out;
}

int clamp_charge_idx(const ITKDataset& ds, int qidx) {
    const int nq = ds.info().n_charges;
    if (nq <= 0) return 0;
    return std::clamp(qidx, 0, nq - 1);
}

std::vector<int> resolve_multicharge_indices(const ITKDataset& ds, const PubExportContext& ctx) {
    const auto& charges = ds.info().charges;
    const int nq = static_cast<int>(charges.size());
    std::set<int> uniq;
    for (int qi : ctx.selected_charges) {
        if (qi >= 0 && qi < nq) uniq.insert(qi);
    }
    if (uniq.empty() && nq > 0) {
        const double targets[4] = {1500.0, 3000.0, 6000.0, 9000.0};
        for (double tq : targets) {
            int best_k = 0;
            double best_d = (std::numeric_limits<double>::max)();
            for (int k = 0; k < nq; ++k) {
                const double d = std::fabs(charges[static_cast<size_t>(k)] - tq);
                if (d < best_d) {
                    best_d = d;
                    best_k = k;
                }
            }
            uniq.insert(best_k);
        }
    }
    return std::vector<int>(uniq.begin(), uniq.end());
}

struct Layout1D {
    PlotFrame frame;
    double stats_x = 0.0;
    double stats_y = 0.0;
    double stats_w = 0.0;
    double stats_h = 0.0;
};

Layout1D make_1d_layout(const PubCanvas& cv, const PubExportConfig& cfg) {
    Layout1D lay{};
    const double W = static_cast<double>(cv.width());
    const double H = static_cast<double>(cv.height());
    const double s = cv.scale();

    const double left = 134.0 * s;
    const double top = cfg.show_atlas_header ? (116.0 * s) : (48.0 * s);
    const double bottom = 112.0 * s;
    const double outer_r = 36.0 * s;

    if (cfg.stats_outside) {
        lay.stats_w = std::max(385.0 * s, W * 0.235);
        const double gap = 26.0 * s;
        lay.frame.x = left;
        lay.frame.y = top;
        lay.frame.w = std::max(240.0, W - left - outer_r - lay.stats_w - gap);
        lay.frame.h = std::max(200.0, H - top - bottom);
        lay.stats_x = lay.frame.x + lay.frame.w + gap;
        lay.stats_y = lay.frame.y;
        lay.stats_h = lay.frame.h;
    } else {
        lay.frame.x = left;
        lay.frame.y = top;
        lay.frame.w = std::max(240.0, W - left - 54.0 * s);
        lay.frame.h = std::max(200.0, H - top - bottom);
    }
    return lay;
}

struct Layout2D {
    PlotFrame frame;
    double cb_x = 0.0;
    double cb_y = 0.0;
    double cb_w = 0.0;
    double cb_h = 0.0;
    double stats_x = 0.0;
    double stats_y = 0.0;
    double stats_w = 0.0;
    double stats_h = 0.0;
};

Layout2D make_2d_layout(const PubCanvas& cv, const PubExportConfig& cfg,
                        int nx, int ny, bool has_colorbar) {
    Layout2D lay{};
    const double W = static_cast<double>(cv.width());
    const double H = static_cast<double>(cv.height());
    const double s = cv.scale();

    const double left = 132.0 * s;
    const double top = cfg.show_atlas_header ? (116.0 * s) : (48.0 * s);
    const double bottom = 112.0 * s;
    const double outer_r = 36.0 * s;

    const double cb_gap = has_colorbar ? (22.0 * s) : 0.0;
    const double cb_total_w = has_colorbar ? (148.0 * s) : 0.0;
    const double stats_gap = cfg.stats_outside ? (24.0 * s) : 0.0;
    const double stats_w = cfg.stats_outside ? std::max(365.0 * s, W * 0.22) : 0.0;

    const double avail_w = std::max(240.0, W - left - outer_r - cb_gap - cb_total_w - stats_gap - stats_w);
    const double avail_h = std::max(200.0, H - top - bottom);

    // Preserve exact physical pixel aspect ratio (nx : ny) inside available area
    const double aspect = (ny > 0) ? (static_cast<double>(nx) / static_cast<double>(ny)) : 1.0;
    double plot_w = avail_w;
    double plot_h = plot_w / aspect;
    if (plot_h > avail_h) {
        plot_h = avail_h;
        plot_w = plot_h * aspect;
    }

    // Center horizontally within available slot if not filling full width
    const double extra_x = std::max(0.0, (avail_w - plot_w) * 0.35);
    lay.frame.x = left + extra_x;
    lay.frame.y = top + (avail_h - plot_h) * 0.5;
    lay.frame.w = plot_w;
    lay.frame.h = plot_h;
    lay.frame.xmin = 0.0;
    lay.frame.xmax = static_cast<double>(nx);
    lay.frame.ymin = 0.0;
    lay.frame.ymax = static_cast<double>(ny);

    if (has_colorbar) {
        lay.cb_x = lay.frame.x + lay.frame.w + cb_gap;
        lay.cb_y = lay.frame.y;
        lay.cb_w = 32.0 * s;
        lay.cb_h = lay.frame.h;
    }
    if (cfg.stats_outside) {
        lay.stats_x = lay.frame.x + lay.frame.w + cb_gap + cb_total_w + stats_gap;
        lay.stats_y = lay.frame.y;
        lay.stats_w = std::max(200.0, W - outer_r - lay.stats_x);
        lay.stats_h = lay.frame.h;
    }
    return lay;
}

void draw_map_overlays(PubCanvas& cv, const PlotFrame& f, const ITKDataset& ds,
                       const PubExportConfig& cfg, const PubExportContext& ctx,
                       bool draw_dead_markers) {
    const double s = cv.scale();
    const int n_cols = ds.info().n_cols;
    const int n_rows = ds.info().n_rows;

    cv.push_clip(f.x, f.y, f.w, f.h);

    if (draw_dead_markers) {
        const auto& dead = ds.dead_pixels();
        const double mr = (dead.size() <= 80) ? (5.2 * s) : (dead.size() <= 400 ? (3.5 * s) : (2.2 * s));
        const double sw = (dead.size() <= 400) ? (1.2 * s) : 0.0;
        for (const auto& dp : dead) {
            const double dx = ctx.axes_row_x ? (dp.row + 0.5) : (dp.col + 0.5);
            const double dy = ctx.axes_row_x ? (dp.col + 0.5) : (dp.row + 0.5);
            cv.draw_marker(f.tx(dx), f.ty(dy), mr, MarkerShape::Square,
                           kColCrimson, kColCrimsonDk, sw, false);
        }
    }

    if (cfg.overlay_regions_on_maps) {
        for (size_t ri = 0; ri < ctx.visible_regions.size(); ++ri) {
            const auto& r = ctx.visible_regions[ri];
            if (!r.visible) continue;
            const int c0 = std::clamp(std::min(r.col_min, r.col_max), 0, n_cols - 1);
            const int c1 = std::clamp(std::max(r.col_min, r.col_max), 0, n_cols - 1);
            const int r0 = std::clamp(std::min(r.row_min, r.row_max), 0, n_rows - 1);
            const int r1 = std::clamp(std::max(r.row_min, r.row_max), 0, n_rows - 1);

            const double x0 = ctx.axes_row_x ? f.tx(static_cast<double>(r0)) : f.tx(static_cast<double>(c0));
            const double x1 = ctx.axes_row_x ? f.tx(static_cast<double>(r1 + 1)) : f.tx(static_cast<double>(c1 + 1));
            const double y_top = ctx.axes_row_x ? f.ty(static_cast<double>(c1 + 1)) : f.ty(static_cast<double>(r1 + 1));
            const double y_bot = ctx.axes_row_x ? f.ty(static_cast<double>(c0)) : f.ty(static_cast<double>(r0));

            const ColorRGBA col = pub_color_from_float4(r.color, ri);
            // White halo + crisp colored ROI outline
            cv.stroke_rect(x0, y_top, x1 - x0, y_bot - y_top, kColWhite.with_alpha(230), 4.2 * s);
            cv.stroke_rect(x0, y_top, x1 - x0, y_bot - y_top, col, 2.2 * s);

            // Crisp white pill label inside top-left of ROI
            const std::string tag = truncate_label(r.name.empty() ? ("ROI " + std::to_string(ri + 1)) : r.name, 22);
            const double tfs = 15.5 * s;
            const double tw = estimate_text_width(tag, tfs, true) + 12.0 * s;
            const double th = 22.0 * s;
            const double min_lx = f.x + 4.0 * s;
            const double min_ly = f.y + 4.0 * s;
            const double lx = std::clamp(x0 + 5.0 * s, min_lx, std::max(min_lx, f.x + f.w - tw - 4.0 * s));
            const double ly = std::clamp(y_top + 5.0 * s, min_ly, std::max(min_ly, f.y + f.h - th - 4.0 * s));
            cv.fill_rect(lx, ly, tw, th, kColWhite.with_alpha(232));
            cv.stroke_rect(lx, ly, tw, th, col, 1.3 * s);
            cv.draw_text(lx + 6.0 * s, ly + th * 0.5, tag, tfs, kColBlack, AlignH::Left, AlignV::Middle, true);
        }
    }

    if (cfg.overlay_pixels_on_maps) {
        for (size_t pi = 0; pi < ctx.pinned_pixels.size(); ++pi) {
            const auto& p = ctx.pinned_pixels[pi];
            if (p.col < 0 || p.col >= n_cols || p.row < 0 || p.row >= n_rows) continue;
            const double px = f.tx(ctx.axes_row_x ? (p.row + 0.5) : (p.col + 0.5));
            const double py = f.ty(ctx.axes_row_x ? (p.col + 0.5) : (p.row + 0.5));
            const ColorRGBA col = pub_color_from_float4(p.color, pi + 1);
            const double arm = 12.0 * s;

            // White halo crosshair + colored inner crosshair
            cv.draw_line(px - arm, py, px + arm, py, kColWhite, 4.0 * s);
            cv.draw_line(px, py - arm, px, py + arm, kColWhite, 4.0 * s);
            cv.draw_line(px - arm, py, px + arm, py, col, 2.0 * s);
            cv.draw_line(px, py - arm, px, py + arm, col, 2.0 * s);
            cv.draw_marker(px, py, 5.2 * s, MarkerShape::Circle, kColWhite, col, 2.0 * s, true);

            const std::string tag = "(" + std::to_string(p.col) + "," + std::to_string(p.row) + ")";
            const double tfs = 14.5 * s;
            const double tw = estimate_text_width(tag, tfs, true) + 10.0 * s;
            const double th = 20.0 * s;
            double lx = px + 11.0 * s;
            double ly = py - th - 5.0 * s;
            if (lx + tw > f.x + f.w - 4.0 * s) lx = px - tw - 11.0 * s;
            if (ly < f.y + 4.0 * s) ly = py + 8.0 * s;
            cv.fill_rect(lx, ly, tw, th, kColWhite.with_alpha(235));
            cv.stroke_rect(lx, ly, tw, th, col, 1.3 * s);
            cv.draw_text(lx + 5.0 * s, ly + th * 0.5, tag, tfs, kColBlack, AlignH::Left, AlignV::Middle, true);
        }
    }

    cv.pop_clip();
}

// ============================================================================
// Diagram 01: 2D Whole-Chip ToT Map @ Selected Q
// ============================================================================

void render_chip_tot_map(PubCanvas& cv, const ITKDataset& ds,
                         const PubExportConfig& cfg, const PubExportContext& ctx) {
    const auto& info = ds.info();
    const int qi = clamp_charge_idx(ds, ctx.charge_idx);
    const float* slice = ds.chip_map_ptr(qi, ctx.data_mode);
    const int nx = ctx.axes_row_x ? info.n_rows : info.n_cols;
    const int ny = ctx.axes_row_x ? info.n_cols : info.n_rows;

    double zmin = 0.0;
    double zmax = 15.0;
    if (!ctx.fixed_scale && slice) {
        double fmin = (std::numeric_limits<double>::max)();
        double fmax = -(std::numeric_limits<double>::max)();
        for (int i = 0; i < info.total_pixels; ++i) {
            const float v = slice[i];
            if (std::isfinite(v) && ((ctx.include_zero && v >= 0.0f) || v > 0.0f)) {
                if (v < fmin) fmin = v;
                if (v > fmax) fmax = v;
            }
        }
        if (std::isfinite(fmin) && std::isfinite(fmax) && fmax > fmin + 1e-4) {
            zmin = fmin;
            zmax = fmax;
        }
    }

    const ColormapLUT& lut = get_colormap_lut(ctx.colormap);
    std::vector<uint8_t> rgba(static_cast<size_t>(nx) * static_cast<size_t>(ny) * 4u, 255u);
    const double zspan = (zmax > zmin) ? (zmax - zmin) : 1.0;

    for (int col = 0; col < info.n_cols; ++col) {
        for (int row = 0; row < info.n_rows; ++row) {
            const int ix = ctx.axes_row_x ? row : col;
            const int iy = ctx.axes_row_x ? (info.n_cols - 1 - col) : (info.n_rows - 1 - row);
            const size_t dst = (static_cast<size_t>(iy) * static_cast<size_t>(nx) + static_cast<size_t>(ix)) * 4u;
            const float v = slice ? slice[static_cast<size_t>(col) * static_cast<size_t>(info.n_rows) + static_cast<size_t>(row)]
                                  : std::numeric_limits<float>::quiet_NaN();
            if (!std::isfinite(v) || (!ctx.include_zero && v <= 0.0f) || v < 0.0f) {
                rgba[dst + 0] = kColMissing.r;
                rgba[dst + 1] = kColMissing.g;
                rgba[dst + 2] = kColMissing.b;
                rgba[dst + 3] = 255u;
            } else {
                const double norm = std::clamp((static_cast<double>(v) - zmin) / zspan, 0.0, 1.0);
                const int li = static_cast<int>(norm * 255.0 + 0.5);
                const uint32_t packed = lut.rgba[std::clamp(li, 0, 255)];
                rgba[dst + 0] = static_cast<uint8_t>(packed & 0xFFu);
                rgba[dst + 1] = static_cast<uint8_t>((packed >> 8) & 0xFFu);
                rgba[dst + 2] = static_cast<uint8_t>((packed >> 16) & 0xFFu);
                rgba[dst + 3] = 255u;
            }
        }
    }

    const Layout2D lay = make_2d_layout(cv, cfg, nx, ny, true);
    const std::string sub = build_auto_subtitle(ds, cfg, ctx, true);
    draw_atlas_header(cv, cfg, sub, lay.frame.x,
                      cfg.stats_outside ? (lay.stats_x + lay.stats_w) : (lay.cb_x + 148.0 * cv.scale()),
                      "Whole-Chip ToT Map");

    cv.draw_raster_rgba(lay.frame.x, lay.frame.y, lay.frame.w, lay.frame.h, rgba.data(), nx, ny);
    draw_map_overlays(cv, lay.frame, ds, cfg, ctx, cfg.overlay_dead_on_tot);

    const TickSpec xt = compute_nice_ticks(0.0, static_cast<double>(nx), 8, true);
    const TickSpec yt = compute_nice_ticks(0.0, static_cast<double>(ny), 8, true);
    draw_axis_frame(cv, lay.frame, xt, yt,
                    ctx.axes_row_x ? "Row Index" : "Column Index",
                    ctx.axes_row_x ? "Column Index" : "Row Index",
                    false);
    draw_colorbar(cv, lay.cb_x, lay.cb_y, lay.cb_w, lay.cb_h, lut, zmin, zmax, "ToT [BC]");

    if (cfg.stats_outside) {
        const DetailedChargeStats st = ds.compute_chip_summary(qi, ctx.data_mode, ctx.include_zero);
        const auto& sp = st.summary;
        std::vector<StatsSection> secs;
        StatsSection s0{};
        s0.header = "Whole-Chip Summary";
        s0.rows = {
            {"Charge Q", fmt_charge_e(sp.charge)},
            {"N Pixels", fmt_int_commas(info.total_pixels)},
            {"Active (ToT>0)", fmt_int_commas(sp.active_count)},
            {"Zero (ToT=0)", fmt_int_commas(sp.zero_count)},
            {"Missing (NaN)", fmt_int_commas(sp.missing_count)},
            {"Active Frac.", fmt_fixed(sp.hit_eff_pct, 2) + " %"}
        };
        if (sp.missing_count > 0) {
            s0.rows.push_back({"Active (present)", fmt_fixed(sp.present_active_pct, 2) + " %"});
        }
        s0.rows.push_back({"Mean +/- sigma", sp.has_value ? (fmt_fixed(sp.mean, 3) + " +/- " + fmt_fixed(sp.std_dev, 3) + " BC") : "N/A"});
        s0.rows.push_back({"Median", sp.has_value ? (fmt_fixed(sp.median, 3) + " BC") : "N/A"});
        s0.rows.push_back({"Min / Max", sp.has_value ? (fmt_fixed(sp.min_val, 2) + " / " + fmt_fixed(sp.max_val, 2) + " BC") : "N/A"});
        if (st.hist_overflow > 0) {
            s0.rows.push_back({"Overflow (>=16 BC)", fmt_int_commas(st.hist_overflow)});
        }
        s0.rows.push_back({"Always-Dead", fmt_int_commas(info.total_dead_pixels)});
        secs.push_back(std::move(s0));

        if (!ctx.visible_regions.empty()) {
            const auto eff = get_effective_visible_regions(ds, ctx);
            const auto bundle = ds.compare_regions(eff, {qi}, ctx.data_mode, ctx.include_zero);
            const size_t max_show = std::min<size_t>(bundle.regions.size(), 4);
            for (size_t i = 0; i < max_show; ++i) {
                const auto& rr = bundle.regions[i];
                const auto& rs = rr.at_charges[0].summary;
                StatsSection sr{};
                sr.header = rr.region.name;
                sr.has_accent = true;
                sr.accent = pub_color_from_float4(rr.region.color, i);
                sr.rows = {
                    {"N Pixels", fmt_int_commas(rr.n_pixels)},
                    {"Mean +/- sigma", rs.has_value ? (fmt_fixed(rs.mean, 3) + " +/- " + fmt_fixed(rs.std_dev, 3) + " BC") : "N/A"},
                    {"Active% / Dead", fmt_fixed(rs.hit_eff_pct, 1) + "% / " + std::to_string(rr.n_dead_all_pulses)}
                };
                secs.push_back(std::move(sr));
            }
        }
        draw_external_stats_panel(cv, lay.stats_x, lay.stats_y, lay.stats_w, lay.stats_h,
                                  "Empirical Statistics", secs);
    }
}

// ============================================================================
// Diagram 02: 2D Turn-on Q (ToT > 0) Map
// ============================================================================

void render_least_charge_map(PubCanvas& cv, const ITKDataset& ds,
                             const PubExportConfig& cfg, const PubExportContext& ctx) {
    const auto& info = ds.info();
    const float* lc = ds.least_charge_ptr();
    const int nx = ctx.axes_row_x ? info.n_rows : info.n_cols;
    const int ny = ctx.axes_row_x ? info.n_cols : info.n_rows;

    std::vector<float> finite_vals;
    finite_vals.reserve(static_cast<size_t>(info.total_pixels));
    double sum = 0.0;
    double zmin = (std::numeric_limits<double>::max)();
    double zmax = -(std::numeric_limits<double>::max)();
    if (lc) {
        for (int i = 0; i < info.total_pixels; ++i) {
            const float v = lc[i];
            if (std::isfinite(v) && v >= 0.0f) {
                finite_vals.push_back(v);
                sum += static_cast<double>(v);
                if (v < zmin) zmin = v;
                if (v > zmax) zmax = v;
            }
        }
    }
    const bool has_lc = !finite_vals.empty();
    double mean = 0.0, sd = 0.0, med = 0.0;
    double true_min = 0.0, true_max = 0.0;
    if (has_lc) {
        true_min = zmin;
        true_max = zmax;
        mean = sum / static_cast<double>(finite_vals.size());
        double sq = 0.0;
        for (float v : finite_vals) {
            const double d = static_cast<double>(v) - mean;
            sq += d * d;
        }
        sd = (finite_vals.size() > 1)
            ? std::sqrt(sq / static_cast<double>(finite_vals.size() - 1))
            : 0.0;
        const size_t mid = finite_vals.size() / 2;
        std::nth_element(finite_vals.begin(), finite_vals.begin() + static_cast<ptrdiff_t>(mid), finite_vals.end());
        if (finite_vals.size() % 2 == 1) {
            med = finite_vals[mid];
        } else {
            const float hi = finite_vals[mid];
            const float lo = *std::max_element(finite_vals.begin(), finite_vals.begin() + static_cast<ptrdiff_t>(mid));
            med = 0.5 * (static_cast<double>(lo) + static_cast<double>(hi));
        }
        if (zmax <= zmin) {
            zmin = std::max(0.0, zmin - 500.0);
            zmax = zmax + 500.0;
        }
    } else {
        zmin = 0.0;
        zmax = (!info.charges.empty()) ? info.charges.back() : 10000.0;
    }

    const ColormapId cm = ctx.colormap;
    const ColormapLUT& lut = get_colormap_lut(cm);
    const bool paint_dead_in_raster = (ds.dead_pixels().size() > 200);
    std::vector<uint8_t> rgba(static_cast<size_t>(nx) * static_cast<size_t>(ny) * 4u, 255u);
    const double zspan = (zmax > zmin) ? (zmax - zmin) : 1.0;

    for (int col = 0; col < info.n_cols; ++col) {
        for (int row = 0; row < info.n_rows; ++row) {
            const int ix = ctx.axes_row_x ? row : col;
            const int iy = ctx.axes_row_x ? (info.n_cols - 1 - col) : (info.n_rows - 1 - row);
            const size_t dst = (static_cast<size_t>(iy) * static_cast<size_t>(nx) + static_cast<size_t>(ix)) * 4u;
            const float v = lc ? lc[static_cast<size_t>(col) * static_cast<size_t>(info.n_rows) + static_cast<size_t>(row)]
                               : std::numeric_limits<float>::quiet_NaN();
            if (!std::isfinite(v) || v < 0.0f) {
                const ColorRGBA c = paint_dead_in_raster ? kColCrimson : kColMissing;
                rgba[dst + 0] = c.r;
                rgba[dst + 1] = c.g;
                rgba[dst + 2] = c.b;
                rgba[dst + 3] = 255u;
            } else {
                const double norm = std::clamp((static_cast<double>(v) - zmin) / zspan, 0.0, 1.0);
                const int li = static_cast<int>(norm * 255.0 + 0.5);
                const uint32_t packed = lut.rgba[std::clamp(li, 0, 255)];
                rgba[dst + 0] = static_cast<uint8_t>(packed & 0xFFu);
                rgba[dst + 1] = static_cast<uint8_t>((packed >> 8) & 0xFFu);
                rgba[dst + 2] = static_cast<uint8_t>((packed >> 16) & 0xFFu);
                rgba[dst + 3] = 255u;
            }
        }
    }

    const Layout2D lay = make_2d_layout(cv, cfg, nx, ny, true);
    const std::string sub = build_dataset_only_subtitle(ds, cfg);
    draw_atlas_header(cv, cfg, sub, lay.frame.x,
                      cfg.stats_outside ? (lay.stats_x + lay.stats_w) : (lay.cb_x + 148.0 * cv.scale()),
                      "Turn-on Q (ToT > 0) Map");

    cv.draw_raster_rgba(lay.frame.x, lay.frame.y, lay.frame.w, lay.frame.h, rgba.data(), nx, ny);
    draw_map_overlays(cv, lay.frame, ds, cfg, ctx, !paint_dead_in_raster);

    const TickSpec xt = compute_nice_ticks(0.0, static_cast<double>(nx), 8, true);
    const TickSpec yt = compute_nice_ticks(0.0, static_cast<double>(ny), 8, true);
    draw_axis_frame(cv, lay.frame, xt, yt,
                    ctx.axes_row_x ? "Row Index" : "Column Index",
                    ctx.axes_row_x ? "Column Index" : "Row Index",
                    false);
    draw_colorbar(cv, lay.cb_x, lay.cb_y, lay.cb_w, lay.cb_h, lut, zmin, zmax, "Turn-on Q [e-]");

    if (cfg.stats_outside) {
        std::vector<StatsSection> secs;
        StatsSection s0{};
        s0.header = "Turn-On Charge (ToT > 0)";
        s0.rows = {
            {"N Pixels", fmt_int_commas(info.total_pixels)},
            {"Turned On", fmt_int_commas(static_cast<int64_t>(finite_vals.size()))},
            {"Always-Dead", fmt_int_commas(info.total_dead_pixels)},
            {"Dead Frac.", fmt_fixed(100.0 * info.total_dead_pixels / std::max(1, info.total_pixels), 3) + " %"},
            {"Mean +/- sigma", has_lc ? (fmt_fixed(mean, 1) + " +/- " + fmt_fixed(sd, 1) + " e-") : "N/A"},
            {"Median", has_lc ? fmt_charge_e(med) : "N/A"},
            {"Min Turn-On", has_lc ? fmt_charge_e(true_min) : "N/A"},
            {"Max Turn-On", has_lc ? fmt_charge_e(true_max) : "N/A"}
        };
        secs.push_back(std::move(s0));

        StatsSection s1{};
        s1.header = "Map Legend";
        s1.has_accent = true;
        s1.accent = kColCrimson;
        s1.rows = {
            {"Crimson", "Always-Dead (ToT = 0)"},
            {"Colormap", colormap_name(cm)}
        };
        secs.push_back(std::move(s1));

        draw_external_stats_panel(cv, lay.stats_x, lay.stats_y, lay.stats_w, lay.stats_h,
                                  "Empirical Turn-On Stats", secs);
    }
}

// ============================================================================
// Diagram 03: 2D Always-Dead Pixels Map (ToT = 0 across all pulses)
// ============================================================================

void render_always_dead_map(PubCanvas& cv, const ITKDataset& ds,
                            const PubExportConfig& cfg, const PubExportContext& ctx) {
    const auto& info = ds.info();
    const auto& dead = ds.dead_pixels();
    const int nx = ctx.axes_row_x ? info.n_rows : info.n_cols;
    const int ny = ctx.axes_row_x ? info.n_cols : info.n_rows;

    const Layout2D lay = make_2d_layout(cv, cfg, nx, ny, false);
    const std::string sub = build_dataset_only_subtitle(ds, cfg);
    draw_atlas_header(cv, cfg, sub, lay.frame.x,
                      cfg.stats_outside ? (lay.stats_x + lay.stats_w) : (lay.frame.x + lay.frame.w),
                      "Always-Dead Pixels (ToT = 0)");

    const TickSpec xt = compute_nice_ticks(0.0, static_cast<double>(nx), 8, true);
    const TickSpec yt = compute_nice_ticks(0.0, static_cast<double>(ny), 8, true);
    draw_axis_frame(cv, lay.frame, xt, yt,
                    ctx.axes_row_x ? "Row Index" : "Column Index",
                    ctx.axes_row_x ? "Column Index" : "Row Index",
                    true, true);

    const double s = cv.scale();
    cv.push_clip(lay.frame.x, lay.frame.y, lay.frame.w, lay.frame.h);

    // Optional reference column guide on Always-Dead Map
    if (cfg.show_col250_guide && cfg.ref_col >= 0 && cfg.ref_col < info.n_cols) {
        if (ctx.axes_row_x) {
            const double gy = lay.frame.ty(static_cast<double>(cfg.ref_col) + 0.5);
            cv.draw_line(lay.frame.x, gy, lay.frame.x + lay.frame.w, gy,
                         kColCrimson.with_alpha(150), 1.5 * s, DashStyle::Dashed);
        } else {
            const double gx = lay.frame.tx(static_cast<double>(cfg.ref_col) + 0.5);
            cv.draw_line(gx, lay.frame.y, gx, lay.frame.y + lay.frame.h,
                         kColCrimson.with_alpha(150), 1.5 * s, DashStyle::Dashed);
        }
    }

    // Optional ROI overlays on background
    if (cfg.overlay_regions_on_maps) {
        for (size_t ri = 0; ri < ctx.visible_regions.size(); ++ri) {
            const auto& r = ctx.visible_regions[ri];
            if (!r.visible) continue;
            const int c0 = std::clamp(std::min(r.col_min, r.col_max), 0, info.n_cols - 1);
            const int c1 = std::clamp(std::max(r.col_min, r.col_max), 0, info.n_cols - 1);
            const int r0 = std::clamp(std::min(r.row_min, r.row_max), 0, info.n_rows - 1);
            const int r1 = std::clamp(std::max(r.row_min, r.row_max), 0, info.n_rows - 1);
            const double x0 = ctx.axes_row_x ? lay.frame.tx(static_cast<double>(r0)) : lay.frame.tx(static_cast<double>(c0));
            const double x1 = ctx.axes_row_x ? lay.frame.tx(static_cast<double>(r1 + 1)) : lay.frame.tx(static_cast<double>(c1 + 1));
            const double y_top = ctx.axes_row_x ? lay.frame.ty(static_cast<double>(c1 + 1)) : lay.frame.ty(static_cast<double>(r1 + 1));
            const double y_bot = ctx.axes_row_x ? lay.frame.ty(static_cast<double>(c0)) : lay.frame.ty(static_cast<double>(r0));
            const ColorRGBA col = pub_color_from_float4(r.color, ri);
            cv.stroke_rect(x0, y_top, x1 - x0, y_bot - y_top, col.with_alpha(180), 1.8 * s, DashStyle::Dashed);
        }
    }

    // Optional Pinned Pixel overlays on Always-Dead Map
    if (cfg.overlay_pixels_on_maps && !ctx.pinned_pixels.empty()) {
        for (size_t pi = 0; pi < ctx.pinned_pixels.size(); ++pi) {
            const auto& pin = ctx.pinned_pixels[pi];
            const ColorRGBA col = pub_color_from_float4(pin.color, pi + 1);
            const double px = lay.frame.tx(ctx.axes_row_x ? (pin.row + 0.5) : (pin.col + 0.5));
            const double py = lay.frame.ty(ctx.axes_row_x ? (pin.col + 0.5) : (pin.row + 0.5));
            cv.draw_line(px - 8.0 * s, py, px + 8.0 * s, py, col, 1.8 * s);
            cv.draw_line(px, py - 8.0 * s, px, py + 8.0 * s, col, 1.8 * s);
            cv.draw_marker(px, py, 5.5 * s, MarkerShape::Circle, kColWhite, col, 1.8 * s, true);
        }
    }

    if (dead.size() > 1500) {
        // High-count raster layer so SVG stays compact & fast even for thousands of dead pixels
        std::vector<uint8_t> rgba(static_cast<size_t>(nx) * static_cast<size_t>(ny) * 4u, 0u);
        for (const auto& dp : dead) {
            const int ix = ctx.axes_row_x ? dp.row : dp.col;
            const int iy = ctx.axes_row_x ? (info.n_cols - 1 - dp.col) : (info.n_rows - 1 - dp.row);
            if (ix < 0 || ix >= nx || iy < 0 || iy >= ny) continue;
            const size_t dst = (static_cast<size_t>(iy) * static_cast<size_t>(nx) + static_cast<size_t>(ix)) * 4u;
            rgba[dst + 0] = kColCrimson.r;
            rgba[dst + 1] = kColCrimson.g;
            rgba[dst + 2] = kColCrimson.b;
            rgba[dst + 3] = 255u;
        }
        cv.draw_raster_rgba(lay.frame.x, lay.frame.y, lay.frame.w, lay.frame.h, rgba.data(), nx, ny);
    } else {
        const double mr = (dead.size() <= 60) ? (5.8 * s) : (dead.size() <= 400 ? (3.8 * s) : (2.5 * s));
        const double sw = (dead.size() <= 400) ? (1.4 * s) : 0.7 * s;
        for (const auto& dp : dead) {
            const double px = lay.frame.tx(ctx.axes_row_x ? (dp.row + 0.5) : (dp.col + 0.5));
            const double py = lay.frame.ty(ctx.axes_row_x ? (dp.col + 0.5) : (dp.row + 0.5));
            cv.draw_marker(px, py, mr, MarkerShape::Square, kColCrimson, kColCrimsonDk, sw, false);
        }

        // Smart anti-overlap coordinate callouts when total_dead <= 40
        if (cfg.show_dead_labels && !dead.empty() && dead.size() <= 40) {
            struct Box { double x0, y0, x1, y1; };
            std::vector<Box> placed;
            const double lfs = 13.0 * s;
            const double lh = 17.5 * s;

            for (const auto& dp : dead) {
                const double px = lay.frame.tx(ctx.axes_row_x ? (dp.row + 0.5) : (dp.col + 0.5));
                const double py = lay.frame.ty(ctx.axes_row_x ? (dp.col + 0.5) : (dp.row + 0.5));
                const std::string tag = "(" + std::to_string(dp.col) + "," + std::to_string(dp.row) + ")";
                const double lw = estimate_text_width(tag, lfs, true) + 8.0 * s;

                // Spiral candidate offsets (nearest first, expanding outward cleanly)
                Box best{px + 10.0 * s, py - lh - 4.0 * s, px + 10.0 * s + lw, py - 4.0 * s};
                bool found_free = false;
                bool draw_leader = false;

                auto box_inside = [&](const Box& b) {
                    return b.x0 >= lay.frame.x + 4.0 * s && b.x1 <= lay.frame.x + lay.frame.w - 4.0 * s &&
                           b.y0 >= lay.frame.y + 4.0 * s && b.y1 <= lay.frame.y + lay.frame.h - 4.0 * s;
                };
                auto box_free = [&](const Box& b) {
                    for (const auto& p : placed) {
                        if (!(b.x1 + 3.0 * s < p.x0 || b.x0 > p.x1 + 3.0 * s ||
                              b.y1 + 3.0 * s < p.y0 || b.y0 > p.y1 + 3.0 * s)) {
                            return false;
                        }
                    }
                    return true;
                };

                for (int ring = 0; ring < 7 && !found_free; ++ring) {
                    const double dx_r = (10.0 + ring * 52.0) * s;
                    const double dx_l = -(lw + (10.0 + ring * 52.0) * s);
                    const int max_vy = 1 + ring * 2;
                    for (int vy = -max_vy; vy <= max_vy && !found_free; ++vy) {
                        const double dy = (static_cast<double>(vy) * (lh + 4.0 * s)) - lh * 0.5;
                        const double xs[2] = {px + dx_r, px + dx_l};
                        for (int side = 0; side < 2; ++side) {
                            Box cand{xs[side], py + dy, xs[side] + lw, py + dy + lh};
                            if (box_inside(cand) && box_free(cand)) {
                                best = cand;
                                found_free = true;
                                draw_leader = (ring > 0 || std::abs(vy) > 1);
                                break;
                            }
                        }
                    }
                }
                if (draw_leader) {
                    const double lx = (best.x0 > px) ? best.x0 : best.x1;
                    const double ly = (best.y0 + best.y1) * 0.5;
                    cv.draw_line(px, py, lx, ly, kColCrimsonDk.with_alpha(150), 1.0 * s);
                }
                cv.fill_rect(best.x0, best.y0, best.x1 - best.x0, best.y1 - best.y0, kColWhite.with_alpha(238));
                cv.stroke_rect(best.x0, best.y0, best.x1 - best.x0, best.y1 - best.y0, kColCrimsonDk.with_alpha(165), 0.9 * s);
                cv.draw_text(best.x0 + 4.0 * s, (best.y0 + best.y1) * 0.5, tag, lfs,
                             kColTextDark, AlignH::Left, AlignV::Middle, true);
                placed.push_back(best);
            }
        }
    }

    cv.pop_clip();
    // Redraw frame border cleanly on top
    cv.stroke_rect(lay.frame.x, lay.frame.y, lay.frame.w, lay.frame.h, kColBlack, 2.0 * s);

    if (cfg.stats_outside) {
        std::vector<int> dead_col(static_cast<size_t>(info.n_cols), 0);
        std::vector<int> dead_row(static_cast<size_t>(info.n_rows), 0);
        for (const auto& dp : dead) {
            if (dp.col >= 0 && dp.col < info.n_cols) dead_col[static_cast<size_t>(dp.col)]++;
            if (dp.row >= 0 && dp.row < info.n_rows) dead_row[static_cast<size_t>(dp.row)]++;
        }
        int aff_cols = 0, max_c = 0, max_ci = 0;
        for (int c = 0; c < info.n_cols; ++c) {
            if (dead_col[static_cast<size_t>(c)] > 0) ++aff_cols;
            if (dead_col[static_cast<size_t>(c)] > max_c) { max_c = dead_col[static_cast<size_t>(c)]; max_ci = c; }
        }
        int aff_rows = 0, max_r = 0, max_ri = 0;
        for (int r = 0; r < info.n_rows; ++r) {
            if (dead_row[static_cast<size_t>(r)] > 0) ++aff_rows;
            if (dead_row[static_cast<size_t>(r)] > max_r) { max_r = dead_row[static_cast<size_t>(r)]; max_ri = r; }
        }

        const double dead_pct = 100.0 * static_cast<double>(dead.size()) / std::max(1, info.total_pixels);
        std::vector<StatsSection> secs;
        StatsSection s0{};
        s0.header = "Dead Pixel Inventory";
        s0.has_accent = true;
        s0.accent = kColCrimson;
        s0.rows = {
            {"Total Pixels", fmt_int_commas(info.total_pixels)},
            {"Always-Dead", fmt_int_commas(static_cast<int64_t>(dead.size()))},
            {"Dead Frac.", fmt_fixed(dead_pct, 4) + " %"},
            {"Working Frac.", fmt_fixed(100.0 - dead_pct, 4) + " %"},
            {"Affected Cols", fmt_int_commas(aff_cols) + " / " + std::to_string(info.n_cols)},
            {"Peak Col", max_c > 0 ? ("C" + std::to_string(max_ci) + " (" + std::to_string(max_c) + ")") : "None"},
            {"Affected Rows", fmt_int_commas(aff_rows) + " / " + std::to_string(info.n_rows)},
            {"Peak Row", max_r > 0 ? ("R" + std::to_string(max_ri) + " (" + std::to_string(max_r) + ")") : "None"}
        };
        secs.push_back(std::move(s0));

        if (!dead.empty() && dead.size() <= 16) {
            StatsSection s1{};
            s1.header = "Coordinates (Col, Row)";
            for (size_t i = 0; i < dead.size(); ++i) {
                s1.rows.push_back({"#" + std::to_string(i + 1),
                                   "(" + std::to_string(dead[i].col) + ", " + std::to_string(dead[i].row) + ")"});
            }
            secs.push_back(std::move(s1));
        }

        draw_external_stats_panel(cv, lay.stats_x, lay.stats_y, lay.stats_w, lay.stats_h,
                                  "Always-Dead Summary", secs);
    }
}

// ============================================================================
// Diagram 04: Mean ToT vs Injected Charge (Regions) — Strictly Empirical
// ============================================================================

void render_mean_tot_vs_charge(PubCanvas& cv, const ITKDataset& ds,
                               const PubExportConfig& cfg, const PubExportContext& ctx) {
    const auto& info = ds.info();
    const int qi = clamp_charge_idx(ds, ctx.charge_idx);
    const auto regs = get_effective_visible_regions(ds, ctx);
    const auto bundle = ds.compare_regions(regs, {qi}, ctx.data_mode, ctx.include_zero);

    double xmin = (!info.charges.empty()) ? info.charges.front() : 0.0;
    double xmax = (!info.charges.empty()) ? info.charges.back() : 10000.0;
    if (xmax <= xmin) {
        const double pad = std::max(1000.0, xmin * 0.25);
        xmin = std::max(0.0, xmin - pad);
        xmax = xmax + pad;
    } else {
        const double xpad = (xmax - xmin) * 0.04;
        xmin = std::max(0.0, xmin - xpad);
        xmax = xmax + xpad;
    }

    double ymin = 0.0;
    double ymax = 1.0;
    for (const auto& rr : bundle.regions) {
        for (const auto& pt : rr.full_curve) {
            if (!pt.has_value) continue;
            const double hi = pt.mean + (cfg.show_sigma_bars ? pt.std_dev : 0.0);
            if (hi > ymax) ymax = hi;
        }
    }
    ymax = std::ceil(ymax * 1.12);
    if (ymax < 2.0) ymax = 2.0;

    Layout1D lay = make_1d_layout(cv, cfg);
    lay.frame.xmin = xmin;
    lay.frame.xmax = xmax;
    lay.frame.ymin = ymin;
    lay.frame.ymax = ymax;

    const std::string sub = build_auto_subtitle(ds, cfg, ctx, false);
    draw_atlas_header(cv, cfg, sub, lay.frame.x,
                      cfg.stats_outside ? (lay.stats_x + lay.stats_w) : (lay.frame.x + lay.frame.w),
                      "Empirical Mean ToT vs Charge");

    const TickSpec xt = compute_nice_ticks(lay.frame.xmin, lay.frame.xmax, 7, false);
    const TickSpec yt = compute_nice_ticks(lay.frame.ymin, lay.frame.ymax, 6, false);
    draw_axis_frame(cv, lay.frame, xt, yt, "Injected Charge [e-]", "Mean ToT [BC]", true);

    const double s = cv.scale();
    static const MarkerShape kShapes[4] = {
        MarkerShape::Circle, MarkerShape::Square, MarkerShape::Diamond, MarkerShape::Triangle
    };

    cv.push_clip(lay.frame.x, lay.frame.y, lay.frame.w, lay.frame.h);

    // Subtle vertical reference at selected Q
    if (!info.charges.empty()) {
        const double qsel = info.charges[static_cast<size_t>(qi)];
        const double qx = lay.frame.tx(qsel);
        cv.draw_line(qx, lay.frame.y, qx, lay.frame.y + lay.frame.h,
                     kColZeroDash.with_alpha(120), 1.3 * s, DashStyle::Dashed);
    }

    std::vector<LegendItem> legend;
    for (size_t ri = 0; ri < bundle.regions.size(); ++ri) {
        const auto& rr = bundle.regions[ri];
        const ColorRGBA col = pub_color_from_float4(rr.region.color, ri);
        const MarkerShape shp = kShapes[ri % 4];
        std::vector<Pt2> seg;
        std::vector<Pt2> all_pts;

        for (const auto& pt : rr.full_curve) {
            if (!pt.has_value) {
                if (seg.size() >= 2) cv.draw_polyline(seg, col, 2.3 * s);
                seg.clear();
                continue;
            }
            const double px = lay.frame.tx(pt.charge);
            const double py = lay.frame.ty(pt.mean);
            seg.push_back({px, py});
            all_pts.push_back({px, py});
            if (cfg.show_sigma_bars && pt.std_dev > 0.0) {
                // Official CERN ATLASStyle: EndErrorSize(0) clean vertical +/-1 sigma RMS spread bars
                const double py_hi = lay.frame.ty(pt.mean + pt.std_dev);
                const double py_lo = lay.frame.ty(std::max(0.0, pt.mean - pt.std_dev));
                cv.draw_line(px, py_lo, px, py_hi, col.with_alpha(185), 1.6 * s);
            }
        }
        if (seg.size() >= 2) cv.draw_polyline(seg, col, 2.3 * s);
        for (const auto& p : all_pts) {
            cv.draw_marker(p.x, p.y, 4.6 * s, shp, col, kColWhite, 1.0 * s, false);
        }

        LegendItem li{};
        li.label = rr.region.name + (cfg.show_sigma_bars ? " (mean +/- 1 sigma RMS)" : " (mean)");
        li.color = col;
        li.marker = shp;
        li.draw_line = true;
        legend.push_back(std::move(li));
    }

    cv.pop_clip();
    draw_legend(cv, lay.frame, legend, LegendCorner::UpperLeft);

    if (cfg.stats_outside) {
        std::vector<StatsSection> secs;
        const double qsel = (!info.charges.empty()) ? info.charges[static_cast<size_t>(qi)] : 0.0;
        for (size_t ri = 0; ri < bundle.regions.size(); ++ri) {
            const auto& rr = bundle.regions[ri];
            const auto& sp = rr.at_charges[0].summary;
            StatsSection sec{};
            sec.header = rr.region.name;
            sec.has_accent = true;
            sec.accent = pub_color_from_float4(rr.region.color, ri);
            sec.rows = {
                {"N Pixels", fmt_int_commas(rr.n_pixels)},
                {"Mean +/- sigma", sp.has_value ? (fmt_fixed(sp.mean, 3) + " +/- " + fmt_fixed(sp.std_dev, 3) + " BC") : "N/A"},
                {"Median", sp.has_value ? (fmt_fixed(sp.median, 3) + " BC") : "N/A"},
                {"Active Frac.", fmt_fixed(sp.hit_eff_pct, 2) + " %"}
            };
            if (sp.missing_count > 0) {
                sec.rows.push_back({"Active (present)", fmt_fixed(sp.present_active_pct, 2) + " %"});
            }
            sec.rows.push_back({"Always-Dead", fmt_int_commas(rr.n_dead_all_pulses)});
            secs.push_back(std::move(sec));
        }
        draw_external_stats_panel(cv, lay.stats_x, lay.stats_y, lay.stats_w, lay.stats_h,
                                  "Metrics @ Q = " + fmt_charge_e(qsel), secs);
    }
}

// ============================================================================
// Diagram 05: Delta <ToT> Difference (Region B - Region A) vs Charge
// ============================================================================

void render_delta_tot_vs_charge(PubCanvas& cv, const ITKDataset& ds,
                                const PubExportConfig& cfg, const PubExportContext& ctx,
                                int idx_a, int idx_b) {
    const auto& info = ds.info();
    const int qi = clamp_charge_idx(ds, ctx.charge_idx);
    const RegionDef regA = ctx.visible_regions[static_cast<size_t>(idx_a)];
    const RegionDef regB = ctx.visible_regions[static_cast<size_t>(idx_b)];
    const auto bundle = ds.compare_regions({regA, regB}, {qi}, ctx.data_mode, ctx.include_zero);
    const auto& cA = bundle.regions[0].full_curve;
    const auto& cB = bundle.regions[1].full_curve;

    struct DeltaPt {
        double q = 0.0;
        double d = 0.0;
        double se = 0.0;
        bool se_valid = false;
        bool valid_gap = false; // starts a new segment if previous charge was missing
    };
    std::vector<DeltaPt> data_pts;
    double dmin = 0.0, dmax = 0.0;
    double max_abs_delta = -1.0, max_abs_val = 0.0, max_abs_q = 0.0;
    bool has_sel = false;
    bool has_sel_ratio = false;
    bool sel_se_valid = false;
    bool any_overlapping = false;
    double sel_delta = 0.0, sel_se = 0.0, sel_ratio = 0.0;
    bool prev_missing = false;

    const size_t nq = std::min(cA.size(), cB.size());
    for (size_t k = 0; k < nq; ++k) {
        if (!cA[k].has_value || !cB[k].has_value) {
            if (!data_pts.empty()) prev_missing = true;
            continue;
        }
        const double d = cB[k].mean - cA[k].mean;
        double se = 0.0;
        bool se_ok = false;
        bool overlap = false;
        ds.compute_pairwise_delta_se(regA, regB, static_cast<int>(k), ctx.data_mode, ctx.include_zero,
                                     cA[k], cB[k], se, se_ok, overlap);
        if (overlap) any_overlapping = true;
        data_pts.push_back({cA[k].charge, d, se, se_ok, prev_missing});
        prev_missing = false;

        const double se_pad = se_ok ? se : 0.0;
        if (data_pts.size() == 1) {
            dmin = std::min(0.0, d - se_pad);
            dmax = std::max(0.0, d + se_pad);
        } else {
            dmin = std::min(dmin, d - se_pad);
            dmax = std::max(dmax, d + se_pad);
        }
        if (std::fabs(d) > max_abs_delta) {
            max_abs_delta = std::fabs(d);
            max_abs_val = d;
            max_abs_q = cA[k].charge;
        }
        if (static_cast<int>(k) == qi) {
            has_sel = true;
            sel_delta = d;
            sel_se = se;
            sel_se_valid = se_ok;
            if (std::fabs(cA[k].mean) > 1e-12) {
                has_sel_ratio = true;
                sel_ratio = cB[k].mean / cA[k].mean;
            }
        }
    }

    double xmin = (!info.charges.empty()) ? info.charges.front() : 0.0;
    double xmax = (!info.charges.empty()) ? info.charges.back() : 10000.0;
    if (xmax <= xmin) {
        const double pad = std::max(1000.0, xmin * 0.25);
        xmin = std::max(0.0, xmin - pad);
        xmax = xmax + pad;
    } else {
        const double xpad = (xmax - xmin) * 0.04;
        xmin = std::max(0.0, xmin - xpad);
        xmax += xpad;
    }

    double yspan = dmax - dmin;
    if (yspan < 0.1) yspan = 0.5;
    // Extra bottom room so lower-right legend sits unobstructed above zero line when needed
    const double ymin = dmin - yspan * 0.24;
    const double ymax = dmax + yspan * 0.22;

    Layout1D lay = make_1d_layout(cv, cfg);
    lay.frame.xmin = xmin;
    lay.frame.xmax = xmax;
    lay.frame.ymin = ymin;
    lay.frame.ymax = ymax;

    const double s = cv.scale();
    const std::string sub = build_auto_subtitle(ds, cfg, ctx, false);
    draw_atlas_header(cv, cfg, sub, lay.frame.x,
                      cfg.stats_outside ? (lay.stats_x + lay.stats_w) : (lay.frame.x + lay.frame.w),
                      "Region Difference vs Charge");

    const TickSpec xt = compute_nice_ticks(xmin, xmax, 7, false);
    const TickSpec yt = compute_nice_ticks(lay.frame.ymin, lay.frame.ymax, 6, false);
    draw_axis_frame(cv, lay.frame, xt, yt, "Injected Charge [e-]",
                    "Delta <ToT> (B - A) [BC]", true);

    cv.push_clip(lay.frame.x, lay.frame.y, lay.frame.w, lay.frame.h);

    const double y0 = lay.frame.ty(0.0);
    cv.draw_line(lay.frame.x, y0, lay.frame.x + lay.frame.w, y0, kColZeroDash, 1.8 * s, DashStyle::Dashed);

    if (!info.charges.empty()) {
        const double qx = lay.frame.tx(info.charges[static_cast<size_t>(qi)]);
        cv.draw_line(qx, lay.frame.y, qx, lay.frame.y + lay.frame.h,
                     kColZeroDash.with_alpha(110), 1.3 * s, DashStyle::Dashed);
    }

    std::vector<Pt2> seg;
    std::vector<Pt2> all_sp;
    all_sp.reserve(data_pts.size());
    for (const auto& dp : data_pts) {
        const double px = lay.frame.tx(dp.q);
        const double py = lay.frame.ty(dp.d);
        if (dp.valid_gap && !seg.empty()) {
            if (seg.size() >= 2) cv.draw_polyline(seg, kColCrimson, 2.4 * s);
            seg.clear();
        }
        seg.push_back({px, py});
        all_sp.push_back({px, py});
    }
    if (seg.size() >= 2) cv.draw_polyline(seg, kColCrimson, 2.4 * s);
    for (const auto& sp : all_sp) {
        cv.draw_marker(sp.x, sp.y, 3.8 * s, MarkerShape::Circle, kColCrimson, kColWhite, 0.9 * s, false);
    }
    // Draw +/-1 Stat. SE bars on top when enabled
    if (cfg.show_delta_se_bars) {
        for (const auto& dp : data_pts) {
            if (!dp.se_valid || dp.se <= 0.0) continue;
            const double px = lay.frame.tx(dp.q);
            const double py_lo = lay.frame.ty(dp.d - dp.se);
            const double py_hi = lay.frame.ty(dp.d + dp.se);
            const double bar_px = std::fabs(py_lo - py_hi);
            cv.draw_line(px, py_lo, px, py_hi, kColCrimsonDk, 1.8 * s);
            if (bar_px >= 3.8 * s) {
                const double cap = 3.0 * s;
                cv.draw_line(px - cap, py_lo, px + cap, py_lo, kColCrimsonDk, 1.4 * s);
                cv.draw_line(px - cap, py_hi, px + cap, py_hi, kColCrimsonDk, 1.4 * s);
            }
        }
    }

    cv.pop_clip();

    std::vector<LegendItem> leg;
    {
        LegendItem li{};
        li.label = "Mean(" + regB.name + ") - Mean(" + regA.name + ")" +
                   (cfg.show_delta_se_bars ? " (+/- 1 Stat. SE)" : "");
        li.color = kColCrimson;
        li.marker = MarkerShape::Circle;
        li.draw_line = true;
        leg.push_back(std::move(li));
    }
    {
        LegendItem li{};
        li.label = "Zero Offset (Delta = 0 BC)";
        li.color = kColZeroDash;
        li.marker = MarkerShape::None;
        li.dash = DashStyle::Dashed;
        li.draw_line = true;
        leg.push_back(std::move(li));
    }
    draw_legend(cv, lay.frame, leg, LegendCorner::LowerRight);

    if (cfg.stats_outside) {
        const double qsel = (!info.charges.empty()) ? info.charges[static_cast<size_t>(qi)] : 0.0;
        std::vector<StatsSection> secs;

        StatsSection s0{};
        s0.header = "Difference Summary";
        s0.has_accent = true;
        s0.accent = kColCrimson;
        s0.rows = {
            {"Selected Q", fmt_charge_e(qsel)},
            {"Delta @ Q", has_sel ? (fmt_fixed(sel_delta, 4) + " BC") : "N/A"},
            {"Stat. SE @ Q", (has_sel && sel_se_valid) ? ("+/- " + fmt_fixed(sel_se, 4) + " BC") : "N/A"},
            {"Ratio B/A @ Q", (has_sel && has_sel_ratio) ? fmt_fixed(sel_ratio, 4) : "N/A"},
            {"Max |Delta|", (max_abs_delta >= 0.0) ? (fmt_fixed(max_abs_val, 4) + " BC") : "N/A"},
            {"Peak Charge", (max_abs_delta >= 0.0) ? fmt_charge_e(max_abs_q) : "N/A"}
        };
        if (any_overlapping) {
            s0.rows.push_back({"Regions", "Overlapping (cov-adjusted)"});
        }
        secs.push_back(std::move(s0));

        const auto& sA = bundle.regions[0].at_charges[0].summary;
        StatsSection s1{};
        s1.header = "Region A: " + regA.name;
        s1.has_accent = true;
        s1.accent = pub_color_from_float4(regA.color, 0);
        s1.rows = {
            {"Bounds", "C" + std::to_string(regA.col_min) + "-" + std::to_string(regA.col_max) +
                       " R" + std::to_string(regA.row_min) + "-" + std::to_string(regA.row_max)},
            {"N Pixels", fmt_int_commas(bundle.regions[0].n_pixels)},
            {"Mean @ Q", sA.has_value ? (fmt_fixed(sA.mean, 3) + " +/- " + fmt_fixed(sA.std_dev, 3) + " BC") : "N/A"}
        };
        secs.push_back(std::move(s1));

        const auto& sB = bundle.regions[1].at_charges[0].summary;
        StatsSection s2{};
        s2.header = "Region B: " + regB.name;
        s2.has_accent = true;
        s2.accent = pub_color_from_float4(regB.color, 1);
        s2.rows = {
            {"Bounds", "C" + std::to_string(regB.col_min) + "-" + std::to_string(regB.col_max) +
                       " R" + std::to_string(regB.row_min) + "-" + std::to_string(regB.row_max)},
            {"N Pixels", fmt_int_commas(bundle.regions[1].n_pixels)},
            {"Mean @ Q", sB.has_value ? (fmt_fixed(sB.mean, 3) + " +/- " + fmt_fixed(sB.std_dev, 3) + " BC") : "N/A"}
        };
        secs.push_back(std::move(s2));

        draw_external_stats_panel(cv, lay.stats_x, lay.stats_y, lay.stats_w, lay.stats_h,
                                  "Pairwise Comparison", secs);
    }
}

// ============================================================================
// Step-Histogram Drawing Helper (0..15.5 BC, 0.1-BC bins)
// ============================================================================

void draw_step_histogram(PubCanvas& cv, const PlotFrame& f,
                         const std::vector<double>& vals, int max_bins,
                         ColorRGBA col, double stroke_w, uint8_t fill_alpha) {
    const int nb = std::min(max_bins, static_cast<int>(vals.size()));
    if (nb <= 0) return;

    std::vector<Pt2> step_pts;
    step_pts.reserve(static_cast<size_t>(nb) * 2u + 2u);
    step_pts.push_back({f.tx(HIST_MIN), f.ty(0.0)});
    for (int b = 0; b < nb; ++b) {
        const double x0 = HIST_MIN + static_cast<double>(b) * HIST_WIDTH;
        const double x1 = x0 + HIST_WIDTH;
        const double yv = std::max(0.0, vals[static_cast<size_t>(b)]);
        step_pts.push_back({f.tx(x0), f.ty(yv)});
        step_pts.push_back({f.tx(x1), f.ty(yv)});
    }
    step_pts.push_back({f.tx(HIST_MIN + static_cast<double>(nb) * HIST_WIDTH), f.ty(0.0)});

    if (fill_alpha > 0) {
        cv.fill_polygon(step_pts, col.with_alpha(fill_alpha));
    }
    cv.draw_polyline(step_pts, col, stroke_w);
}

// ============================================================================
// Diagram 06: Region ToT Distributions (0.1 BC Step Histograms)
// ============================================================================

void render_region_tot_dist(PubCanvas& cv, const ITKDataset& ds,
                            const PubExportConfig& cfg, const PubExportContext& ctx) {
    const int qi = clamp_charge_idx(ds, ctx.charge_idx);
    const auto regs = get_effective_visible_regions(ds, ctx);
    const auto bundle = ds.compare_regions(regs, {qi}, ctx.data_mode, ctx.include_zero);

    const int n_show_bins = HIST_BINS; // 0.0 .. 16.0 BC
    double ymax = 0.0;
    std::vector<std::vector<double>> series(bundle.regions.size());
    for (size_t ri = 0; ri < bundle.regions.size(); ++ri) {
        const auto& dc = bundle.regions[ri].at_charges[0];
        series[ri].resize(static_cast<size_t>(n_show_bins), 0.0);
        for (int b = 0; b < n_show_bins && b < HIST_BINS; ++b) {
            const double v = cfg.hist_as_density ? dc.hist_density[static_cast<size_t>(b)]
                                                 : static_cast<double>(dc.hist_counts[static_cast<size_t>(b)]);
            series[ri][static_cast<size_t>(b)] = v;
            if (v > ymax) ymax = v;
        }
    }
    if (ymax <= 0.0) ymax = 1.0;

    Layout1D lay = make_1d_layout(cv, cfg);
    lay.frame.xmin = HIST_MIN;
    lay.frame.xmax = HIST_MAX;
    lay.frame.ymin = 0.0;
    lay.frame.ymax = ymax * 1.18;

    const std::string sub = build_auto_subtitle(ds, cfg, ctx, true);
    draw_atlas_header(cv, cfg, sub, lay.frame.x,
                      cfg.stats_outside ? (lay.stats_x + lay.stats_w) : (lay.frame.x + lay.frame.w),
                      "ToT Distribution (0.1 BC)");

    const TickSpec xt = compute_nice_ticks(HIST_MIN, HIST_MAX, 8, false);
    const TickSpec yt = compute_nice_ticks(0.0, lay.frame.ymax, 6, !cfg.hist_as_density);
    draw_axis_frame(cv, lay.frame, xt, yt, "ToT [BC]",
                    cfg.hist_as_density ? "Probability Density [1 / BC]" : "Pixels / 0.1 BC",
                    true);

    const double s = cv.scale();
    cv.push_clip(lay.frame.x, lay.frame.y, lay.frame.w, lay.frame.h);
    std::vector<LegendItem> leg;
    for (size_t ri = 0; ri < bundle.regions.size(); ++ri) {
        const ColorRGBA col = pub_color_from_float4(bundle.regions[ri].region.color, ri);
        draw_step_histogram(cv, lay.frame, series[ri], n_show_bins, col, 2.3 * s, 26);
        LegendItem li{};
        li.label = bundle.regions[ri].region.name;
        li.color = col;
        li.is_box = true;
        leg.push_back(std::move(li));
    }
    cv.pop_clip();
    draw_legend(cv, lay.frame, leg, LegendCorner::UpperRight);

    if (cfg.stats_outside) {
        std::vector<StatsSection> secs;
        for (size_t ri = 0; ri < bundle.regions.size(); ++ri) {
            const auto& rr = bundle.regions[ri];
            const auto& dc = rr.at_charges[0];
            const auto& sp = dc.summary;
            StatsSection sec{};
            sec.header = rr.region.name;
            sec.has_accent = true;
            sec.accent = pub_color_from_float4(rr.region.color, ri);
            sec.rows = {
                {"N Pixels", fmt_int_commas(rr.n_pixels)},
                {"Active", fmt_int_commas(sp.active_count)},
                {"Mean +/- sigma", sp.has_value ? (fmt_fixed(sp.mean, 3) + " +/- " + fmt_fixed(sp.std_dev, 3) + " BC") : "N/A"},
                {"Median", sp.has_value ? (fmt_fixed(sp.median, 3) + " BC") : "N/A"},
                {"Active Frac.", fmt_fixed(sp.hit_eff_pct, 2) + " %"}
            };
            if (sp.missing_count > 0) {
                sec.rows.push_back({"Active (present)", fmt_fixed(sp.present_active_pct, 2) + " %"});
            }
            if (dc.hist_overflow > 0) {
                sec.rows.push_back({"Overflow (>=16 BC)", fmt_int_commas(dc.hist_overflow)});
            }
            secs.push_back(std::move(sec));
        }
        draw_external_stats_panel(cv, lay.stats_x, lay.stats_y, lay.stats_w, lay.stats_h,
                                  "Distribution Stats", secs);
    }
}

// ============================================================================
// Diagram 07: Multi-Charge ToT Distributions (0.1 BC Step Histograms)
// ============================================================================

void render_multicharge_tot_dist(PubCanvas& cv, const ITKDataset& ds,
                                 const PubExportConfig& cfg, const PubExportContext& ctx) {
    const auto& info = ds.info();
    RegionDef target = make_whole_chip_region(info);
    if (ctx.multi_q_target_region >= 0 &&
        ctx.multi_q_target_region < static_cast<int>(ctx.visible_regions.size())) {
        target = ctx.visible_regions[static_cast<size_t>(ctx.multi_q_target_region)];
    }

    const std::vector<int> q_indices = resolve_multicharge_indices(ds, ctx);
    const auto bundle = ds.compare_regions({target}, q_indices, ctx.data_mode, ctx.include_zero);
    const auto& at_q = bundle.regions[0].at_charges;

    const int n_show_bins = HIST_BINS;
    double ymax = 0.0;
    std::vector<std::vector<double>> series(at_q.size());
    for (size_t i = 0; i < at_q.size(); ++i) {
        series[i].resize(static_cast<size_t>(n_show_bins), 0.0);
        for (int b = 0; b < n_show_bins && b < HIST_BINS; ++b) {
            const double v = cfg.hist_as_density ? at_q[i].hist_density[static_cast<size_t>(b)]
                                                 : static_cast<double>(at_q[i].hist_counts[static_cast<size_t>(b)]);
            series[i][static_cast<size_t>(b)] = v;
            if (v > ymax) ymax = v;
        }
    }
    if (ymax <= 0.0) ymax = 1.0;

    Layout1D lay = make_1d_layout(cv, cfg);
    lay.frame.xmin = HIST_MIN;
    lay.frame.xmax = HIST_MAX;
    lay.frame.ymin = 0.0;
    lay.frame.ymax = ymax * 1.18;

    const std::string sub = build_auto_subtitle(ds, cfg, ctx, false) + " | Target: " + target.name;
    draw_atlas_header(cv, cfg, sub, lay.frame.x,
                      cfg.stats_outside ? (lay.stats_x + lay.stats_w) : (lay.frame.x + lay.frame.w),
                      "Multi-Charge ToT Distributions");

    const std::string y_title = cfg.hist_as_density ? "Probability Density [1 / BC]" : "Pixels / 0.1 BC";
    const double s = cv.scale();

    if (cfg.multicharge_split_panels && at_q.size() > 1) {
        // Small-multiple stacked panels sharing identical X (0..16 BC) and Y (0..shared_ymax) axes
        // so the rightward ToT shift and broadening across injected charge Q is directly visible.
        const int n_panels = static_cast<int>(at_q.size());
        const double panel_gap = (n_panels <= 6 ? 12.0 : (n_panels <= 9 ? 8.0 : 5.0)) * s;
        const double panel_h =
            (lay.frame.h - panel_gap * static_cast<double>(n_panels - 1)) / static_cast<double>(n_panels);
        const double shared_ymax = lay.frame.ymax;

        const TickSpec xt = compute_nice_ticks(HIST_MIN, HIST_MAX, 8, false);
        const int max_yticks = (panel_h < 95.0 * s) ? 2 : 3;
        const TickSpec yt = compute_nice_ticks(0.0, shared_ymax, max_yticks, !cfg.hist_as_density);

        const double y_fs = 20.0 * s * std::clamp(panel_h / (185.0 * s), 0.56, 0.85);
        const double x_fs = 20.0 * s;
        const double title_fs = 24.5 * s;
        const double t_scale = std::clamp(panel_h / (180.0 * s), 0.55, 0.90);
        const double maj_x_len = 10.0 * s * t_scale;
        const double min_x_len = 5.0 * s * t_scale;
        const double maj_y_len = 10.0 * s;
        const double min_y_len = 5.0 * s;
        const double frame_w = 1.9 * s;
        const double maj_w = 1.5 * s;
        const double min_w = 1.0 * s;
        const double lbl_fs = std::clamp(panel_h * 0.135, 13.0 * s, 19.0 * s);
        const double mean_fs = lbl_fs * 0.88;

        for (int i = 0; i < n_panels; ++i) {
            PlotFrame pf;
            pf.x = lay.frame.x;
            pf.y = lay.frame.y + static_cast<double>(i) * (panel_h + panel_gap);
            pf.w = lay.frame.w;
            pf.h = panel_h;
            pf.xmin = HIST_MIN;
            pf.xmax = HIST_MAX;
            pf.ymin = 0.0;
            pf.ymax = shared_ymax;

            // Step histogram clipped inside mini-panel
            const ColorRGBA col = kPubPalette[static_cast<size_t>(i) % 8u];
            cv.push_clip(pf.x, pf.y, pf.w, pf.h);
            draw_step_histogram(cv, pf, series[static_cast<size_t>(i)], n_show_bins, col, 2.2 * s, 36);

            // Borderless ATLASStyle charge label placed opposite the distribution peak
            const auto& sp = at_q[static_cast<size_t>(i)].summary;
            const bool place_left = sp.has_value && sp.mean >= 8.5;
            const std::string q_lbl = "Q = " + fmt_charge_e(sp.charge);
            const std::string m_lbl =
                (sp.has_value && panel_h >= 66.0 * s)
                    ? ("  (Mean = " + fmt_fixed(sp.mean, 2) + " +/- " + fmt_fixed(sp.std_dev, 2) + " BC)")
                    : "";
            const double sw_w = 18.0 * s;
            const double sw_h = std::min(11.0 * s, lbl_fs * 0.65);
            const double q_w = estimate_text_width(q_lbl, lbl_fs, true);
            const double m_w = m_lbl.empty() ? 0.0 : estimate_text_width(m_lbl, mean_fs, false);
            const double total_w = sw_w + 8.0 * s + q_w + m_w;
            const double inset_x = 16.0 * s;
            const double cy = pf.y + std::clamp(panel_h * 0.24, lbl_fs * 0.85 + 4.0 * s, 26.0 * s);
            const double sx0 = place_left ? (pf.x + inset_x) : (pf.x + pf.w - inset_x - total_w);

            // Subtle white halo behind borderless label for guaranteed legibility
            cv.fill_rect(sx0 - 5.0 * s, cy - lbl_fs * 0.68, total_w + 10.0 * s, lbl_fs * 1.36,
                         kColWhite.with_alpha(228));
            cv.fill_rect(sx0, cy - sw_h * 0.5, sw_w, sw_h, col.with_alpha(64));
            cv.stroke_rect(sx0, cy - sw_h * 0.5, sw_w, sw_h, col, 1.8 * s);
            cv.draw_text(sx0 + sw_w + 8.0 * s, cy, q_lbl, lbl_fs, kColBlack, AlignH::Left, AlignV::Middle, true);
            if (!m_lbl.empty()) {
                cv.draw_text(sx0 + sw_w + 8.0 * s + q_w, cy, m_lbl, mean_fs, kColTextMuted,
                             AlignH::Left, AlignV::Middle, false);
            }
            cv.pop_clip();

            // Inward major & minor X ticks on top & bottom borders of every mini-panel
            const bool is_bottom = (i == n_panels - 1);
            for (double vx : xt.minor) {
                const double px = pf.tx(vx);
                if (px < pf.x - 0.5 || px > pf.x + pf.w + 0.5) continue;
                cv.draw_line(px, pf.y + pf.h, px, pf.y + pf.h - min_x_len, kColBlack, min_w);
                cv.draw_line(px, pf.y,        px, pf.y + min_x_len,        kColBlack, min_w);
            }
            for (double vx : xt.major) {
                const double px = pf.tx(vx);
                if (px < pf.x - 0.5 || px > pf.x + pf.w + 0.5) continue;
                cv.draw_line(px, pf.y + pf.h, px, pf.y + pf.h - maj_x_len, kColBlack, maj_w);
                cv.draw_line(px, pf.y,        px, pf.y + maj_x_len,        kColBlack, maj_w);
                if (is_bottom) {
                    cv.draw_text(px, pf.y + pf.h + 14.0 * s, format_tick_label(vx, xt.step),
                                 x_fs, kColBlack, AlignH::Center, AlignV::Top);
                }
            }

            // Inward major & minor Y ticks on left & right borders of every mini-panel
            for (double vy : yt.minor) {
                const double py = pf.ty(vy);
                if (py < pf.y - 0.5 || py > pf.y + pf.h + 0.5) continue;
                cv.draw_line(pf.x,        py, pf.x + min_y_len,        py, kColBlack, min_w);
                cv.draw_line(pf.x + pf.w, py, pf.x + pf.w - min_y_len, py, kColBlack, min_w);
            }
            for (double vy : yt.major) {
                const double py = pf.ty(vy);
                if (py < pf.y - 0.5 || py > pf.y + pf.h + 0.5) continue;
                cv.draw_line(pf.x,        py, pf.x + maj_y_len,        py, kColBlack, maj_w);
                cv.draw_line(pf.x + pf.w, py, pf.x + pf.w - maj_y_len, py, kColBlack, maj_w);
                // Keep Y tick labels clear of the upper edge of the frame to prevent inter-panel crowding
                if (py >= pf.y + y_fs * 0.45) {
                    cv.draw_text(pf.x - 11.0 * s, py, format_tick_label(vy, yt.step),
                                 y_fs, kColBlack, AlignH::Right, AlignV::Middle);
                }
            }

            // Solid black ATLASStyle mini-panel frame
            cv.stroke_rect(pf.x, pf.y, pf.w, pf.h, kColBlack, frame_w);
        }

        // Shared right-aligned X-axis title below bottom panel & shared top-aligned Y-axis title
        cv.draw_text(lay.frame.x + lay.frame.w, lay.frame.y + lay.frame.h + 64.0 * s,
                     "ToT [BC]", title_fs, kColBlack, AlignH::Right, AlignV::Middle);
        cv.draw_text_rotated_ccw90(lay.frame.x - 90.0 * s, lay.frame.y, y_title, title_fs, kColBlack,
                                   AlignH::Right, AlignV::Middle);
    } else {
        const TickSpec xt = compute_nice_ticks(HIST_MIN, HIST_MAX, 8, false);
        const TickSpec yt = compute_nice_ticks(0.0, lay.frame.ymax, 6, !cfg.hist_as_density);
        draw_axis_frame(cv, lay.frame, xt, yt, "ToT [BC]", y_title, true);

        cv.push_clip(lay.frame.x, lay.frame.y, lay.frame.w, lay.frame.h);
        std::vector<LegendItem> leg;
        for (size_t i = 0; i < at_q.size(); ++i) {
            const ColorRGBA col = kPubPalette[i % 8];
            draw_step_histogram(cv, lay.frame, series[i], n_show_bins, col, 2.3 * s, 24);
            LegendItem li{};
            li.label = "Q = " + fmt_charge_e(at_q[i].summary.charge);
            li.color = col;
            li.is_box = true;
            leg.push_back(std::move(li));
        }
        cv.pop_clip();
        draw_legend(cv, lay.frame, leg, LegendCorner::UpperRight, target.name);
    }

    if (cfg.stats_outside) {
        std::vector<StatsSection> secs;
        for (size_t i = 0; i < at_q.size(); ++i) {
            const auto& sp = at_q[i].summary;
            StatsSection sec{};
            sec.header = "Q = " + fmt_charge_e(sp.charge);
            sec.has_accent = true;
            sec.accent = kPubPalette[i % 8];
            sec.rows = {
                {"Active", fmt_int_commas(sp.active_count)},
                {"Mean +/- sigma", sp.has_value ? (fmt_fixed(sp.mean, 3) + " +/- " + fmt_fixed(sp.std_dev, 3) + " BC") : "N/A"},
                {"Median", sp.has_value ? (fmt_fixed(sp.median, 3) + " BC") : "N/A"},
                {"Active Frac.", fmt_fixed(sp.hit_eff_pct, 2) + " %"}
            };
            if (sp.missing_count > 0) {
                sec.rows.push_back({"Active (present)", fmt_fixed(sp.present_active_pct, 2) + " %"});
            }
            if (at_q[i].hist_overflow > 0) {
                sec.rows.push_back({"Overflow (>=16 BC)", fmt_int_commas(at_q[i].hist_overflow)});
            }
            secs.push_back(std::move(sec));
        }
        draw_external_stats_panel(cv, lay.stats_x, lay.stats_y, lay.stats_w, lay.stats_h,
                                  "Target: " + truncate_label(target.name, 18), secs);
    }
}

// ============================================================================
// Diagram 08: Specific Pixel(s) vs Region Empirical Traces
// ============================================================================

void render_pixel_vs_region_traces(PubCanvas& cv, const ITKDataset& ds,
                                   const PubExportConfig& cfg, const PubExportContext& ctx) {
    const auto& info = ds.info();
    const int qi = clamp_charge_idx(ds, ctx.charge_idx);

    std::vector<RegionDef> vis_regs;
    for (const auto& r : ctx.visible_regions) {
        if (r.visible) vis_regs.push_back(r);
    }
    const auto pix_reports = ds.inspect_pixels(ctx.pinned_pixels, {qi}, vis_regs,
                                               ctx.data_mode, ctx.include_zero);

    // Reference curves: Whole Chip (when not already in visible regions) + visible regions
    std::vector<RegionDef> ref_regs;
    bool has_whole_chip_vis = false;
    for (const auto& r : vis_regs) {
        if (r.col_min == 0 && r.col_max == info.n_cols - 1 &&
            r.row_min == 0 && r.row_max == info.n_rows - 1) {
            has_whole_chip_vis = true;
            break;
        }
    }
    if (!has_whole_chip_vis) ref_regs.push_back(make_whole_chip_region(info));
    for (const auto& r : vis_regs) ref_regs.push_back(r);
    const auto ref_bundle = ds.compare_regions(ref_regs, {qi}, ctx.data_mode, ctx.include_zero);

    double xmin = (!info.charges.empty()) ? info.charges.front() : 0.0;
    double xmax = (!info.charges.empty()) ? info.charges.back() : 10000.0;
    if (xmax <= xmin) {
        const double pad = std::max(1000.0, xmin * 0.25);
        xmin = std::max(0.0, xmin - pad);
        xmax = xmax + pad;
    } else {
        const double xpad = (xmax - xmin) * 0.04;
        xmin = std::max(0.0, xmin - xpad);
        xmax += xpad;
    }

    double ymax = 2.0;
    for (const auto& rr : ref_bundle.regions) {
        for (const auto& pt : rr.full_curve) {
            if (pt.has_value && pt.mean > ymax) ymax = pt.mean;
        }
    }
    for (const auto& pr : pix_reports) {
        for (float v : pr.curve_zoh) {
            if (std::isfinite(v) && v >= 0.0f && static_cast<double>(v) > ymax) ymax = static_cast<double>(v);
        }
        for (float v : pr.curve_raw) {
            if (std::isfinite(v) && v >= 0.0f && static_cast<double>(v) > ymax) ymax = static_cast<double>(v);
        }
    }
    ymax = std::ceil(ymax * 1.15);

    Layout1D lay = make_1d_layout(cv, cfg);
    lay.frame.xmin = xmin;
    lay.frame.xmax = xmax;
    lay.frame.ymin = 0.0;
    lay.frame.ymax = ymax;

    const std::string sub = build_auto_subtitle(ds, cfg, ctx, false);
    draw_atlas_header(cv, cfg, sub, lay.frame.x,
                      cfg.stats_outside ? (lay.stats_x + lay.stats_w) : (lay.frame.x + lay.frame.w),
                      "Pixel vs Region Traces");

    const TickSpec xt = compute_nice_ticks(lay.frame.xmin, lay.frame.xmax, 7, false);
    const TickSpec yt = compute_nice_ticks(lay.frame.ymin, lay.frame.ymax, 6, false);
    draw_axis_frame(cv, lay.frame, xt, yt, "Injected Charge [e-]", "ToT [BC]", true);

    const double s = cv.scale();
    cv.push_clip(lay.frame.x, lay.frame.y, lay.frame.w, lay.frame.h);

    std::vector<LegendItem> leg;

    // 1) Reference region & chip averages (dashed background curves, segmented across NaN gaps)
    for (size_t ri = 0; ri < ref_bundle.regions.size(); ++ri) {
        const auto& rr = ref_bundle.regions[ri];
        const bool is_whole_first = (!has_whole_chip_vis && ri == 0);
        const ColorRGBA col = is_whole_first ? kColCharcoal : pub_color_from_float4(rr.region.color, ri);
        const double lw = (is_whole_first ? 2.2 : 1.9) * s;
        const DashStyle ds_style = is_whole_first ? DashStyle::Dashed : DashStyle::DashDot;
        std::vector<Pt2> seg;
        for (const auto& pt : rr.full_curve) {
            if (pt.has_value) {
                seg.push_back({lay.frame.tx(pt.charge), lay.frame.ty(pt.mean)});
            } else {
                if (seg.size() >= 2) cv.draw_polyline(seg, col.with_alpha(200), lw, ds_style);
                seg.clear();
            }
        }
        if (seg.size() >= 2) cv.draw_polyline(seg, col.with_alpha(200), lw, ds_style);
        LegendItem li{};
        li.label = is_whole_first ? "Whole Chip Mean" : (rr.region.name + " Mean");
        li.color = col;
        li.marker = MarkerShape::None;
        li.dash = ds_style;
        li.draw_line = true;
        leg.push_back(std::move(li));
    }

    // 2) Pinned pixel traces respecting active DataMode (ZOH vs Raw, segmented across NaN gaps)
    const bool mode_is_raw = (ctx.data_mode == DataMode::Raw);
    bool any_raw_marker = false;
    for (size_t pi = 0; pi < pix_reports.size(); ++pi) {
        const auto& pr = pix_reports[pi];
        const ColorRGBA col = pub_color_from_float4(ctx.pinned_pixels[pi].color, pi + 1);
        const auto& main_curve = mode_is_raw ? pr.curve_raw : pr.curve_zoh;

        std::vector<Pt2> seg;
        std::vector<Pt2> all_main_pts;
        std::vector<Pt2> raw_pts;
        const size_t nq = std::min(info.charges.size(), main_curve.size());
        for (size_t k = 0; k < nq; ++k) {
            const float vm = main_curve[k];
            if (std::isfinite(vm) && vm >= 0.0f) {
                const Pt2 sp{lay.frame.tx(info.charges[k]), lay.frame.ty(static_cast<double>(vm))};
                seg.push_back(sp);
                all_main_pts.push_back(sp);
            } else {
                if (seg.size() >= 2) cv.draw_polyline(seg, col, 2.5 * s, DashStyle::Solid);
                seg.clear();
            }
            if (cfg.show_raw_markers && !mode_is_raw && k < pr.curve_raw.size() &&
                std::isfinite(pr.curve_raw[k]) && pr.curve_raw[k] >= 0.0f) {
                raw_pts.push_back({lay.frame.tx(info.charges[k]), lay.frame.ty(static_cast<double>(pr.curve_raw[k]))});
            }
        }
        if (seg.size() >= 2) cv.draw_polyline(seg, col, 2.5 * s, DashStyle::Solid);
        for (const auto& p : all_main_pts) {
            cv.draw_marker(p.x, p.y, 3.8 * s, MarkerShape::Circle, col, col, 0.8 * s, false);
        }
        for (const auto& p : raw_pts) {
            any_raw_marker = true;
            cv.draw_marker(p.x, p.y, 5.2 * s, MarkerShape::Diamond, kColWhite, col, 1.9 * s, true);
        }

        const std::string coord_str = "(" + std::to_string(pr.col) + ", " + std::to_string(pr.row) + ")";
        const std::string coord_compact = "(" + std::to_string(pr.col) + "," + std::to_string(pr.row) + ")";
        const std::string& custom_lbl = ctx.pinned_pixels[pi].label;
        LegendItem li{};
        if (custom_lbl.empty() || custom_lbl == coord_compact || custom_lbl == coord_str) {
            li.label = "Pixel " + coord_str;
        } else if (custom_lbl.find(coord_str) == std::string::npos &&
                   custom_lbl.find(coord_compact) == std::string::npos) {
            li.label = "Pixel " + coord_str + " " + custom_lbl;
        } else {
            li.label = custom_lbl;
        }
        li.color = col;
        li.marker = MarkerShape::Circle;
        li.draw_line = true;
        leg.push_back(std::move(li));
    }

    if (any_raw_marker) {
        LegendItem li{};
        li.label = "Stored TTree Point (Raw)";
        li.color = kColBlack;
        li.marker = MarkerShape::Diamond;
        li.draw_line = false;
        li.hollow = true;
        leg.push_back(std::move(li));
    }

    cv.pop_clip();
    draw_legend(cv, lay.frame, leg, LegendCorner::UpperLeft);

    if (cfg.stats_outside) {
        const double qsel = (!info.charges.empty()) ? info.charges[static_cast<size_t>(qi)] : 0.0;
        std::vector<StatsSection> secs;
        for (size_t pi = 0; pi < pix_reports.size(); ++pi) {
            const auto& pr = pix_reports[pi];
            StatsSection sec{};
            sec.header = "Pixel (" + std::to_string(pr.col) + ", " + std::to_string(pr.row) + ")";
            sec.has_accent = true;
            sec.accent = pub_color_from_float4(ctx.pinned_pixels[pi].color, pi + 1);
            sec.rows.push_back({"pixID", fmt_int_commas(pr.pix_id)});
            sec.rows.push_back({"Status", pr.is_dead_all_pulses ? "Always-Dead" : "Active"});
            sec.rows.push_back({"Turn-on Q", pr.has_least_charge ? fmt_charge_e(pr.least_charge) : "N/A"});
            if (!pr.at_charges.empty()) {
                const auto& ac = pr.at_charges[0];
                sec.rows.push_back({"ToT @ Q", ac.has_tot ? (fmt_fixed(ac.tot, 3) + " BC") : "Missing"});
                sec.rows.push_back({"Delta vs Chip", ac.vs_chip.has_delta ? (fmt_fixed(ac.vs_chip.delta, 3) + " BC") : "N/A"});
                sec.rows.push_back({"Pull [RMS]", ac.vs_chip.has_zscore ? fmt_fixed(ac.vs_chip.zscore, 2) : "N/A"});
            }
            secs.push_back(std::move(sec));
        }
        draw_external_stats_panel(cv, lay.stats_x, lay.stats_y, lay.stats_w, lay.stats_h,
                                  "Pinned Pixels @ " + fmt_charge_e(qsel), secs);
    }
}

// ============================================================================
// Diagram 09: 1D Row Average Profile (384 Rows)
// ============================================================================

void render_row_average_profile(PubCanvas& cv, const ITKDataset& ds,
                                const PubExportConfig& cfg, const PubExportContext& ctx) {
    const auto& info = ds.info();
    const int qi = clamp_charge_idx(ds, ctx.charge_idx);

    std::vector<RegionDef> regs;
    bool has_whole_chip_vis = false;
    if (cfg.overlay_regions_profiles) {
        for (const auto& r : ctx.visible_regions) {
            if (r.visible && r.col_min == 0 && r.col_max == info.n_cols - 1 &&
                r.row_min == 0 && r.row_max == info.n_rows - 1) {
                has_whole_chip_vis = true;
                break;
            }
        }
    }
    if (!has_whole_chip_vis) regs.push_back(make_whole_chip_region(info));
    if (cfg.overlay_regions_profiles) {
        for (const auto& r : ctx.visible_regions) {
            if (r.visible) regs.push_back(r);
        }
    }
    const auto bundle = ds.compare_regions(regs, {qi}, ctx.data_mode, ctx.include_zero);

    bool any_finite = false;
    double ymin = (std::numeric_limits<double>::max)();
    double ymax = -(std::numeric_limits<double>::max)();
    for (const auto& rr : bundle.regions) {
        for (double v : rr.at_charges[0].row_means) {
            if (std::isfinite(v)) {
                any_finite = true;
                if (v < ymin) ymin = v;
                if (v > ymax) ymax = v;
            }
        }
    }
    if (!any_finite) {
        ymin = 0.0;
        ymax = 10.0;
    } else {
        const double span = std::max(0.2, ymax - ymin);
        ymin = std::max(0.0, ymin - span * 0.14);
        ymax = ymax + span * 0.24; // Extra headroom for upper-right legend
    }

    Layout1D lay = make_1d_layout(cv, cfg);
    lay.frame.xmin = 0.0;
    lay.frame.xmax = static_cast<double>(info.n_rows);
    lay.frame.ymin = ymin;
    lay.frame.ymax = ymax;

    const std::string sub = build_auto_subtitle(ds, cfg, ctx, true);
    draw_atlas_header(cv, cfg, sub, lay.frame.x,
                      cfg.stats_outside ? (lay.stats_x + lay.stats_w) : (lay.frame.x + lay.frame.w),
                      "1D Row Average Profile");

    const TickSpec xt = compute_nice_ticks(0.0, static_cast<double>(info.n_rows), 8, true);
    const TickSpec yt = compute_nice_ticks(lay.frame.ymin, lay.frame.ymax, 6, false);
    draw_axis_frame(cv, lay.frame, xt, yt, "Row Index", "Row-Averaged ToT [BC]", true);

    const double s = cv.scale();
    cv.push_clip(lay.frame.x, lay.frame.y, lay.frame.w, lay.frame.h);
    std::vector<LegendItem> leg;

    for (size_t ri = 0; ri < bundle.regions.size(); ++ri) {
        const auto& rr = bundle.regions[ri];
        const auto& rm = rr.at_charges[0].row_means;
        const bool is_whole_first = (!has_whole_chip_vis && ri == 0);
        const ColorRGBA col = is_whole_first ? kColCharcoal : pub_color_from_float4(rr.region.color, ri);
        const int r0 = std::clamp(std::min(rr.region.row_min, rr.region.row_max), 0, info.n_rows - 1);

        std::vector<Pt2> seg;
        auto flush_seg = [&]() {
            if (seg.size() >= 2) {
                cv.draw_polyline(seg, col, (is_whole_first ? 2.1 : 2.3) * s);
            } else if (seg.size() == 1) {
                cv.draw_marker(seg[0].x, seg[0].y, 3.6 * s, MarkerShape::Circle, col, col, 0.8 * s, false);
            }
            seg.clear();
        };
        for (size_t i = 0; i < rm.size(); ++i) {
            if (std::isfinite(rm[i])) {
                seg.push_back({lay.frame.tx(static_cast<double>(r0 + static_cast<int>(i))),
                               lay.frame.ty(rm[i])});
            } else if (!seg.empty()) {
                flush_seg();
            }
        }
        if (!seg.empty()) flush_seg();

        LegendItem li{};
        li.label = rr.region.name;
        li.color = col;
        li.marker = MarkerShape::None;
        li.draw_line = true;
        leg.push_back(std::move(li));
    }

    cv.pop_clip();
    draw_legend(cv, lay.frame, leg, LegendCorner::UpperRight);

    if (cfg.stats_outside) {
        std::vector<StatsSection> secs;
        for (size_t ri = 0; ri < bundle.regions.size(); ++ri) {
            const auto& rr = bundle.regions[ri];
            const auto& rm = rr.at_charges[0].row_means;
            double sum = 0.0, vmin = (std::numeric_limits<double>::max)(), vmax = -(std::numeric_limits<double>::max)();
            int cnt = 0;
            for (double v : rm) {
                if (!std::isfinite(v)) continue;
                sum += v;
                if (v < vmin) vmin = v;
                if (v > vmax) vmax = v;
                ++cnt;
            }
            const double mean = cnt > 0 ? sum / cnt : 0.0;
            double sq = 0.0;
            for (double v : rm) {
                if (!std::isfinite(v)) continue;
                sq += (v - mean) * (v - mean);
            }
            const double rstd = cnt > 1 ? std::sqrt(sq / static_cast<double>(cnt - 1)) : 0.0;

            const bool is_whole_first = (!has_whole_chip_vis && ri == 0);
            StatsSection sec{};
            sec.header = rr.region.name;
            sec.has_accent = true;
            sec.accent = is_whole_first ? kColCharcoal : pub_color_from_float4(rr.region.color, ri);
            sec.rows = {
                {"Active Rows", std::to_string(cnt)},
                {"Row Mean", cnt > 0 ? (fmt_fixed(mean, 3) + " BC") : "N/A"},
                {"Row-to-Row std", cnt > 0 ? (fmt_fixed(rstd, 4) + " BC") : "N/A"},
                {"Min / Max", cnt > 0 ? (fmt_fixed(vmin, 2) + " / " + fmt_fixed(vmax, 2) + " BC") : "N/A"}
            };
            secs.push_back(std::move(sec));
        }
        draw_external_stats_panel(cv, lay.stats_x, lay.stats_y, lay.stats_w, lay.stats_h,
                                  "Row Profile Summary", secs);
    }
}

// ============================================================================
// Diagram 10: 1D Column Average Profile (400 Columns + Ref. Col Guide)
// ============================================================================

void render_col_average_profile(PubCanvas& cv, const ITKDataset& ds,
                                const PubExportConfig& cfg, const PubExportContext& ctx) {
    const auto& info = ds.info();
    const int qi = clamp_charge_idx(ds, ctx.charge_idx);

    std::vector<RegionDef> regs;
    bool has_whole_chip_vis = false;
    if (cfg.overlay_regions_profiles) {
        for (const auto& r : ctx.visible_regions) {
            if (r.visible && r.col_min == 0 && r.col_max == info.n_cols - 1 &&
                r.row_min == 0 && r.row_max == info.n_rows - 1) {
                has_whole_chip_vis = true;
                break;
            }
        }
    }
    if (!has_whole_chip_vis) regs.push_back(make_whole_chip_region(info));
    if (cfg.overlay_regions_profiles) {
        for (const auto& r : ctx.visible_regions) {
            if (r.visible) regs.push_back(r);
        }
    }
    const auto bundle = ds.compare_regions(regs, {qi}, ctx.data_mode, ctx.include_zero);

    bool any_finite = false;
    double ymin = (std::numeric_limits<double>::max)();
    double ymax = -(std::numeric_limits<double>::max)();
    for (const auto& rr : bundle.regions) {
        for (double v : rr.at_charges[0].col_means) {
            if (std::isfinite(v)) {
                any_finite = true;
                if (v < ymin) ymin = v;
                if (v > ymax) ymax = v;
            }
        }
    }
    if (!any_finite) {
        ymin = 0.0;
        ymax = 10.0;
    } else {
        const double span = std::max(0.2, ymax - ymin);
        ymin = std::max(0.0, ymin - span * 0.14);
        ymax = ymax + span * 0.24;
    }

    Layout1D lay = make_1d_layout(cv, cfg);
    lay.frame.xmin = 0.0;
    lay.frame.xmax = static_cast<double>(info.n_cols);
    lay.frame.ymin = ymin;
    lay.frame.ymax = ymax;

    const std::string sub = build_auto_subtitle(ds, cfg, ctx, true);
    draw_atlas_header(cv, cfg, sub, lay.frame.x,
                      cfg.stats_outside ? (lay.stats_x + lay.stats_w) : (lay.frame.x + lay.frame.w),
                      "1D Column Average Profile");

    const TickSpec xt = compute_nice_ticks(0.0, static_cast<double>(info.n_cols), 8, true);
    const TickSpec yt = compute_nice_ticks(lay.frame.ymin, lay.frame.ymax, 6, false);
    draw_axis_frame(cv, lay.frame, xt, yt, "Column Index", "Column-Averaged ToT [BC]", true);

    const double s = cv.scale();
    cv.push_clip(lay.frame.x, lay.frame.y, lay.frame.w, lay.frame.h);

    if (cfg.show_col250_guide && cfg.ref_col >= 0 && cfg.ref_col < info.n_cols) {
        const double gx = lay.frame.tx(static_cast<double>(cfg.ref_col));
        cv.draw_line(gx, lay.frame.y, gx, lay.frame.y + lay.frame.h,
                     kColCrimson.with_alpha(185), 1.8 * s, DashStyle::Dashed);
        const std::string ref_lbl = "Col = " + std::to_string(cfg.ref_col);
        const double lbl_w = estimate_text_width(ref_lbl, 16.5 * s, true) + 14.0 * s;
        const bool place_left = (gx + 6.0 * s + lbl_w > lay.frame.x + lay.frame.w - 4.0 * s);
        const double rx = place_left ? (gx - 6.0 * s - lbl_w) : (gx + 6.0 * s);
        cv.fill_rect(rx, lay.frame.y + 16.0 * s, lbl_w, 24.0 * s, kColWhite.with_alpha(230));
        cv.draw_text(rx + 5.0 * s, lay.frame.y + 28.0 * s, ref_lbl, 16.5 * s,
                     kColCrimson, AlignH::Left, AlignV::Middle, true);
    }

    std::vector<LegendItem> leg;
    for (size_t ri = 0; ri < bundle.regions.size(); ++ri) {
        const auto& rr = bundle.regions[ri];
        const auto& cm = rr.at_charges[0].col_means;
        const bool is_whole_first = (!has_whole_chip_vis && ri == 0);
        const ColorRGBA col = is_whole_first ? kColCharcoal : pub_color_from_float4(rr.region.color, ri);
        const int c0 = std::clamp(std::min(rr.region.col_min, rr.region.col_max), 0, info.n_cols - 1);

        std::vector<Pt2> seg;
        auto flush_seg = [&]() {
            if (seg.size() >= 2) {
                cv.draw_polyline(seg, col, (is_whole_first ? 2.1 : 2.3) * s);
            } else if (seg.size() == 1) {
                cv.draw_marker(seg[0].x, seg[0].y, 3.6 * s, MarkerShape::Circle, col, col, 0.8 * s, false);
            }
            seg.clear();
        };
        for (size_t i = 0; i < cm.size(); ++i) {
            if (std::isfinite(cm[i])) {
                seg.push_back({lay.frame.tx(static_cast<double>(c0 + static_cast<int>(i))),
                               lay.frame.ty(cm[i])});
            } else if (!seg.empty()) {
                flush_seg();
            }
        }
        if (!seg.empty()) flush_seg();

        LegendItem li{};
        li.label = rr.region.name;
        li.color = col;
        li.marker = MarkerShape::None;
        li.draw_line = true;
        leg.push_back(std::move(li));
    }

    cv.pop_clip();
    draw_legend(cv, lay.frame, leg, LegendCorner::UpperRight);

    if (cfg.stats_outside) {
        std::vector<StatsSection> secs;
        for (size_t ri = 0; ri < bundle.regions.size(); ++ri) {
            const auto& rr = bundle.regions[ri];
            const auto& cm = rr.at_charges[0].col_means;
            double sum = 0.0, vmin = (std::numeric_limits<double>::max)(), vmax = -(std::numeric_limits<double>::max)();
            int cnt = 0;
            for (double v : cm) {
                if (!std::isfinite(v)) continue;
                sum += v;
                if (v < vmin) vmin = v;
                if (v > vmax) vmax = v;
                ++cnt;
            }
            const double mean = cnt > 0 ? sum / cnt : 0.0;
            double sq = 0.0;
            for (double v : cm) {
                if (!std::isfinite(v)) continue;
                sq += (v - mean) * (v - mean);
            }
            const double cstd = cnt > 1 ? std::sqrt(sq / static_cast<double>(cnt - 1)) : 0.0;

            const bool is_whole_first = (!has_whole_chip_vis && ri == 0);
            StatsSection sec{};
            sec.header = rr.region.name;
            sec.has_accent = true;
            sec.accent = is_whole_first ? kColCharcoal : pub_color_from_float4(rr.region.color, ri);
            sec.rows = {
                {"Active Cols", std::to_string(cnt)},
                {"Col Mean", cnt > 0 ? (fmt_fixed(mean, 3) + " BC") : "N/A"},
                {"Col-to-Col std", cnt > 0 ? (fmt_fixed(cstd, 4) + " BC") : "N/A"},
                {"Min / Max", cnt > 0 ? (fmt_fixed(vmin, 2) + " / " + fmt_fixed(vmax, 2) + " BC") : "N/A"}
            };
            secs.push_back(std::move(sec));
        }
        draw_external_stats_panel(cv, lay.stats_x, lay.stats_y, lay.stats_w, lay.stats_h,
                                  "Column Profile Summary", secs);
    }
}

// ============================================================================
// Diagram 11: 2-Panel Stacked Always-Dead Spatial Profiles (Cols & Rows)
// ============================================================================

void render_dead_spatial_profiles(PubCanvas& cv, const ITKDataset& ds,
                                  const PubExportConfig& cfg, const PubExportContext& ctx) {
    (void)ctx;
    const auto& info = ds.info();
    const auto& dead = ds.dead_pixels();

    std::vector<int> per_col(static_cast<size_t>(info.n_cols), 0);
    std::vector<int> per_row(static_cast<size_t>(info.n_rows), 0);
    for (const auto& dp : dead) {
        if (dp.col >= 0 && dp.col < info.n_cols) per_col[static_cast<size_t>(dp.col)]++;
        if (dp.row >= 0 && dp.row < info.n_rows) per_row[static_cast<size_t>(dp.row)]++;
    }

    int max_col = 0, max_ci = 0, aff_cols = 0;
    for (int c = 0; c < info.n_cols; ++c) {
        if (per_col[static_cast<size_t>(c)] > 0) ++aff_cols;
        if (per_col[static_cast<size_t>(c)] > max_col) {
            max_col = per_col[static_cast<size_t>(c)];
            max_ci = c;
        }
    }
    int max_row = 0, max_ri = 0, aff_rows = 0;
    for (int r = 0; r < info.n_rows; ++r) {
        if (per_row[static_cast<size_t>(r)] > 0) ++aff_rows;
        if (per_row[static_cast<size_t>(r)] > max_row) {
            max_row = per_row[static_cast<size_t>(r)];
            max_ri = r;
        }
    }

    const Layout1D base = make_1d_layout(cv, cfg);
    const double s = cv.scale();
    const double panel_gap = 104.0 * s;
    const double panel_h = std::max(110.0, (base.frame.h - panel_gap) * 0.5);

    PlotFrame top_f = base.frame;
    top_f.h = panel_h;
    top_f.xmin = 0.0;
    top_f.xmax = static_cast<double>(info.n_cols);
    top_f.ymin = 0.0;
    top_f.ymax = std::max(2.0, std::ceil(static_cast<double>(max_col) * 1.25));

    PlotFrame bot_f = base.frame;
    bot_f.y = top_f.y + panel_h + panel_gap;
    bot_f.h = panel_h;
    bot_f.xmin = 0.0;
    bot_f.xmax = static_cast<double>(info.n_rows);
    bot_f.ymin = 0.0;
    bot_f.ymax = std::max(2.0, std::ceil(static_cast<double>(max_row) * 1.25));

    const std::string sub = build_dataset_only_subtitle(ds, cfg);
    draw_atlas_header(cv, cfg, sub, base.frame.x,
                      cfg.stats_outside ? (base.stats_x + base.stats_w) : (base.frame.x + base.frame.w),
                      "Always-Dead Spatial Profiles");

    // Top Panel: Dead Pixels per Column
    {
        const TickSpec xt = compute_nice_ticks(0.0, static_cast<double>(info.n_cols), 8, true);
        const TickSpec yt = compute_nice_ticks(0.0, top_f.ymax, 4, true);
        const std::string x_col_lbl = "Column Index (0.." + std::to_string(std::max(0, info.n_cols - 1)) + ")";
        draw_axis_frame(cv, top_f, xt, yt, x_col_lbl, "Dead / Col", true, false, 0.92, true);

        cv.push_clip(top_f.x, top_f.y, top_f.w, top_f.h);
        const double bw = std::max(2.6 * s, top_f.w / std::max(1, info.n_cols));
        for (int c = 0; c < info.n_cols; ++c) {
            const int cnt = per_col[static_cast<size_t>(c)];
            if (cnt <= 0) continue;
            const double px = top_f.tx(static_cast<double>(c) + 0.5) - bw * 0.5;
            const double py = top_f.ty(static_cast<double>(cnt));
            cv.fill_rect(px, py, bw, (top_f.y + top_f.h) - py, kColCrimson);
        }
        if (cfg.show_col250_guide && cfg.ref_col >= 0 && cfg.ref_col < info.n_cols) {
            const double gx = top_f.tx(static_cast<double>(cfg.ref_col) + 0.5);
            cv.draw_line(gx, top_f.y, gx, top_f.y + top_f.h,
                         kColNavy.with_alpha(175), 1.6 * s, DashStyle::Dashed);
        }
        cv.pop_clip();
        cv.stroke_rect(top_f.x, top_f.y, top_f.w, top_f.h, kColBlack, 2.0 * s);
    }

    // Bottom Panel: Dead Pixels per Row
    {
        const TickSpec xt = compute_nice_ticks(0.0, static_cast<double>(info.n_rows), 8, true);
        const TickSpec yt = compute_nice_ticks(0.0, bot_f.ymax, 4, true);
        const std::string x_row_lbl = "Row Index (0.." + std::to_string(std::max(0, info.n_rows - 1)) + ")";
        draw_axis_frame(cv, bot_f, xt, yt, x_row_lbl, "Dead / Row", true, false, 0.92, true);

        cv.push_clip(bot_f.x, bot_f.y, bot_f.w, bot_f.h);
        const double bw = std::max(2.6 * s, bot_f.w / std::max(1, info.n_rows));
        for (int r = 0; r < info.n_rows; ++r) {
            const int cnt = per_row[static_cast<size_t>(r)];
            if (cnt <= 0) continue;
            const double px = bot_f.tx(static_cast<double>(r) + 0.5) - bw * 0.5;
            const double py = bot_f.ty(static_cast<double>(cnt));
            cv.fill_rect(px, py, bw, (bot_f.y + bot_f.h) - py, kColNavy);
        }
        cv.pop_clip();
        cv.stroke_rect(bot_f.x, bot_f.y, bot_f.w, bot_f.h, kColBlack, 2.0 * s);
    }

    if (cfg.stats_outside) {
        const double dead_pct = 100.0 * static_cast<double>(dead.size()) / std::max(1, info.total_pixels);
        std::vector<StatsSection> secs;

        StatsSection s0{};
        s0.header = "Chip Dead Totals";
        s0.rows = {
            {"Total Pixels", fmt_int_commas(info.total_pixels)},
            {"Always-Dead", fmt_int_commas(static_cast<int64_t>(dead.size()))},
            {"Dead Frac.", fmt_fixed(dead_pct, 4) + " %"}
        };
        secs.push_back(std::move(s0));

        StatsSection s1{};
        s1.header = "Column Projection";
        s1.has_accent = true;
        s1.accent = kColCrimson;
        s1.rows = {
            {"Affected Cols", fmt_int_commas(aff_cols) + " / " + std::to_string(info.n_cols)},
            {"Peak Count", std::to_string(max_col) + " px"},
            {"Peak Column", max_col > 0 ? ("Col " + std::to_string(max_ci)) : "None"}
        };
        secs.push_back(std::move(s1));

        StatsSection s2{};
        s2.header = "Row Projection";
        s2.has_accent = true;
        s2.accent = kColNavy;
        s2.rows = {
            {"Affected Rows", fmt_int_commas(aff_rows) + " / " + std::to_string(info.n_rows)},
            {"Peak Count", std::to_string(max_row) + " px"},
            {"Peak Row", max_row > 0 ? ("Row " + std::to_string(max_ri)) : "None"}
        };
        secs.push_back(std::move(s2));

        draw_external_stats_panel(cv, base.stats_x, base.stats_y, base.stats_w, base.stats_h,
                                  "Dead Spatial Summary", secs);
    }
}

// ============================================================================
// Selective CERN ROOT ATLASStyle Publication Macro (Strictly Zero Models)
// ============================================================================

std::string generate_publication_root_macro(const ITKDataset& ds,
                                            const PubExportConfig& cfg,
                                            const PubExportContext& ctx) {
    const auto& info = ds.info();
    const int qi = clamp_charge_idx(ds, ctx.charge_idx);
    const auto eff_regs = get_effective_visible_regions(ds, ctx);
    const auto multi_q = resolve_multicharge_indices(ds, ctx);
    const std::string src_file = root_escape(info.source_path.empty() ? info.filename : info.source_path);
    const std::string exp_tag = root_escape(cfg.experiment_tag);
    const std::string stat_tag = root_escape(cfg.status_tag);
    const std::string sub_str_q = root_escape(build_auto_subtitle(ds, cfg, ctx, true));
    const std::string sub_str_all = root_escape(build_auto_subtitle(ds, cfg, ctx, false));
    const std::string sub_str_ds = root_escape(build_dataset_only_subtitle(ds, cfg));
    const char* hist_y_title = cfg.hist_as_density ? "Probability Density [1 / BC]" : "Pixels / 0.1 BC";

    auto is_sel = [&](PubDiagramId id) -> bool {
        return cfg.selected[static_cast<int>(id)];
    };

    std::ostringstream oss;
    oss << "// ============================================================================\n";
    oss << "// ATLAS ITkPixV2 (RD53C) — Selective CERN ROOT Publication Export Macro\n";
    oss << "// Strictly empirical histograms, maps, profiles, and graphs.\n";
    oss << "// Usage: root -l -b -q 'cern_publication_export.C'\n";
    oss << "// ============================================================================\n\n";
    oss << "#include <TBox.h>\n";
    oss << "#include <TCanvas.h>\n";
    oss << "#include <TColor.h>\n";
    oss << "#include <TFile.h>\n";
    oss << "#include <TGraph.h>\n";
    oss << "#include <TGraphErrors.h>\n";
    oss << "#include <TH1D.h>\n";
    oss << "#include <TH2D.h>\n";
    oss << "#include <TLatex.h>\n";
    oss << "#include <TLegend.h>\n";
    oss << "#include <TLine.h>\n";
    oss << "#include <TMarker.h>\n";
    oss << "#include <TMultiGraph.h>\n";
    oss << "#include <TStyle.h>\n";
    oss << "#include <TText.h>\n";
    oss << "#include <TTree.h>\n";
    oss << "#include <TTreeReader.h>\n";
    oss << "#include <TTreeReaderValue.h>\n\n";
    oss << "#include <algorithm>\n";
    oss << "#include <cmath>\n";
    oss << "#include <cstdlib>\n";
    oss << "#include <fstream>\n";
    oss << "#include <iostream>\n";
    oss << "#include <limits>\n";
    oss << "#include <map>\n";
    oss << "#include <memory>\n";
    oss << "#include <sstream>\n";
    oss << "#include <string>\n";
    oss << "#include <vector>\n\n";

    if (info.is_json_source) {
        oss << "static bool ReadYarrJson2D(const std::string& path, int nCols, int nRows, std::vector<double>& outColMajor) {\n";
        oss << "    std::ifstream ifs(path);\n";
        oss << "    if (!ifs) { std::cerr << \"Cannot open JSON: \" << path << std::endl; return false; }\n";
        oss << "    std::ostringstream ss; ss << ifs.rdbuf();\n";
        oss << "    const std::string s = ss.str();\n";
        oss << "    size_t p = s.find(\"\\\"Data\\\"\");\n";
        oss << "    if (p == std::string::npos) p = s.find(\"\\\"data\\\"\");\n";
        oss << "    if (p == std::string::npos) return false;\n";
        oss << "    p = s.find('[', p);\n";
        oss << "    if (p == std::string::npos) return false;\n";
        oss << "    outColMajor.assign((size_t)nCols * (size_t)nRows, std::numeric_limits<double>::quiet_NaN());\n";
        oss << "    int col = 0;\n";
        oss << "    ++p;\n";
        oss << "    while (p < s.size() && col < nCols) {\n";
        oss << "        while (p < s.size() && s[p] != '[' && s[p] != ']') ++p;\n";
        oss << "        if (p >= s.size() || s[p] == ']') break;\n";
        oss << "        ++p;\n";
        oss << "        int row = 0;\n";
        oss << "        while (p < s.size() && s[p] != ']') {\n";
        oss << "            while (p < s.size() && (s[p] == ' ' || s[p] == '\\t' || s[p] == '\\r' || s[p] == '\\n' || s[p] == ',')) ++p;\n";
        oss << "            if (p >= s.size() || s[p] == ']') break;\n";
        oss << "            if (s.compare(p, 4, \"null\") == 0) {\n";
        oss << "                if (row < nRows) outColMajor[(size_t)col * (size_t)nRows + (size_t)row] = std::numeric_limits<double>::quiet_NaN();\n";
        oss << "                ++row; p += 4; continue;\n";
        oss << "            }\n";
        oss << "            if (s.compare(p, 3, \"NaN\") == 0 || s.compare(p, 3, \"nan\") == 0) {\n";
        oss << "                if (row < nRows) outColMajor[(size_t)col * (size_t)nRows + (size_t)row] = std::numeric_limits<double>::quiet_NaN();\n";
        oss << "                ++row; p += 3; continue;\n";
        oss << "            }\n";
        oss << "            char* ep = nullptr;\n";
        oss << "            double v = std::strtod(s.c_str() + p, &ep);\n";
        oss << "            if (ep == s.c_str() + p) { ++p; continue; }\n";
        oss << "            if (row < nRows) outColMajor[(size_t)col * (size_t)nRows + (size_t)row] = v;\n";
        oss << "            ++row;\n";
        oss << "            p = (size_t)(ep - s.c_str());\n";
        oss << "        }\n";
        oss << "        if (p < s.size() && s[p] == ']') ++p;\n";
        oss << "        ++col;\n";
        oss << "    }\n";
        oss << "    return col > 0;\n";
        oss << "}\n\n";
    }

    oss << "struct AtlasPubRegion {\n";
    oss << "    std::string name;\n";
    oss << "    int c0, c1, r0, r1;\n";
    oss << "};\n\n";

    oss << "static void SetAtlasPubStyle() {\n";
    oss << "    // Official CERN ATLASStyle (AtlasStyle.C)\n";
    oss << "    gStyle->SetOptStat(0);\n";
    oss << "    gStyle->SetOptTitle(0);\n";
    oss << "    gStyle->SetOptFit(0);\n";
    oss << "    gStyle->SetCanvasBorderMode(0);\n";
    oss << "    gStyle->SetPadBorderMode(0);\n";
    oss << "    gStyle->SetFrameBorderMode(0);\n";
    oss << "    gStyle->SetCanvasColor(0);\n";
    oss << "    gStyle->SetPadColor(0);\n";
    oss << "    gStyle->SetFrameFillColor(0);\n";
    oss << "    gStyle->SetFrameLineWidth(2);\n";
    oss << "    gStyle->SetPadGridX(0);\n";
    oss << "    gStyle->SetPadGridY(0);\n";
    oss << "    gStyle->SetPadTickX(1);\n";
    oss << "    gStyle->SetPadTickY(1);\n";
    oss << "    gStyle->SetTickLength(0.03, \"x\");\n";
    oss << "    gStyle->SetTickLength(0.02, \"y\");\n";
    oss << "    gStyle->SetNdivisions(505, \"xyz\");\n";
    oss << "    gStyle->SetEndErrorSize(0);\n";
    oss << "    gStyle->SetLegendBorderSize(0);\n";
    oss << "    gStyle->SetLegendFillColor(0);\n";
    oss << "    gStyle->SetPadLeftMargin(0.15);\n";
    oss << "    gStyle->SetPadRightMargin(0.06);\n";
    oss << "    gStyle->SetPadTopMargin(0.12);\n";
    oss << "    gStyle->SetPadBottomMargin(0.15);\n";
    oss << "    gStyle->SetTextFont(42);\n";
    oss << "    gStyle->SetLabelFont(42, \"xyz\");\n";
    oss << "    gStyle->SetTitleFont(42, \"xyz\");\n";
    oss << "    gStyle->SetLabelSize(0.042, \"xyz\");\n";
    oss << "    gStyle->SetTitleSize(0.048, \"xyz\");\n";
    oss << "    gStyle->SetTitleOffset(1.30, \"x\");\n";
    oss << "    gStyle->SetTitleOffset(1.35, \"y\");\n";
    oss << "    gStyle->SetTitleOffset(1.30, \"z\");\n";
    if (ctx.colormap == ColormapId::CernBird) {
        oss << "    gStyle->SetPalette(kBird);\n";
    } else if (ctx.colormap == ColormapId::Viridis) {
        oss << "    gStyle->SetPalette(kViridis);\n";
    } else if (ctx.colormap == ColormapId::Plasma) {
        oss << "    Double_t stops[7] = {0.00, 0.18, 0.35, 0.52, 0.68, 0.84, 1.00};\n";
        oss << "    Double_t red[7]   = {0.051, 0.329, 0.545, 0.725, 0.859, 0.957, 0.941};\n";
        oss << "    Double_t green[7] = {0.031, 0.008, 0.039, 0.196, 0.361, 0.533, 0.976};\n";
        oss << "    Double_t blue[7]  = {0.529, 0.639, 0.647, 0.537, 0.408, 0.286, 0.129};\n";
        oss << "    TColor::CreateGradientColorTable(7, stops, red, green, blue, 255);\n";
        oss << "    gStyle->SetNumberContours(255);\n";
    } else if (ctx.colormap == ColormapId::Inferno) {
        oss << "    Double_t stops[7] = {0.00, 0.18, 0.36, 0.54, 0.72, 0.86, 1.00};\n";
        oss << "    Double_t red[7]   = {0.000, 0.157, 0.396, 0.624, 0.831, 0.961, 0.988};\n";
        oss << "    Double_t green[7] = {0.000, 0.043, 0.082, 0.165, 0.282, 0.490, 1.000};\n";
        oss << "    Double_t blue[7]  = {0.016, 0.329, 0.431, 0.388, 0.259, 0.082, 0.643};\n";
        oss << "    TColor::CreateGradientColorTable(7, stops, red, green, blue, 255);\n";
        oss << "    gStyle->SetNumberContours(255);\n";
    } else { // Turbo
        oss << "    Double_t stops[8] = {0.00, 0.16, 0.33, 0.50, 0.66, 0.82, 0.92, 1.00};\n";
        oss << "    Double_t red[8]   = {0.188, 0.275, 0.157, 0.196, 0.643, 0.933, 0.984, 0.478};\n";
        oss << "    Double_t green[8] = {0.071, 0.420, 0.737, 0.949, 0.988, 0.812, 0.494, 0.016};\n";
        oss << "    Double_t blue[8]  = {0.231, 0.890, 0.922, 0.596, 0.235, 0.227, 0.129, 0.012};\n";
        oss << "    TColor::CreateGradientColorTable(8, stops, red, green, blue, 255);\n";
        oss << "    gStyle->SetNumberContours(255);\n";
    }
    oss << "}\n\n";

    oss << "static void DrawAtlasHeader(const char* subtitle) {\n";
    if (cfg.show_atlas_header) {
        std::string hdr;
        if (!exp_tag.empty() && !stat_tag.empty()) {
            hdr = "#bf{#it{" + exp_tag + "}}  " + stat_tag;
        } else if (!exp_tag.empty()) {
            hdr = "#bf{#it{" + exp_tag + "}}";
        } else {
            hdr = stat_tag;
        }
        if (!hdr.empty()) {
            oss << "    TLatex lat;\n";
            oss << "    lat.SetNDC(true);\n";
            oss << "    lat.SetTextFont(42);\n";
            oss << "    lat.SetTextSize(0.044);\n";
            oss << "    lat.DrawLatex(0.15, 0.945, \"" << hdr << "\");\n";
        }
        oss << "    TText subT;\n";
        oss << "    subT.SetNDC(true);\n";
        oss << "    subT.SetTextFont(42);\n";
        oss << "    const size_t subLen = subtitle ? std::string(subtitle).size() : 0;\n";
        oss << "    const double subSize = (subLen > 74) ? std::max(0.017, 0.028 * 74.0 / (double)subLen) : 0.028;\n";
        oss << "    subT.SetTextSize(subSize);\n";
        oss << "    subT.DrawText(0.15, 0.900, subtitle);\n";
    } else {
        oss << "    (void)subtitle;\n";
    }
    oss << "}\n\n";

    oss << "void cern_publication_export(const char* rootPath = \"" << src_file << "\") {\n";
    oss << "    SetAtlasPubStyle();\n";
    oss << "    const int N_COLS = " << info.n_cols << ";\n";
    oss << "    const int N_ROWS = " << info.n_rows << ";\n";
    oss << "    const int TOTAL_PIXELS = N_COLS * N_ROWS;\n";
    oss << "    const int SEL_Q_IDX = " << qi << ";\n";
    const int n_eff_reg = static_cast<int>(eff_regs.size());
    const int diff_ia = (n_eff_reg > 0) ? std::clamp(ctx.diff_reg_a, 0, n_eff_reg - 1) : 0;
    int diff_ib = (n_eff_reg > 1) ? std::clamp(ctx.diff_reg_b, 0, n_eff_reg - 1) : 0;
    if (n_eff_reg > 1 && diff_ib == diff_ia) diff_ib = (diff_ia == 0) ? 1 : 0;
    const RegionDef mq_target = (ctx.multi_q_target_region >= 0 &&
                                 ctx.multi_q_target_region < static_cast<int>(ctx.visible_regions.size()))
                                    ? ctx.visible_regions[static_cast<size_t>(ctx.multi_q_target_region)]
                                    : make_whole_chip_region(info);
    const std::string sub_str_mq = root_escape(build_auto_subtitle(ds, cfg, ctx, false) + " | Target: " + mq_target.name);

    bool has_user_regions = false;
    bool has_whole_chip_reg = false;
    for (const auto& r : ctx.visible_regions) {
        if (!r.visible) continue;
        has_user_regions = true;
        if (r.col_min == 0 && r.col_max == info.n_cols - 1 &&
            r.row_min == 0 && r.row_max == info.n_rows - 1) {
            has_whole_chip_reg = true;
        }
    }

    const int active_ref_col = (cfg.show_col250_guide && cfg.ref_col >= 0 && cfg.ref_col < info.n_cols)
        ? cfg.ref_col : -1;

    oss << "    const bool USE_ZOH = " << (ctx.data_mode == DataMode::ZOH ? "true" : "false") << ";\n";
    oss << "    const bool INCLUDE_ZERO = " << (ctx.include_zero ? "true" : "false") << ";\n";
    oss << "    const bool SWAP_AXES = " << (ctx.axes_row_x ? "true" : "false") << ";\n";
    oss << "    const bool FIXED_SCALE = " << (ctx.fixed_scale ? "true" : "false") << ";\n";
    oss << "    const bool OVERLAY_REGIONS = " << ((cfg.overlay_regions_on_maps && has_user_regions) ? "true" : "false") << ";\n";
    oss << "    const bool HAS_USER_REGIONS = " << (has_user_regions ? "true" : "false") << ";\n";
    oss << "    const bool OVERLAY_PIXELS = " << (cfg.overlay_pixels_on_maps ? "true" : "false") << ";\n";
    oss << "    const bool OVERLAY_DEAD_TOT = " << (cfg.overlay_dead_on_tot ? "true" : "false") << ";\n";
    oss << "    const bool SHOW_DEAD_LABELS = " << (cfg.show_dead_labels ? "true" : "false") << ";\n";
    oss << "    const bool SHOW_DELTA_SE_BARS = " << (cfg.show_delta_se_bars ? "true" : "false") << ";\n";
    oss << "    const bool OVERLAY_REGIONS_PROFILES = " << (cfg.overlay_regions_profiles ? "true" : "false") << ";\n";
    oss << "    const bool SHOW_RAW_MARKERS = " << (cfg.show_raw_markers ? "true" : "false") << ";\n";
    oss << "    const bool HAS_WHOLE_CHIP_REG = " << (has_whole_chip_reg ? "true" : "false") << ";\n";
    oss << "    const int REF_COL = " << active_ref_col << ";\n";
    oss << "    const int DIFF_A = " << diff_ia << ";\n";
    oss << "    const int DIFF_B = " << diff_ib << ";\n";
    oss << "    const int MQ_C0 = " << mq_target.col_min << ", MQ_C1 = " << mq_target.col_max
        << ", MQ_R0 = " << mq_target.row_min << ", MQ_R1 = " << mq_target.row_max << ";\n";
    oss << "    const int W = " << cfg.width_px << ";\n";
    oss << "    const int H = " << cfg.height_px << ";\n\n";

    oss << "    std::vector<AtlasPubRegion> regions = {\n";
    for (size_t i = 0; i < eff_regs.size(); ++i) {
        oss << "        {\"" << root_escape(eff_regs[i].name) << "\", "
            << eff_regs[i].col_min << ", " << eff_regs[i].col_max << ", "
            << eff_regs[i].row_min << ", " << eff_regs[i].row_max << "}";
        if (i + 1 < eff_regs.size()) oss << ",";
        oss << "\n";
    }
    oss << "    };\n";

    oss << "    std::vector<int> multiQ = {";
    for (size_t i = 0; i < multi_q.size(); ++i) {
        if (i > 0) oss << ", ";
        oss << multi_q[i];
    }
    oss << "};\n";

    oss << "    std::vector<std::pair<int,int>> pinnedPixels = {";
    for (size_t i = 0; i < ctx.pinned_pixels.size(); ++i) {
        if (i > 0) oss << ", ";
        oss << "{" << ctx.pinned_pixels[i].col << ", " << ctx.pinned_pixels[i].row << "}";
    }
    oss << "};\n\n";

    if (info.is_json_source) {
        oss << "    (void)rootPath;\n";
        oss << "    // Pass 1: YARR JSON charge steps & source files\n";
        oss << "    std::vector<double> uCharges = {";
        oss << std::setprecision(10);
        for (size_t k = 0; k < info.charges.size(); ++k) {
            if (k > 0) oss << ", ";
            oss << info.charges[k];
        }
        oss << "};\n";
        oss << "    std::vector<std::string> jsonFiles = {\n";
        for (size_t k = 0; k < info.source_json_files.size(); ++k) {
            oss << "        \"" << root_escape(info.source_json_files[k]) << "\"";
            if (k + 1 < info.source_json_files.size()) oss << ",";
            oss << "\n";
        }
        oss << "    };\n";
        oss << "    const int nQ = (int)uCharges.size();\n";
        oss << "    if (nQ <= 0) { std::cerr << \"No charge steps found in JSON dataset.\" << std::endl; return; }\n";
        oss << "    const int qIdx = std::max(0, std::min(SEL_Q_IDX, nQ - 1));\n\n";
    } else {
        oss << "    std::unique_ptr<TFile> f(TFile::Open(rootPath, \"READ\"));\n";
        oss << "    if (!f || f->IsZombie()) { std::cerr << \"Cannot open \" << rootPath << std::endl; return; }\n";
        oss << "    TTree* tree = dynamic_cast<TTree*>(f->Get(\"CalibrationTree\"));\n";
        oss << "    if (!tree) { std::cerr << \"CalibrationTree missing.\" << std::endl; return; }\n\n";

        oss << "    // Pass 1: collect unique sorted charge steps\n";
        oss << "    std::map<long long, double> qMap;\n";
        oss << "    {\n";
        oss << "        TTreeReader r1(tree);\n";
        oss << "        TTreeReaderValue<std::vector<double>> charges(r1, \"charges\");\n";
        oss << "        while (r1.Next()) {\n";
        oss << "            for (double q : *charges) if (std::isfinite(q) && std::fabs(q) <= 1e12) qMap[(long long)std::llround(q * 1000.0)] = q;\n";
        oss << "        }\n";
        oss << "    }\n";
        oss << "    std::vector<double> uCharges;\n";
        oss << "    for (const auto& kv : qMap) {\n";
        oss << "        if (uCharges.empty() || std::fabs(kv.second - uCharges.back()) > 1e-3) uCharges.push_back(kv.second);\n";
        oss << "    }\n";
        oss << "    const int nQ = (int)uCharges.size();\n";
        oss << "    if (nQ <= 0) { std::cerr << \"No finite charge steps found in CalibrationTree.\" << std::endl; return; }\n";
        oss << "    const int qIdx = std::max(0, std::min(SEL_Q_IDX, nQ - 1));\n\n";
    }

    oss << "    // Allocate selected empirical accumulators (Welford online mean & M2)\n";
    oss << "    const int NX = SWAP_AXES ? N_ROWS : N_COLS;\n";
    oss << "    const int NY = SWAP_AXES ? N_COLS : N_ROWS;\n";
    oss << "    const char* X_LBL = SWAP_AXES ? \"Row Index\" : \"Column Index\";\n";
    oss << "    const char* Y_LBL = SWAP_AXES ? \"Column Index\" : \"Row Index\";\n";
    oss << "    TH2D* h2ToT = new TH2D(\"h2_tot\", Form(\";%s;%s;ToT [BC]\", X_LBL, Y_LBL), NX, 0, NX, NY, 0, NY);\n";
    oss << "    TH2D* h2LeastQ = new TH2D(\"h2_least_q\", Form(\";%s;%s;Turn-on Q [e-]\", X_LBL, Y_LBL), NX, 0, NX, NY, 0, NY);\n";
    oss << "    TH2D* h2Dead = new TH2D(\"h2_dead\", Form(\";%s;%s\", X_LBL, Y_LBL), NX, 0, NX, NY, 0, NY);\n";
    oss << "    TH1D* hDeadCol = new TH1D(\"h_dead_col\", \";Column Index;Dead Pixels / Column\", N_COLS, 0, N_COLS);\n";
    oss << "    TH1D* hDeadRow = new TH1D(\"h_dead_row\", \";Row Index;Dead Pixels / Row\", N_ROWS, 0, N_ROWS);\n";
    oss << "    const size_t nReg = regions.size();\n";
    oss << "    std::vector<double> chipSum(nQ, 0.0);\n";
    oss << "    std::vector<int> chipCnt(nQ, 0);\n";
    oss << "    std::vector<std::vector<double>> regMean(nReg, std::vector<double>(nQ, 0.0));\n";
    oss << "    std::vector<std::vector<double>> regM2(nReg, std::vector<double>(nQ, 0.0));\n";
    oss << "    std::vector<std::vector<int>> regCnt(nReg, std::vector<int>(nQ, 0));\n";
    oss << "    std::vector<double> dAO_mean(nQ, 0.0), dAO_m2(nQ, 0.0);\n";
    oss << "    std::vector<double> dBO_mean(nQ, 0.0), dBO_m2(nQ, 0.0);\n";
    oss << "    std::vector<double> dAB_mean(nQ, 0.0), dAB_m2(nQ, 0.0);\n";
    oss << "    std::vector<int> dAO_cnt(nQ, 0), dBO_cnt(nQ, 0), dAB_cnt(nQ, 0);\n";
    oss << "    std::vector<TH1D*> regHists(nReg, nullptr);\n";
    oss << "    for (size_t ri = 0; ri < nReg; ++ri) {\n";
    oss << "        regHists[ri] = new TH1D(Form(\"h_reg_%zu\", ri), \";ToT [BC];" << hist_y_title << "\", 160, 0.0, 16.0);\n";
    oss << "    }\n";
    oss << "    std::vector<TH1D*> multiHists(multiQ.size(), nullptr);\n";
    oss << "    std::vector<double> mqSum(multiQ.size(), 0.0);\n";
    oss << "    std::vector<int> mqCnt(multiQ.size(), 0);\n";
    oss << "    for (size_t mi = 0; mi < multiQ.size(); ++mi) {\n";
    oss << "        multiHists[mi] = new TH1D(Form(\"h_mq_%zu\", mi), \";ToT [BC];" << hist_y_title << "\", 160, 0.0, 16.0);\n";
    oss << "    }\n";
    oss << "    std::vector<double> rowSum(N_ROWS, 0.0), colSum(N_COLS, 0.0);\n";
    oss << "    std::vector<int> rowCnt(N_ROWS, 0), colCnt(N_COLS, 0);\n";
    oss << "    std::vector<std::vector<double>> regRowSum(nReg, std::vector<double>(N_ROWS, 0.0));\n";
    oss << "    std::vector<std::vector<int>> regRowCnt(nReg, std::vector<int>(N_ROWS, 0));\n";
    oss << "    std::vector<std::vector<double>> regColSum(nReg, std::vector<double>(N_COLS, 0.0));\n";
    oss << "    std::vector<std::vector<int>> regColCnt(nReg, std::vector<int>(N_COLS, 0));\n";
    oss << "    std::vector<int> deadCols, deadRows;\n";
    oss << "    std::vector<double> pixRaw((size_t)TOTAL_PIXELS * (size_t)nQ, std::numeric_limits<double>::quiet_NaN());\n";
    oss << "    std::vector<std::vector<double>> pinZOH(pinnedPixels.size(), std::vector<double>(nQ, std::nan(\"\")));\n";
    oss << "    std::vector<std::vector<double>> pinRaw(pinnedPixels.size(), std::vector<double>(nQ, std::nan(\"\")));\n\n";

    oss << "    auto welfordPush = [](int& cnt, double& mean, double& m2, double x) {\n";
    oss << "        cnt++;\n";
    oss << "        double delta = x - mean;\n";
    oss << "        mean += delta / cnt;\n";
    oss << "        m2 += delta * (x - mean);\n";
    oss << "    };\n";
    if (info.is_json_source) {
        oss << "    // Pass 2A: read full N_COLS x N_ROWS YARR JSON pixel maps into pixRaw\n";
        oss << "    for (int k = 0; k < nQ && k < (int)jsonFiles.size(); ++k) {\n";
        oss << "        std::vector<double> slice;\n";
        oss << "        if (!ReadYarrJson2D(jsonFiles[k], N_COLS, N_ROWS, slice)) return;\n";
        oss << "        for (int pid = 0; pid < TOTAL_PIXELS; ++pid) {\n";
        oss << "            pixRaw[(size_t)pid * (size_t)nQ + (size_t)k] = slice[pid];\n";
        oss << "        }\n";
        oss << "    }\n\n";
    } else {
        oss << "    // Pass 2A: stream empirical pixel records (last-entry-wins on duplicate pixID)\n";
        oss << "    const bool hasPixID = (tree->GetBranch(\"pixID\") != nullptr);\n";
        oss << "    TTreeReader r2(tree);\n";
        oss << "    TTreeReaderValue<std::vector<double>> charges(r2, \"charges\");\n";
        oss << "    TTreeReaderValue<std::vector<double>> tots(r2, \"tots\");\n";
        oss << "    std::unique_ptr<TTreeReaderValue<Int_t>> pixIDVal;\n";
        oss << "    if (hasPixID) pixIDVal.reset(new TTreeReaderValue<Int_t>(r2, \"pixID\"));\n";
        oss << "    auto findQIdx = [&](double q) -> int {\n";
        oss << "        if (!std::isfinite(q) || std::fabs(q) > 1e12) return -1;\n";
        oss << "        auto it = std::lower_bound(uCharges.begin(), uCharges.end(), q - 1e-3);\n";
        oss << "        if (it != uCharges.end() && std::fabs(*it - q) <= 1e-3) return (int)(it - uCharges.begin());\n";
        oss << "        if (it != uCharges.begin()) { --it; if (std::fabs(*it - q) <= 1e-3) return (int)(it - uCharges.begin()); }\n";
        oss << "        return -1;\n";
        oss << "    };\n";
        oss << "    long long entryIdx = 0;\n";
        oss << "    while (r2.Next()) {\n";
        oss << "        long long pid = hasPixID ? (long long)(**pixIDVal) : entryIdx;\n";
        oss << "        ++entryIdx;\n";
        oss << "        if (pid < 0 || pid >= TOTAL_PIXELS) continue;\n";
        oss << "        double* rawSlice = &pixRaw[(size_t)pid * (size_t)nQ];\n";
        oss << "        for (int k = 0; k < nQ; ++k) rawSlice[k] = std::numeric_limits<double>::quiet_NaN();\n";
        oss << "        const auto& cv = *charges;\n";
        oss << "        const auto& tv = *tots;\n";
        oss << "        const size_t len = std::min(cv.size(), tv.size());\n";
        oss << "        for (size_t i = 0; i < len; ++i) {\n";
        oss << "            int qk = findQIdx(cv[i]);\n";
        oss << "            if (qk >= 0 && std::isfinite(tv[i])) {\n";
        oss << "                rawSlice[qk] = tv[i];\n";
        oss << "            }\n";
        oss << "        }\n";
        oss << "    }\n\n";
    }

    oss << "    // Pass 2B: aggregate over full 0..TOTAL_PIXELS matrix (includes unseen pixIDs)\n";
    oss << "    auto snapHistX = [](double v) { return (v >= 0.0 && v < 16.0) ? std::min(15.999999, v + 1e-6) : v; };\n";
    oss << "    std::vector<double> pixCurve(nQ, std::nan(\"\"));\n";
    oss << "    double minLeastQ = 1e30, maxLeastQ = -1e30;\n";
    oss << "    double minToT = 1e30, maxToT = -1e30;\n";
    oss << "    for (int pid = 0; pid < TOTAL_PIXELS; ++pid) {\n";
    oss << "        const double* rawSlice = &pixRaw[(size_t)pid * (size_t)nQ];\n";
    oss << "        const int col = pid / N_ROWS;\n";
    oss << "        const int row = pid % N_ROWS;\n";
    oss << "        const int bx = (SWAP_AXES ? row : col) + 1;\n";
    oss << "        const int by = (SWAP_AXES ? col : row) + 1;\n";
    oss << "        bool hasPos = false;\n";
    oss << "        double leastQ = std::nan(\"\");\n";
    oss << "        for (int k = 0; k < nQ; ++k) {\n";
    oss << "            const double rv = rawSlice[k];\n";
    oss << "            pixCurve[k] = std::isfinite(rv) ? rv : std::nan(\"\");\n";
    oss << "            if (!hasPos && std::isfinite(rv) && rv > 0.0) {\n";
    oss << "                hasPos = true;\n";
    oss << "                leastQ = uCharges[k];\n";
    oss << "            }\n";
    oss << "        }\n";
    oss << "        if (USE_ZOH) {\n";
    oss << "            double last = 0.0;\n";
    oss << "            for (int k = 0; k < nQ; ++k) {\n";
    oss << "                if (std::isfinite(pixCurve[k]) && pixCurve[k] >= 0.0) last = pixCurve[k];\n";
    oss << "                pixCurve[k] = hasPos ? last : 0.0;\n";
    oss << "            }\n";
    oss << "        }\n";
    oss << "        for (int k = 0; k < nQ; ++k) {\n";
    oss << "            const double v = pixCurve[k];\n";
    oss << "            if (std::isfinite(v) && ((INCLUDE_ZERO && v >= 0.0) || v > 0.0)) {\n";
    oss << "                chipSum[k] += v;\n";
    oss << "                chipCnt[k]++;\n";
    oss << "            }\n";
    oss << "        }\n";
    oss << "        if (!hasPos) {\n";
    oss << "            deadCols.push_back(col);\n";
    oss << "            deadRows.push_back(row);\n";
    oss << "            hDeadCol->Fill(col);\n";
    oss << "            hDeadRow->Fill(row);\n";
    oss << "        } else if (std::isfinite(leastQ) && leastQ >= 0.0) {\n";
    oss << "            h2LeastQ->SetBinContent(bx, by, leastQ == 0.0 ? 1e-6 : leastQ);\n";
    oss << "            if (leastQ < minLeastQ) minLeastQ = leastQ;\n";
    oss << "            if (leastQ > maxLeastQ) maxLeastQ = leastQ;\n";
    oss << "        }\n";
    oss << "        const double vSel = pixCurve[qIdx];\n";
    oss << "        if (std::isfinite(vSel) && ((INCLUDE_ZERO && vSel >= 0.0) || vSel > 0.0)) {\n";
    oss << "            h2ToT->SetBinContent(bx, by, (INCLUDE_ZERO && vSel == 0.0) ? 1e-6 : vSel);\n";
    oss << "            if (vSel < minToT) minToT = vSel;\n";
    oss << "            if (vSel > maxToT) maxToT = vSel;\n";
    oss << "            rowSum[row] += vSel; rowCnt[row]++;\n";
    oss << "            colSum[col] += vSel; colCnt[col]++;\n";
    oss << "        }\n";
    oss << "        if (col >= MQ_C0 && col <= MQ_C1 && row >= MQ_R0 && row <= MQ_R1) {\n";
    oss << "            for (size_t mi = 0; mi < multiQ.size(); ++mi) {\n";
    oss << "                int mq = multiQ[mi];\n";
    oss << "                if (mq >= 0 && mq < nQ && std::isfinite(pixCurve[mq]) && ((INCLUDE_ZERO && pixCurve[mq] >= 0.0) || pixCurve[mq] > 0.0)) {\n";
    oss << "                    multiHists[mi]->Fill(snapHistX(pixCurve[mq]));\n";
    oss << "                    mqSum[mi] += pixCurve[mq];\n";
    oss << "                    mqCnt[mi]++;\n";
    oss << "                }\n";
    oss << "            }\n";
    oss << "        }\n";
    oss << "        const bool inA = (nReg >= 2 && col >= regions[DIFF_A].c0 && col <= regions[DIFF_A].c1 && row >= regions[DIFF_A].r0 && row <= regions[DIFF_A].r1);\n";
    oss << "        const bool inB = (nReg >= 2 && col >= regions[DIFF_B].c0 && col <= regions[DIFF_B].c1 && row >= regions[DIFF_B].r0 && row <= regions[DIFF_B].r1);\n";
    oss << "        if (inA || inB) {\n";
    oss << "            for (int k = 0; k < nQ; ++k) {\n";
    oss << "                double v = pixCurve[k];\n";
    oss << "                if (std::isfinite(v) && ((INCLUDE_ZERO && v >= 0.0) || v > 0.0)) {\n";
    oss << "                    if (inA && inB) welfordPush(dAB_cnt[k], dAB_mean[k], dAB_m2[k], v);\n";
    oss << "                    else if (inA) welfordPush(dAO_cnt[k], dAO_mean[k], dAO_m2[k], v);\n";
    oss << "                    else welfordPush(dBO_cnt[k], dBO_mean[k], dBO_m2[k], v);\n";
    oss << "                }\n";
    oss << "            }\n";
    oss << "        }\n";
    oss << "        for (size_t ri = 0; ri < nReg; ++ri) {\n";
    oss << "            const auto& reg = regions[ri];\n";
    oss << "            if (col < reg.c0 || col > reg.c1 || row < reg.r0 || row > reg.r1) continue;\n";
    oss << "            for (int k = 0; k < nQ; ++k) {\n";
    oss << "                double v = pixCurve[k];\n";
    oss << "                if (std::isfinite(v) && ((INCLUDE_ZERO && v >= 0.0) || v > 0.0)) {\n";
    oss << "                    welfordPush(regCnt[ri][k], regMean[ri][k], regM2[ri][k], v);\n";
    oss << "                }\n";
    oss << "            }\n";
    oss << "            if (std::isfinite(vSel) && ((INCLUDE_ZERO && vSel >= 0.0) || vSel > 0.0)) {\n";
    oss << "                regHists[ri]->Fill(snapHistX(vSel));\n";
    oss << "                regRowSum[ri][row] += vSel; regRowCnt[ri][row]++;\n";
    oss << "                regColSum[ri][col] += vSel; regColCnt[ri][col]++;\n";
    oss << "            }\n";
    oss << "        }\n";
    oss << "        for (size_t pi = 0; pi < pinnedPixels.size(); ++pi) {\n";
    oss << "            if (pinnedPixels[pi].first == col && pinnedPixels[pi].second == row) {\n";
    oss << "                pinZOH[pi] = pixCurve;\n";
    oss << "                for (int k = 0; k < nQ; ++k) pinRaw[pi][k] = rawSlice[k];\n";
    oss << "            }\n";
    oss << "        }\n";
    oss << "    }\n\n";

    oss << "    const int kColors[6] = {kAzure+2, kRed+1, kGreen+2, kOrange+7, kViolet+1, kCyan+2};\n";
    oss << "    auto drawMapOverlays = [&](bool drawDead) {\n";
    oss << "        if (drawDead && !deadCols.empty()) {\n";
    oss << "            auto* gDead = new TGraph((int)deadCols.size());\n";
    oss << "            for (size_t i = 0; i < deadCols.size(); ++i) {\n";
    oss << "                gDead->SetPoint((int)i, (SWAP_AXES ? deadRows[i] : deadCols[i]) + 0.5,\n";
    oss << "                                (SWAP_AXES ? deadCols[i] : deadRows[i]) + 0.5);\n";
    oss << "            }\n";
    oss << "            gDead->SetMarkerStyle(21); gDead->SetMarkerColor(kRed+1);\n";
    oss << "            gDead->SetMarkerSize(deadCols.size() <= 60 ? 1.15 : (deadCols.size() <= 400 ? 0.75 : 0.45));\n";
    oss << "            gDead->Draw(\"P SAME\");\n";
    oss << "        }\n";
    oss << "        if (OVERLAY_REGIONS) {\n";
    oss << "            for (size_t ri = 0; ri < nReg; ++ri) {\n";
    oss << "                const auto& r = regions[ri];\n";
    oss << "                double x0 = SWAP_AXES ? r.r0 : r.c0, x1 = SWAP_AXES ? (r.r1 + 1) : (r.c1 + 1);\n";
    oss << "                double y0 = SWAP_AXES ? r.c0 : r.r0, y1 = SWAP_AXES ? (r.c1 + 1) : (r.r1 + 1);\n";
    oss << "                auto* bx = new TBox(x0, y0, x1, y1);\n";
    oss << "                bx->SetFillStyle(0); bx->SetLineColor(kColors[ri % 6]); bx->SetLineWidth(2);\n";
    oss << "                bx->Draw(\"same\");\n";
    oss << "            }\n";
    oss << "        }\n";
    oss << "        if (OVERLAY_PIXELS) {\n";
    oss << "            for (size_t pi = 0; pi < pinnedPixels.size(); ++pi) {\n";
    oss << "                double px = (SWAP_AXES ? pinnedPixels[pi].second : pinnedPixels[pi].first) + 0.5;\n";
    oss << "                double py = (SWAP_AXES ? pinnedPixels[pi].first : pinnedPixels[pi].second) + 0.5;\n";
    oss << "                auto* mk = new TMarker(px, py, 29);\n";
    oss << "                mk->SetMarkerColor(kRed+1); mk->SetMarkerSize(1.5); mk->Draw(\"same\");\n";
    oss << "            }\n";
    oss << "        }\n";
    oss << "    };\n\n";

    if (is_sel(PubDiagramId::ChipToTMap)) {
        oss << "    // [01] 2D Whole-Chip ToT Map\n";
        oss << "    {\n";
        oss << "        TCanvas c(\"c01\", \"Chip ToT Map\", W, H);\n";
        oss << "        c.SetRightMargin(0.17);\n";
        oss << "        if (FIXED_SCALE) { h2ToT->SetMinimum(0.0); h2ToT->SetMaximum(15.0); }\n";
        oss << "        else if (maxToT >= minToT) {\n";
        oss << "            h2ToT->SetMinimum(INCLUDE_ZERO ? 0.0 : minToT);\n";
        oss << "            h2ToT->SetMaximum(maxToT > minToT ? maxToT : minToT + 1.0);\n";
        oss << "        }\n";
        oss << "        h2ToT->GetZaxis()->SetTitleOffset(1.30);\n";
        oss << "        h2ToT->Draw(\"COLZ\");\n";
        oss << "        drawMapOverlays(OVERLAY_DEAD_TOT);\n";
        oss << "        DrawAtlasHeader(\"" << sub_str_q << "\");\n";
        oss << "        c.SaveAs(\"01_chip_tot_map_root.pdf\");\n";
        oss << "    }\n";
    }
    if (is_sel(PubDiagramId::LeastChargeMap)) {
        oss << "    // [02] 2D Turn-on Q Map\n";
        oss << "    {\n";
        oss << "        TCanvas c(\"c02\", \"Turn-on Q Map\", W, H);\n";
        oss << "        c.SetRightMargin(0.21);\n";
        oss << "        if (maxLeastQ >= minLeastQ) {\n";
        oss << "            h2LeastQ->SetMinimum(minLeastQ);\n";
        oss << "            h2LeastQ->SetMaximum(maxLeastQ > minLeastQ ? maxLeastQ : minLeastQ + 1.0);\n";
        oss << "        }\n";
        oss << "        h2LeastQ->GetZaxis()->SetTitleOffset(1.75);\n";
        oss << "        h2LeastQ->Draw(\"COLZ\");\n";
        oss << "        drawMapOverlays(true);\n";
        oss << "        DrawAtlasHeader(\"" << sub_str_ds << "\");\n";
        oss << "        c.SaveAs(\"02_least_charge_map_root.pdf\");\n";
        oss << "    }\n";
    }
    if (is_sel(PubDiagramId::AlwaysDeadMap)) {
        oss << "    // [03] 2D Always-Dead Pixels Map (exact coordinates via TGraph)\n";
        oss << "    {\n";
        oss << "        TCanvas c(\"c03\", \"Always-Dead Map\", W, H);\n";
        oss << "        h2Dead->Draw(\"AXIS\");\n";
        oss << "        if (REF_COL >= 0 && REF_COL < N_COLS) {\n";
        oss << "            auto* rline = SWAP_AXES ? new TLine(0.0, REF_COL + 0.5, (double)N_ROWS, REF_COL + 0.5)\n";
        oss << "                                    : new TLine(REF_COL + 0.5, 0.0, REF_COL + 0.5, (double)N_ROWS);\n";
        oss << "            rline->SetLineColor(kRed+1); rline->SetLineStyle(2); rline->SetLineWidth(1); rline->Draw(\"same\");\n";
        oss << "        }\n";
        oss << "        drawMapOverlays(true);\n";
        oss << "        if (SHOW_DEAD_LABELS && !deadCols.empty() && deadCols.size() <= 40) {\n";
        oss << "            TLatex dl;\n";
        oss << "            dl.SetTextFont(42); dl.SetTextSize(0.022); dl.SetTextColor(kRed+2);\n";
        oss << "            for (size_t i = 0; i < deadCols.size(); ++i) {\n";
        oss << "                double lx = (SWAP_AXES ? deadRows[i] : deadCols[i]) + 2.5;\n";
        oss << "                double ly = (SWAP_AXES ? deadCols[i] : deadRows[i]) + 1.5;\n";
        oss << "                dl.DrawLatex(lx, ly, Form(\"(%d,%d)\", deadCols[i], deadRows[i]));\n";
        oss << "            }\n";
        oss << "        }\n";
        oss << "        DrawAtlasHeader(\"" << sub_str_ds << "\");\n";
        oss << "        c.SaveAs(\"03_always_dead_map_root.pdf\");\n";
        oss << "    }\n";
    }
    if (is_sel(PubDiagramId::MeanToTvsCharge)) {
        oss << "    // [04] Empirical Mean ToT vs Charge\n";
        oss << "    {\n";
        oss << "        TCanvas c(\"c04\", \"Mean ToT vs Charge\", W, H);\n";
        oss << "        TMultiGraph mg;\n";
        oss << "        mg.SetTitle(\";Injected Charge [e-];Mean ToT [BC]\");\n";
        oss << "        TLegend leg(0.18, 0.72, 0.56, 0.86);\n";
        oss << "        leg.SetBorderSize(0); leg.SetFillStyle(0);\n";
        oss << "        for (size_t ri = 0; ri < nReg; ++ri) {\n";
        oss << "            auto* g = new TGraphErrors();\n";
        oss << "            g->SetLineColor(kColors[ri % 6]); g->SetMarkerColor(kColors[ri % 6]);\n";
        oss << "            g->SetMarkerStyle(20 + (int)(ri % 4)); g->SetLineWidth(2);\n";
        oss << "            int pt = 0;\n";
        oss << "            for (int k = 0; k < nQ; ++k) if (regCnt[ri][k] > 0) {\n";
        oss << "                double sd = (regCnt[ri][k] > 1) ? std::sqrt(std::max(0.0, regM2[ri][k] / (regCnt[ri][k] - 1))) : 0.0;\n";
        oss << "                g->SetPoint(pt, uCharges[k], regMean[ri][k]);\n";
        oss << "                g->SetPointError(pt, 0.0, " << (cfg.show_sigma_bars ? "sd" : "0.0") << ");\n";
        oss << "                ++pt;\n";
        oss << "            }\n";
        oss << "            mg.Add(g, \"PL\");\n";
        oss << "            leg.AddEntry(g, Form(\"%s" << (cfg.show_sigma_bars ? " (mean +/- 1 sigma RMS)" : " (mean)") << "\", regions[ri].name.c_str()), \"lp\");\n";
        oss << "        }\n";
        oss << "        mg.Draw(\"A\");\n";
        oss << "        leg.Draw(); DrawAtlasHeader(\"" << sub_str_all << "\");\n";
        oss << "        c.SaveAs(\"04_mean_tot_vs_charge_root.pdf\");\n";
        oss << "    }\n";
    }
    if (is_sel(PubDiagramId::DeltaToTvsCharge) && ctx.visible_regions.size() >= 2) {
        oss << "    // [05] Empirical Delta <ToT> Difference (Region B - A) with +/- 1 Stat. SE (single panel)\n";
        oss << "    if (nReg >= 2) {\n";
        oss << "        TCanvas c(\"c05\", \"Delta ToT vs Charge\", W, H);\n";
        oss << "        auto* g = new TGraphErrors();\n";
        oss << "        int pt = 0;\n";
        oss << "        for (int k = 0; k < nQ; ++k) if (regCnt[DIFF_A][k] > 0 && regCnt[DIFF_B][k] > 0) {\n";
        oss << "            double d = regMean[DIFF_B][k] - regMean[DIFF_A][k];\n";
        oss << "            double se = 0.0;\n";
        oss << "            if (regCnt[DIFF_A][k] > 1 && regCnt[DIFF_B][k] > 1) {\n";
        oss << "                double na = (double)regCnt[DIFF_A][k], nb = (double)regCnt[DIFF_B][k];\n";
        oss << "                double s2A = std::max(0.0, regM2[DIFF_A][k] / (na - 1.0));\n";
        oss << "                double s2B = std::max(0.0, regM2[DIFF_B][k] / (nb - 1.0));\n";
        oss << "                double vAO = (dAO_cnt[k] > 1) ? std::max(0.0, dAO_m2[k] / (dAO_cnt[k] - 1)) : s2A;\n";
        oss << "                double vBO = (dBO_cnt[k] > 1) ? std::max(0.0, dBO_m2[k] / (dBO_cnt[k] - 1)) : s2B;\n";
        oss << "                double vAB = (dAB_cnt[k] > 1) ? std::max(0.0, dAB_m2[k] / (dAB_cnt[k] - 1)) : 0.5 * (s2A + s2B);\n";
        oss << "                double wAB = (1.0 / nb) - (1.0 / na);\n";
        oss << "                double varD = (dAO_cnt[k] * vAO) / (na * na) + (dBO_cnt[k] * vBO) / (nb * nb) + dAB_cnt[k] * wAB * wAB * vAB;\n";
        oss << "                se = std::sqrt(std::max(0.0, varD));\n";
        oss << "            }\n";
        oss << "            g->SetPoint(pt, uCharges[k], d);\n";
        oss << "            g->SetPointError(pt, 0.0, SHOW_DELTA_SE_BARS ? se : 0.0);\n";
        oss << "            ++pt;\n";
        oss << "        }\n";
        oss << "        const double xLo = (nQ >= 2) ? std::max(0.0, uCharges.front() - (uCharges.back() - uCharges.front()) * 0.04) : std::max(0.0, uCharges.front() - 500.0);\n";
        oss << "        const double xHi = (nQ >= 2) ? (uCharges.back() + (uCharges.back() - uCharges.front()) * 0.04) : (uCharges.front() + 500.0);\n";
        oss << "        if (pt > 0) {\n";
        oss << "            g->SetTitle(\";Injected Charge [e-];Delta <ToT> (B - A) [BC]\");\n";
        oss << "            g->SetLineColor(kRed+1); g->SetMarkerColor(kRed+1); g->SetMarkerStyle(20); g->SetMarkerSize(0.75); g->SetLineWidth(2);\n";
        oss << "            g->Draw(\"APL\");\n";
        oss << "            g->GetXaxis()->SetLimits(xLo, xHi);\n";
        oss << "            auto* zline = new TLine(xLo, 0.0, xHi, 0.0);\n";
        oss << "            zline->SetLineStyle(2); zline->SetLineColor(kGray+1); zline->Draw(\"same\");\n";
        oss << "            auto* leg = new TLegend(0.42, 0.17, 0.90, 0.29);\n";
        oss << "            leg->SetBorderSize(0); leg->SetFillStyle(0);\n";
        oss << "            leg->AddEntry(g, Form(\"%s - %s%s\", regions[DIFF_B].name.c_str(), regions[DIFF_A].name.c_str(), SHOW_DELTA_SE_BARS ? \" (+/- 1 Stat. SE)\" : \"\"), \"lp\");\n";
        oss << "            leg->Draw();\n";
        oss << "        } else {\n";
        oss << "            auto* hEmpty = new TH2D(\"h05_empty\", \";Injected Charge [e-];Delta <ToT> (B - A) [BC]\", 10, xLo, xHi, 10, -1.0, 1.0);\n";
        oss << "            hEmpty->Draw(\"AXIS\");\n";
        oss << "            TLatex et; et.SetNDC(true); et.SetTextAlign(22); et.SetTextSize(0.036); et.DrawLatex(0.52, 0.50, \"No valid overlapping charge points\");\n";
        oss << "        }\n";
        oss << "        DrawAtlasHeader(\"" << sub_str_all << "\");\n";
        oss << "        c.SaveAs(\"05_delta_tot_vs_charge_root.pdf\");\n";
        oss << "    }\n";
    }
    if (is_sel(PubDiagramId::RegionToTDist)) {
        oss << "    // [06] Overlaid Region ToT Distributions (0.1 BC)\n";
        oss << "    {\n";
        oss << "        TCanvas c(\"c06\", \"Region ToT Dist\", W, H);\n";
        oss << "        TLegend leg(0.60, 0.72, 0.90, 0.86);\n";
        oss << "        leg.SetBorderSize(0); leg.SetFillStyle(0);\n";
        oss << "        double gmax = 0.0;\n";
        oss << "        for (size_t ri = 0; ri < nReg; ++ri) {\n";
        if (cfg.hist_as_density) {
            oss << "            if (regHists[ri]->Integral(\"width\") > 0.0) regHists[ri]->Scale(1.0 / regHists[ri]->Integral(\"width\"));\n";
        }
        oss << "            gmax = std::max(gmax, regHists[ri]->GetMaximum());\n";
        oss << "        }\n";
        oss << "        for (size_t ri = 0; ri < nReg; ++ri) {\n";
        oss << "            if (ri == 0 && gmax > 0.0) regHists[ri]->SetMaximum(gmax * 1.25);\n";
        oss << "            regHists[ri]->SetLineColor(kColors[ri % 6]); regHists[ri]->SetLineWidth(2);\n";
        oss << "            regHists[ri]->Draw(ri == 0 ? \"HIST\" : \"HIST SAME\");\n";
        oss << "            leg.AddEntry(regHists[ri], regions[ri].name.c_str(), \"l\");\n";
        oss << "        }\n";
        oss << "        leg.Draw(); DrawAtlasHeader(\"" << sub_str_q << "\");\n";
        oss << "        c.SaveAs(\"06_region_tot_dist_root.pdf\");\n";
        oss << "    }\n";
    }
    if (is_sel(PubDiagramId::MultiChargeToTDist)) {
        oss << "    // [07] Multi-Charge ToT Distributions (0.1 BC)\n";
        oss << "    {\n";
        oss << "        TCanvas c(\"c07\", \"Multi-Charge ToT Dist\", W, H);\n";
        oss << "        double gmax = 0.0;\n";
        oss << "        for (size_t mi = 0; mi < multiHists.size(); ++mi) {\n";
        if (cfg.hist_as_density) {
            oss << "            if (multiHists[mi]->Integral(\"width\") > 0.0) multiHists[mi]->Scale(1.0 / multiHists[mi]->Integral(\"width\"));\n";
        }
        oss << "            gmax = std::max(gmax, multiHists[mi]->GetMaximum());\n";
        oss << "        }\n";
        if (cfg.multicharge_split_panels) {
            oss << "        const size_t nP = multiHists.size();\n";
            oss << "        if (nP > 1) {\n";
            oss << "            const double yTop = 0.865, yBot = 0.11, gap = 0.010;\n";
            oss << "            const double ph = (yTop - yBot - gap * (nP - 1)) / (double)nP;\n";
            oss << "            for (size_t mi = 0; mi < nP; ++mi) {\n";
            oss << "                const double y2 = yTop - mi * (ph + gap);\n";
            oss << "                const double y1 = y2 - ph;\n";
            oss << "                const bool isBot = (mi + 1 == nP);\n";
            oss << "                const double padY1 = isBot ? 0.0 : y1;\n";
            oss << "                const double padH = y2 - padY1;\n";
            oss << "                const double padScale = (padH > 1e-6) ? (ph / padH) : 1.0;\n";
            oss << "                c.cd();\n";
            oss << "                auto* pad = new TPad(Form(\"p07_%zu\", mi), \"\", 0.0, padY1, 1.0, y2);\n";
            oss << "                pad->SetLeftMargin(0.14); pad->SetRightMargin(0.05);\n";
            oss << "                pad->SetTopMargin(0.0); pad->SetBottomMargin(isBot ? (y1 / y2) : 0.0);\n";
            oss << "                pad->SetGrid(0, 0); pad->SetTickx(1); pad->SetTicky(1); pad->Draw(); pad->cd();\n";
            oss << "                auto* h = multiHists[mi];\n";
            oss << "                h->SetMinimum(0.0); if (gmax > 0.0) h->SetMaximum(gmax * 1.18);\n";
            oss << "                h->SetLineColor(kColors[mi % 6]); h->SetFillColorAlpha(kColors[mi % 6], 0.14); h->SetLineWidth(2);\n";
            oss << "                h->GetYaxis()->SetNdivisions(303); h->GetYaxis()->SetTitle(\"\");\n";
            oss << "                h->GetYaxis()->SetLabelSize(0.11 * padScale);\n";
            oss << "                if (!isBot) { h->GetXaxis()->SetLabelSize(0.0); h->GetXaxis()->SetTitle(\"\"); }\n";
            oss << "                else { h->GetXaxis()->SetLabelSize(0.10 * padScale); h->GetXaxis()->SetTitleSize(0.11 * padScale); h->GetXaxis()->SetTitle(\"ToT [BC]\"); }\n";
            oss << "                h->Draw(\"HIST\");\n";
            oss << "                const double exactMean = (mqCnt[mi] > 0) ? (mqSum[mi] / mqCnt[mi]) : h->GetMean();\n";
            oss << "                TLatex ql; ql.SetNDC(); ql.SetTextFont(62); ql.SetTextSize(0.13 * padScale); ql.SetTextColor(kColors[mi % 6]);\n";
            oss << "                const bool onLeft = (exactMean >= 8.5);\n";
            oss << "                ql.SetTextAlign(onLeft ? 13 : 33);\n";
            oss << "                const double yText = 1.0 - 0.14 * padScale;\n";
            oss << "                const double qVal = (multiQ[mi] >= 0 && multiQ[mi] < nQ) ? uCharges[multiQ[mi]] : 0.0;\n";
            oss << "                ql.DrawLatex(onLeft ? 0.17 : 0.92, yText, Form(\"Q = %.0f e-  (Mean %.2f BC)\", qVal, exactMean));\n";
            oss << "            }\n";
            oss << "            c.cd();\n";
            oss << "            TLatex yt; yt.SetNDC(); yt.SetTextFont(42); yt.SetTextSize(0.042); yt.SetTextAngle(90); yt.SetTextAlign(33);\n";
            oss << "            yt.DrawLatex(0.045, 0.865, \"" << hist_y_title << "\");\n";
            oss << "            DrawAtlasHeader(\"" << sub_str_mq << "\");\n";
            oss << "        } else if (nP == 1) {\n";
            oss << "            if (gmax > 0.0) multiHists[0]->SetMaximum(gmax * 1.25);\n";
            oss << "            multiHists[0]->SetLineColor(kColors[0]); multiHists[0]->SetLineWidth(2);\n";
            oss << "            multiHists[0]->Draw(\"HIST\");\n";
            oss << "            auto* leg = new TLegend(0.60, 0.74, 0.90, 0.86); leg->SetBorderSize(0); leg->SetFillStyle(0);\n";
            oss << "            const double qVal = (multiQ[0] >= 0 && multiQ[0] < nQ) ? uCharges[multiQ[0]] : 0.0;\n";
            oss << "            leg->AddEntry(multiHists[0], Form(\"Q = %.0f e-\", qVal), \"l\"); leg->Draw();\n";
            oss << "            DrawAtlasHeader(\"" << sub_str_mq << "\");\n";
            oss << "        }\n";
        } else {
            oss << "        TLegend leg(0.60, 0.68, 0.90, 0.86);\n";
            oss << "        leg.SetBorderSize(0); leg.SetFillStyle(0);\n";
            oss << "        for (size_t mi = 0; mi < multiHists.size(); ++mi) {\n";
            oss << "            if (mi == 0 && gmax > 0.0) multiHists[mi]->SetMaximum(gmax * 1.25);\n";
            oss << "            multiHists[mi]->SetLineColor(kColors[mi % 6]); multiHists[mi]->SetLineWidth(2);\n";
            oss << "            multiHists[mi]->Draw(mi == 0 ? \"HIST\" : \"HIST SAME\");\n";
            oss << "            const double qVal = (multiQ[mi] >= 0 && multiQ[mi] < nQ) ? uCharges[multiQ[mi]] : 0.0;\n";
            oss << "            leg.AddEntry(multiHists[mi], Form(\"Q = %.0f e-\", qVal), \"l\");\n";
            oss << "        }\n";
            oss << "        leg.Draw(); DrawAtlasHeader(\"" << sub_str_mq << "\");\n";
        }
        oss << "        c.SaveAs(\"07_multicharge_tot_dist_root.pdf\");\n";
        oss << "    }\n";
    }
    if (is_sel(PubDiagramId::PixelVsRegionTraces) && !ctx.pinned_pixels.empty()) {
        oss << "    // [08] Pinned Pixel Traces vs Whole Chip & Regions\n";
        oss << "    {\n";
        oss << "        TCanvas c(\"c08\", \"Pixel Traces\", W, H);\n";
        oss << "        TMultiGraph mg;\n";
        oss << "        mg.SetTitle(\";Injected Charge [e-];ToT [BC]\");\n";
        oss << "        TLegend leg(0.18, 0.66, 0.56, 0.86);\n";
        oss << "        leg.SetBorderSize(0); leg.SetFillStyle(0);\n";
        oss << "        if (!HAS_WHOLE_CHIP_REG) {\n";
        oss << "            auto* gChip = new TGraph();\n";
        oss << "            gChip->SetLineColor(kGray+2); gChip->SetMarkerColor(kGray+2); gChip->SetMarkerStyle(21); gChip->SetLineStyle(2); gChip->SetLineWidth(2);\n";
        oss << "            int ptC = 0; for (int k = 0; k < nQ; ++k) if (chipCnt[k] > 0) gChip->SetPoint(ptC++, uCharges[k], chipSum[k] / chipCnt[k]);\n";
        oss << "            if (ptC > 0) { mg.Add(gChip, ptC == 1 ? \"P\" : \"L\"); leg.AddEntry(gChip, \"Whole Chip Mean\", ptC == 1 ? \"p\" : \"l\"); }\n";
        oss << "        }\n";
        oss << "        if (HAS_USER_REGIONS) {\n";
        oss << "            for (size_t ri = 0; ri < nReg; ++ri) {\n";
        oss << "                auto* gr = new TGraph();\n";
        oss << "                gr->SetLineColor(kColors[ri % 6]); gr->SetMarkerColor(kColors[ri % 6]); gr->SetMarkerStyle(22); gr->SetLineStyle(7); gr->SetLineWidth(2);\n";
        oss << "                int pt = 0; for (int k = 0; k < nQ; ++k) if (regCnt[ri][k] > 0) gr->SetPoint(pt++, uCharges[k], regMean[ri][k]);\n";
        oss << "                if (pt > 0) { mg.Add(gr, pt == 1 ? \"P\" : \"L\"); leg.AddEntry(gr, Form(\"%s Mean\", regions[ri].name.c_str()), pt == 1 ? \"p\" : \"l\"); }\n";
        oss << "            }\n";
        oss << "        }\n";
        oss << "        TGraph* gRawEx = nullptr;\n";
        oss << "        for (size_t pi = 0; pi < pinnedPixels.size(); ++pi) {\n";
        oss << "            auto* g = new TGraph();\n";
        oss << "            g->SetLineColor(kColors[(pi + 1) % 6]); g->SetMarkerColor(kColors[(pi + 1) % 6]); g->SetMarkerStyle(20); g->SetLineWidth(2);\n";
        oss << "            int pt = 0;\n";
        oss << "            for (int k = 0; k < nQ; ++k) if (std::isfinite(pinZOH[pi][k]) && pinZOH[pi][k] >= 0.0) g->SetPoint(pt++, uCharges[k], pinZOH[pi][k]);\n";
        oss << "            if (pt > 0) { mg.Add(g, pt == 1 ? \"P\" : \"PL\"); leg.AddEntry(g, Form(\"Pixel (%d,%d)\", pinnedPixels[pi].first, pinnedPixels[pi].second), \"lp\"); }\n";
        oss << "            if (USE_ZOH && SHOW_RAW_MARKERS) {\n";
        oss << "                auto* grRaw = new TGraph();\n";
        oss << "                grRaw->SetMarkerStyle(27); grRaw->SetMarkerSize(1.2); grRaw->SetMarkerColor(kColors[(pi + 1) % 6]);\n";
        oss << "                int pr = 0;\n";
        oss << "                for (int k = 0; k < nQ; ++k) if (std::isfinite(pinRaw[pi][k]) && pinRaw[pi][k] >= 0.0) grRaw->SetPoint(pr++, uCharges[k], pinRaw[pi][k]);\n";
        oss << "                if (pr > 0) { mg.Add(grRaw, \"P\"); if (!gRawEx) gRawEx = grRaw; }\n";
        oss << "            }\n";
        oss << "        }\n";
        oss << "        if (gRawEx) leg.AddEntry(gRawEx, \"Stored TTree Point (Raw)\", \"p\");\n";
        oss << "        mg.Draw(\"A\");\n";
        oss << "        leg.Draw(); DrawAtlasHeader(\"" << sub_str_all << "\");\n";
        oss << "        c.SaveAs(\"08_pixel_vs_region_root.pdf\");\n";
        oss << "    }\n";
    }
    if (is_sel(PubDiagramId::RowAverageProfile)) {
        oss << "    // [09] 1D Row Average Profile (Whole Chip + Visible Regions)\n";
        oss << "    {\n";
        oss << "        TCanvas c(\"c09\", \"Row Average Profile\", W, H);\n";
        oss << "        TMultiGraph mg;\n";
        oss << "        mg.SetTitle(\";Row Index;Row-Averaged ToT [BC]\");\n";
        oss << "        TLegend leg(0.62, 0.72, 0.91, 0.86);\n";
        oss << "        leg.SetBorderSize(0); leg.SetFillStyle(0);\n";
        oss << "        bool anyR = false; double ymin = 1e9, ymax = -1e9;\n";
        oss << "        if (!OVERLAY_REGIONS_PROFILES || !HAS_WHOLE_CHIP_REG) {\n";
        oss << "            auto* gChip = new TGraph();\n";
        oss << "            gChip->SetLineColor(kGray+3); gChip->SetMarkerColor(kGray+3); gChip->SetMarkerStyle(20); gChip->SetLineWidth(2);\n";
        oss << "            int ptC = 0; for (int r = 0; r < N_ROWS; ++r) if (rowCnt[r] > 0) { double v = rowSum[r] / rowCnt[r]; gChip->SetPoint(ptC++, r, v); anyR = true; ymin = std::min(ymin, v); ymax = std::max(ymax, v); }\n";
        oss << "            if (ptC > 0) { mg.Add(gChip, ptC == 1 ? \"P\" : \"L\"); leg.AddEntry(gChip, \"Whole Chip\", ptC == 1 ? \"p\" : \"l\"); }\n";
        oss << "        }\n";
        oss << "        if (OVERLAY_REGIONS_PROFILES && HAS_USER_REGIONS) {\n";
        oss << "            for (size_t ri = 0; ri < nReg; ++ri) {\n";
        oss << "                auto* gr = new TGraph();\n";
        oss << "                gr->SetLineColor(kColors[ri % 6]); gr->SetMarkerColor(kColors[ri % 6]); gr->SetMarkerStyle(20); gr->SetLineWidth(2);\n";
        oss << "                int pt = 0; for (int r = 0; r < N_ROWS; ++r) if (regRowCnt[ri][r] > 0) { double v = regRowSum[ri][r] / regRowCnt[ri][r]; gr->SetPoint(pt++, r, v); anyR = true; ymin = std::min(ymin, v); ymax = std::max(ymax, v); }\n";
        oss << "                if (pt > 0) { mg.Add(gr, pt == 1 ? \"P\" : \"L\"); leg.AddEntry(gr, regions[ri].name.c_str(), pt == 1 ? \"p\" : \"l\"); }\n";
        oss << "            }\n";
        oss << "        }\n";
        oss << "        if (anyR) { double sp = std::max(0.2, ymax - ymin); mg.SetMinimum(std::max(0.0, ymin - 0.14 * sp)); mg.SetMaximum(ymax + 0.24 * sp); }\n";
        oss << "        mg.Draw(\"A\"); leg.Draw(); DrawAtlasHeader(\"" << sub_str_q << "\");\n";
        oss << "        c.SaveAs(\"09_row_average_profile_root.pdf\");\n";
        oss << "    }\n";
    }
    if (is_sel(PubDiagramId::ColAverageProfile)) {
        oss << "    // [10] 1D Column Average Profile (Whole Chip + Visible Regions)\n";
        oss << "    {\n";
        oss << "        TCanvas c(\"c10\", \"Col Average Profile\", W, H);\n";
        oss << "        TMultiGraph mg;\n";
        oss << "        mg.SetTitle(\";Column Index;Column-Averaged ToT [BC]\");\n";
        oss << "        TLegend leg(0.62, 0.72, 0.91, 0.86);\n";
        oss << "        leg.SetBorderSize(0); leg.SetFillStyle(0);\n";
        oss << "        bool anyC = false; double ymin = 1e9, ymax = -1e9;\n";
        oss << "        if (!OVERLAY_REGIONS_PROFILES || !HAS_WHOLE_CHIP_REG) {\n";
        oss << "            auto* gChip = new TGraph();\n";
        oss << "            gChip->SetLineColor(kGray+3); gChip->SetMarkerColor(kGray+3); gChip->SetMarkerStyle(20); gChip->SetLineWidth(2);\n";
        oss << "            int ptC = 0; for (int col = 0; col < N_COLS; ++col) if (colCnt[col] > 0) { double v = colSum[col] / colCnt[col]; gChip->SetPoint(ptC++, col, v); anyC = true; ymin = std::min(ymin, v); ymax = std::max(ymax, v); }\n";
        oss << "            if (ptC > 0) { mg.Add(gChip, ptC == 1 ? \"P\" : \"L\"); leg.AddEntry(gChip, \"Whole Chip\", ptC == 1 ? \"p\" : \"l\"); }\n";
        oss << "        }\n";
        oss << "        if (OVERLAY_REGIONS_PROFILES && HAS_USER_REGIONS) {\n";
        oss << "            for (size_t ri = 0; ri < nReg; ++ri) {\n";
        oss << "                auto* gr = new TGraph();\n";
        oss << "                gr->SetLineColor(kColors[ri % 6]); gr->SetMarkerColor(kColors[ri % 6]); gr->SetMarkerStyle(20); gr->SetLineWidth(2);\n";
        oss << "                int pt = 0; for (int col = 0; col < N_COLS; ++col) if (regColCnt[ri][col] > 0) { double v = regColSum[ri][col] / regColCnt[ri][col]; gr->SetPoint(pt++, col, v); anyC = true; ymin = std::min(ymin, v); ymax = std::max(ymax, v); }\n";
        oss << "                if (pt > 0) { mg.Add(gr, pt == 1 ? \"P\" : \"L\"); leg.AddEntry(gr, regions[ri].name.c_str(), pt == 1 ? \"p\" : \"l\"); }\n";
        oss << "            }\n";
        oss << "        }\n";
        oss << "        if (anyC) { double sp = std::max(0.2, ymax - ymin); mg.SetMinimum(std::max(0.0, ymin - 0.14 * sp)); mg.SetMaximum(ymax + 0.24 * sp); }\n";
        oss << "        mg.Draw(\"A\");\n";
        oss << "        if (REF_COL >= 0 && REF_COL < N_COLS && anyC) {\n";
        oss << "            double sp = std::max(0.2, ymax - ymin);\n";
        oss << "            auto* rline = new TLine(REF_COL, std::max(0.0, ymin - 0.14 * sp), REF_COL, ymax + 0.24 * sp);\n";
        oss << "            rline->SetLineColor(kRed+1); rline->SetLineStyle(2); rline->SetLineWidth(2); rline->Draw(\"same\");\n";
        oss << "        }\n";
        oss << "        leg.Draw(); DrawAtlasHeader(\"" << sub_str_q << "\");\n";
        oss << "        c.SaveAs(\"10_col_average_profile_root.pdf\");\n";
        oss << "    }\n";
    }
    if (is_sel(PubDiagramId::DeadSpatialProfiles)) {
        oss << "    // [11] Always-Dead Spatial Profiles (2-Panel)\n";
        oss << "    {\n";
        oss << "        TCanvas c(\"c11\", \"Dead Spatial Profiles\", W, H);\n";
        oss << "        c.Divide(1, 2);\n";
        oss << "        c.cd(1); hDeadCol->SetFillColor(kRed+1); hDeadCol->Draw(\"BAR\");\n";
        oss << "        if (REF_COL >= 0 && REF_COL < N_COLS) {\n";
        oss << "            double yTop = std::max(1.0, hDeadCol->GetMaximum() * 1.05);\n";
        oss << "            auto* rline = new TLine(REF_COL + 0.5, 0.0, REF_COL + 0.5, yTop);\n";
        oss << "            rline->SetLineColor(kAzure+2); rline->SetLineStyle(2); rline->SetLineWidth(2); rline->Draw(\"same\");\n";
        oss << "        }\n";
        oss << "        DrawAtlasHeader(\"" << sub_str_ds << "\");\n";
        oss << "        c.cd(2); hDeadRow->SetFillColor(kAzure+2); hDeadRow->Draw(\"BAR\");\n";
        oss << "        c.SaveAs(\"11_dead_spatial_profiles_root.pdf\");\n";
        oss << "    }\n";
    }

    oss << "    std::cout << \"CERN / ATLAS empirical publication export complete.\" << std::endl;\n";
    oss << "}\n";
    return oss.str();
}

bool diagram_will_skip(PubDiagramId id, const PubExportContext& ctx, std::string* reason = nullptr) {
    if (id == PubDiagramId::DeltaToTvsCharge && ctx.visible_regions.size() < 2) {
        if (reason) *reason = "Skipped DeltaToTvsCharge: requires at least 2 visible regions.";
        return true;
    }
    if (id == PubDiagramId::PixelVsRegionTraces && ctx.pinned_pixels.empty()) {
        if (reason) *reason = "Skipped PixelVsRegionTraces: no pinned pixels selected.";
        return true;
    }
    return false;
}

} // namespace

// ============================================================================
// Public API Implementations
// ============================================================================

std::vector<std::string> preview_publication_filenames(
    const ITKDataset& dataset,
    const PubExportConfig& cfg,
    const PubExportContext& ctx) {

    std::vector<std::string> names;
    if (!dataset.is_loaded()) return names;

    const int n_diag = static_cast<int>(PubDiagramId::COUNT);
    bool any_active = false;
    for (int i = 0; i < n_diag; ++i) {
        if (!cfg.selected[i]) continue;
        const auto id = static_cast<PubDiagramId>(i);
        if (diagram_will_skip(id, ctx)) continue;
        any_active = true;
        const auto& meta = get_pub_diagram_meta(id);
#ifdef _WIN32
        if (cfg.export_png) {
            names.push_back(std::string(meta.file_slug) + ".png");
        }
#endif
        if (cfg.export_svg) {
            names.push_back(std::string(meta.file_slug) + ".svg");
        }
    }
    if (cfg.export_root_macro && any_active) {
        names.push_back("cern_publication_export.C");
    }
    return names;
}

PubExportResult export_publication_diagrams(
    const ITKDataset& dataset,
    const PubExportConfig& cfg,
    const PubExportContext& ctx,
    const std::string& output_dir) {

    const auto t0 = std::chrono::steady_clock::now();
    PubExportResult res{};

    if (!dataset.is_loaded()) {
        res.ok = false;
        res.error_msg = "Dataset is not loaded.";
        return res;
    }
    if (output_dir.empty()) {
        res.ok = false;
        res.error_msg = "Output directory path is empty.";
        return res;
    }
    if (!cfg.export_png && !cfg.export_svg && !cfg.export_root_macro) {
        res.ok = false;
        res.error_msg = "No export output format selected (enable PNG, SVG, or ROOT macro).";
        return res;
    }
    if (!ensure_directory_recursive(output_dir)) {
        res.ok = false;
        res.error_msg = "Failed to create output directory: " + output_dir;
        return res;
    }

    bool want_png = cfg.export_png;
#ifdef _WIN32
    if (want_png && !ensure_gdiplus_started()) {
        res.warnings.push_back("Failed to initialize Windows GDI+; PNG export skipped.");
        want_png = false;
    }
#else
    if (want_png) {
        res.warnings.push_back("Native Win32 GDI+ PNG export is unavailable on this OS; exporting SVG/macro only.");
        want_png = false;
    }
#endif

    const int n_diag = static_cast<int>(PubDiagramId::COUNT);
    const bool render_visuals = want_png || cfg.export_svg;

    // Warm lazy caches on main thread before spawning parallel diagram renderers
    (void)dataset.dead_pixels();
    (void)get_colormap_lut(ctx.colormap);

    std::vector<PubDiagramId> active_diagrams;
    active_diagrams.reserve(static_cast<size_t>(n_diag));
    bool any_non_skipped = false;
    for (int i = 0; i < n_diag; ++i) {
        if (!cfg.selected[i]) continue;
        const auto id = static_cast<PubDiagramId>(i);
        std::string skip_reason;
        if (diagram_will_skip(id, ctx, &skip_reason)) {
            res.warnings.push_back(skip_reason);
            continue;
        }
        any_non_skipped = true;
        if (render_visuals) {
            active_diagrams.push_back(id);
        }
    }

    struct DiagJobOut {
        bool ok = true;
        std::string err;
        std::vector<std::string> paths;
    };
    std::vector<DiagJobOut> job_outs(active_diagrams.size());

    // Render and save independent publication diagrams in parallel across CPU cores
    ThreadPool::instance().parallel_for(0u, active_diagrams.size(), [&](size_t idx) {
        const PubDiagramId id = active_diagrams[idx];
        DiagJobOut& jo = job_outs[idx];

        PubCanvas cv(cfg.width_px, cfg.height_px, want_png, cfg.export_svg);

        switch (id) {
            case PubDiagramId::ChipToTMap:
                render_chip_tot_map(cv, dataset, cfg, ctx);
                break;
            case PubDiagramId::LeastChargeMap:
                render_least_charge_map(cv, dataset, cfg, ctx);
                break;
            case PubDiagramId::AlwaysDeadMap:
                render_always_dead_map(cv, dataset, cfg, ctx);
                break;
            case PubDiagramId::MeanToTvsCharge:
                render_mean_tot_vs_charge(cv, dataset, cfg, ctx);
                break;
            case PubDiagramId::DeltaToTvsCharge: {
                int ia = ctx.diff_reg_a;
                int ib = ctx.diff_reg_b;
                const int n_vis = static_cast<int>(ctx.visible_regions.size());
                if (ia < 0 || ia >= n_vis || ib < 0 || ib >= n_vis || ia == ib) {
                    ia = 0;
                    ib = 1;
                }
                render_delta_tot_vs_charge(cv, dataset, cfg, ctx, ia, ib);
                break;
            }
            case PubDiagramId::RegionToTDist:
                render_region_tot_dist(cv, dataset, cfg, ctx);
                break;
            case PubDiagramId::MultiChargeToTDist:
                render_multicharge_tot_dist(cv, dataset, cfg, ctx);
                break;
            case PubDiagramId::PixelVsRegionTraces:
                render_pixel_vs_region_traces(cv, dataset, cfg, ctx);
                break;
            case PubDiagramId::RowAverageProfile:
                render_row_average_profile(cv, dataset, cfg, ctx);
                break;
            case PubDiagramId::ColAverageProfile:
                render_col_average_profile(cv, dataset, cfg, ctx);
                break;
            case PubDiagramId::DeadSpatialProfiles:
                render_dead_spatial_profiles(cv, dataset, cfg, ctx);
                break;
            default:
                break;
        }

        const auto& meta = get_pub_diagram_meta(id);
        std::string io_err;
        if (want_png) {
            const std::string png_path = path_join_clean(output_dir, std::string(meta.file_slug) + ".png");
            if (cv.save_png(png_path, io_err)) {
                jo.paths.push_back(png_path);
            } else {
                jo.ok = false;
                jo.err = io_err;
                return;
            }
        }
        if (cfg.export_svg) {
            const std::string svg_path = path_join_clean(output_dir, std::string(meta.file_slug) + ".svg");
            if (cv.save_svg(svg_path, io_err)) {
                jo.paths.push_back(svg_path);
            } else {
                jo.ok = false;
                jo.err = io_err;
                return;
            }
        }
    }, 1u);

    for (const auto& jo : job_outs) {
        if (!jo.ok) {
            res.error_msg = jo.err;
            res.ok = false;
            return res;
        }
        for (const auto& p : jo.paths) {
            res.written_paths.push_back(p);
            ++res.files_written;
        }
    }

    if (cfg.export_root_macro && any_non_skipped) {
        const std::string macro_src = generate_publication_root_macro(dataset, cfg, ctx);
        const std::string macro_path = path_join_clean(output_dir, "cern_publication_export.C");
#ifdef _WIN32
        std::ofstream ofs(std::filesystem::path(utf8_to_wide_path(macro_path)), std::ios::binary | std::ios::trunc);
#else
        std::ofstream ofs(macro_path.c_str(), std::ios::binary | std::ios::trunc);
#endif
        if (!ofs) {
            res.ok = false;
            res.error_msg = "Failed to open CERN ROOT publication macro for writing: " + macro_path;
            return res;
        }
        ofs << macro_src;
        if (!ofs.good()) {
            res.ok = false;
            res.error_msg = "I/O error writing CERN ROOT publication macro: " + macro_path;
            return res;
        }
        res.written_paths.push_back(macro_path);
        ++res.files_written;
    }

    const auto t1 = std::chrono::steady_clock::now();
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    res.ok = true;
    return res;
}

} // namespace itk
