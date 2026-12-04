#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <direct.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

#include "itk_core.hpp"
#include "itk_native_root.hpp"
#include "itk_thread_pool.hpp"
#include "itk_bin_format.h"

#ifdef USE_CERN_ROOT
#include <TFile.h>
#include <TROOT.h>
#include <TTree.h>
#include <TTreeReader.h>
#include <TTreeReaderValue.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace itk {

namespace {

// Precomputed exact histogram bin edges matching np.linspace(0.0, 16.0, 161)
struct HistEdgeTable {
    double edges[HIST_BINS + 1];
    HistEdgeTable() {
        for (int i = 0; i <= HIST_BINS; ++i) {
            edges[i] = (static_cast<double>(i) * (HIST_MAX - HIST_MIN)) /
                       static_cast<double>(HIST_BINS) + HIST_MIN;
        }
    }
};

static const HistEdgeTable kHistEdgeTable{};

std::string to_lower_ascii(const std::string& s) {
    std::string out = s;
    for (size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
    }
    return out;
}

bool ends_with_ci(const std::string& s, const std::string& suffix) {
    if (s.size() < suffix.size()) return false;
    return to_lower_ascii(s.substr(s.size() - suffix.size())) == to_lower_ascii(suffix);
}

std::string path_basename(const std::string& p) {
    size_t pos = p.find_last_of("/\\");
    return (pos == std::string::npos) ? p : p.substr(pos + 1);
}

std::string path_dirname(const std::string& p) {
    std::string trimmed = p;
    while (trimmed.size() > 1 && (trimmed.back() == '/' || trimmed.back() == '\\')) {
        // Keep Windows drive root like "C:\"
        if (trimmed.size() == 3 && trimmed[1] == ':') break;
        trimmed.pop_back();
    }
    size_t pos = trimmed.find_last_of("/\\");
    if (pos == std::string::npos) return ".";
    if (pos == 0) return trimmed.substr(0, 1);
    if (pos == 2 && trimmed[1] == ':') return trimmed.substr(0, 3);
    return trimmed.substr(0, pos);
}

std::string path_stem(const std::string& p) {
    std::string base = path_basename(p);
    size_t dot = base.find_last_of('.');
    return (dot == std::string::npos) ? base : base.substr(0, dot);
}

std::string path_join(const std::string& a, const std::string& b) {
    if (a.empty() || a == ".") return b;
    char last = a.back();
#ifdef _WIN32
    const char sep = '\\';
#else
    const char sep = '/';
#endif
    if (last == '/' || last == '\\') return a + b;
    return a + sep + b;
}

bool file_exists(const std::string& p) {
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(p.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
#else
    struct stat st{};
    return (::stat(p.c_str(), &st) == 0) && S_ISREG(st.st_mode);
#endif
}

bool dir_exists(const std::string& p) {
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(p.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
#else
    struct stat st{};
    return (::stat(p.c_str(), &st) == 0) && S_ISDIR(st.st_mode);
#endif
}

bool ensure_directory(const std::string& p) {
    if (dir_exists(p)) return true;
#ifdef _WIN32
    if (CreateDirectoryA(p.c_str(), nullptr) != 0) return true;
    DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) return dir_exists(p);
    // Try creating parent first
    std::string parent = path_dirname(p);
    if (!parent.empty() && parent != p && ensure_directory(parent)) {
        return (CreateDirectoryA(p.c_str(), nullptr) != 0) || dir_exists(p);
    }
    return false;
#else
    if (::mkdir(p.c_str(), 0755) == 0) return true;
    std::string parent = path_dirname(p);
    if (!parent.empty() && parent != p && ensure_directory(parent)) {
        return (::mkdir(p.c_str(), 0755) == 0) || dir_exists(p);
    }
    return false;
#endif
}

bool is_dir_writable(const std::string& dir) {
    if (!ensure_directory(dir)) return false;
#ifdef _WIN32
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    const std::string probe = path_join(dir, ".fireview_write_test_" + std::to_string(pid) + ".tmp");
    {
        std::ofstream ofs(probe.c_str(), std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs.put('1');
        if (!ofs.good()) {
            ofs.close();
            std::remove(probe.c_str());
            return false;
        }
    }
    std::remove(probe.c_str());
    return true;
}

std::string resolve_writable_cache_dir(const std::string& app_dir) {
    std::vector<std::string> candidates;
    candidates.push_back(path_join(app_dir, ".itk_cache"));
#ifdef _WIN32
    char env_buf[4096];
    DWORD len = GetEnvironmentVariableA("LOCALAPPDATA", env_buf, static_cast<DWORD>(sizeof(env_buf)));
    if (len > 0 && len < sizeof(env_buf)) {
        candidates.push_back(path_join(path_join(std::string(env_buf, len), "Fireview"), "cache"));
    }
    len = GetTempPathA(static_cast<DWORD>(sizeof(env_buf)), env_buf);
    if (len > 0 && len < sizeof(env_buf)) {
        candidates.push_back(path_join(std::string(env_buf, len), "Fireview_cache"));
    }
#else
    if (const char* xdg = std::getenv("XDG_CACHE_HOME")) {
        if (*xdg) candidates.push_back(path_join(xdg, "fireview"));
    }
    if (const char* home = std::getenv("HOME")) {
        if (*home) candidates.push_back(path_join(path_join(home, ".cache"), "fireview"));
    }
    candidates.push_back("/tmp/fireview_cache");
#endif
    for (const auto& c : candidates) {
        if (is_dir_writable(c)) return c;
    }
    return {};
}

uint32_t fnv1a_path_hash32(const std::string& path) {
#ifdef _WIN32
    const std::string norm = to_lower_ascii(path);
#else
    const std::string& norm = path;
#endif
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : norm) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return static_cast<uint32_t>((h >> 32) ^ (h & 0xFFFFFFFFULL));
}

bool stat_file_meta(const std::string& p, uint64_t& out_size, int64_t& out_mtime_sec) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExA(p.c_str(), GetFileExInfoStandard, &fad)) return false;
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
    out_size = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
               static_cast<uint64_t>(fad.nFileSizeLow);
    const uint64_t ft = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                        static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
    const uint64_t kEpochDiff = 116444736000000000ULL;
    out_mtime_sec = (ft >= kEpochDiff) ? static_cast<int64_t>((ft - kEpochDiff) / 10000000ULL) : 0;
    return true;
#else
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) return false;
    out_size = static_cast<uint64_t>(st.st_size);
    out_mtime_sec = static_cast<int64_t>(st.st_mtime);
    return true;
#endif
}

std::string get_cwd_str() {
#ifdef _WIN32
    char buf[4096];
    DWORD n = GetCurrentDirectoryA(static_cast<DWORD>(sizeof(buf)), buf);
    if (n > 0 && n < sizeof(buf)) return std::string(buf, n);
    return ".";
#else
    char buf[4096];
    if (::getcwd(buf, sizeof(buf)) != nullptr) return std::string(buf);
    return ".";
#endif
}

std::string get_exe_dir() {
#ifdef _WIN32
    char buf[4096];
    DWORD n = GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof(buf)));
    if (n > 0 && n < sizeof(buf)) {
        return path_dirname(std::string(buf, n));
    }
    return get_cwd_str();
#elif defined(__APPLE__)
    char buf[4096];
    uint32_t sz = static_cast<uint32_t>(sizeof(buf));
    if (_NSGetExecutablePath(buf, &sz) == 0) {
        return path_dirname(std::string(buf));
    }
    return get_cwd_str();
#else
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return path_dirname(std::string(buf));
    }
    return get_cwd_str();
#endif
}

bool is_app_root(const std::string& dir) {
    return dir_exists(path_join(dir, "engine")) || dir_exists(path_join(dir, "src"));
}

std::string detect_app_dir() {
    std::string exe_dir = get_exe_dir();
    if (is_app_root(exe_dir)) return exe_dir;

    std::string p1 = path_dirname(exe_dir);
    if (p1 != exe_dir && is_app_root(p1)) return p1;

    std::string p2 = path_dirname(p1);
    if (p2 != p1 && is_app_root(p2)) return p2;

    std::string cwd = get_cwd_str();
    if (is_app_root(cwd)) return cwd;

    std::string cwd_p1 = path_dirname(cwd);
    if (cwd_p1 != cwd && is_app_root(cwd_p1)) return cwd_p1;

    // Fallback: if exe_dir is named build/Release/Debug, step up once
    std::string base = to_lower_ascii(path_basename(exe_dir));
    if (base == "build" || base == "release" || base == "debug") {
        if (p1 != exe_dir) return p1;
    }
    return exe_dir;
}

std::string canonical_path_str(const std::string& p) {
#ifdef _WIN32
    char buf[4096];
    DWORD n = GetFullPathNameA(p.c_str(), static_cast<DWORD>(sizeof(buf)), buf, nullptr);
    if (n > 0 && n < sizeof(buf)) return std::string(buf, n);
    return p;
#else
    char buf[4096];
    if (::realpath(p.c_str(), buf) != nullptr) return std::string(buf);
    return p;
#endif
}

#ifdef _WIN32
std::string quote_win_arg(const std::string& arg) {
    bool needs_quotes = arg.empty() || arg.find_first_of(" \t\n\v\"") != std::string::npos;
    if (!needs_quotes) return arg;
    std::string out = "\"";
    size_t backslashes = 0;
    for (size_t i = 0; i < arg.size(); ++i) {
        char c = arg[i];
        if (c == '\\') {
            ++backslashes;
        } else if (c == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out.append(backslashes, '\\');
                backslashes = 0;
            }
            out.push_back(c);
        }
    }
    if (backslashes > 0) {
        out.append(backslashes * 2, '\\');
    }
    out.push_back('"');
    return out;
}

bool find_executable_in_path(const std::string& name, std::string& resolved) {
    if (name.find('\\') != std::string::npos || name.find('/') != std::string::npos) {
        if (file_exists(name)) {
            resolved = name;
            return true;
        }
        return false;
    }
    char buf[4096];
    DWORD n = SearchPathA(nullptr, name.c_str(), ".exe", static_cast<DWORD>(sizeof(buf)), buf, nullptr);
    if (n > 0 && n < sizeof(buf)) {
        resolved.assign(buf, n);
        return true;
    }
    return false;
}

bool run_subprocess(const std::string& exe, const std::vector<std::string>& args,
                    int& exit_code, std::string& captured_output) {
    exit_code = -1;
    captured_output.clear();

    std::string cmdline = quote_win_arg(exe);
    for (size_t i = 0; i < args.size(); ++i) {
        cmdline.push_back(' ');
        cmdline += quote_win_arg(args[i]);
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hRead = nullptr;
    HANDLE hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
        return false;
    }
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;
    si.hStdInput = nullptr;

    PROCESS_INFORMATION pi{};
    std::vector<char> mutable_cmd(cmdline.begin(), cmdline.end());
    mutable_cmd.push_back('\0');

    BOOL ok = CreateProcessA(
        nullptr,
        mutable_cmd.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);

    CloseHandle(hWrite);

    if (!ok) {
        CloseHandle(hRead);
        return false;
    }

    char buf[1024];
    DWORD bytes_read = 0;
    while (ReadFile(hRead, buf, sizeof(buf), &bytes_read, nullptr) && bytes_read > 0) {
        if (captured_output.size() < 16384) {
            captured_output.append(buf, bytes_read);
        }
    }
    CloseHandle(hRead);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    exit_code = static_cast<int>(code);
    return true;
}
#else
bool find_executable_in_path(const std::string& name, std::string& resolved) {
    if (name.find('/') != std::string::npos) {
        if (::access(name.c_str(), X_OK) == 0) {
            resolved = name;
            return true;
        }
        return false;
    }
    const char* path_env = std::getenv("PATH");
    if (!path_env) return false;
    std::stringstream ss(path_env);
    std::string dir;
    while (std::getline(ss, dir, ':')) {
        if (dir.empty()) continue;
        std::string cand = path_join(dir, name);
        if (::access(cand.c_str(), X_OK) == 0 && file_exists(cand)) {
            resolved = cand;
            return true;
        }
    }
    return false;
}

bool run_subprocess(const std::string& exe, const std::vector<std::string>& args,
                    int& exit_code, std::string& captured_output) {
    exit_code = -1;
    captured_output.clear();

    int pipefd[2];
    if (::pipe(pipefd) != 0) return false;

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[1]);

        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        argv.push_back(const_cast<char*>(exe.c_str()));
        for (size_t i = 0; i < args.size(); ++i) {
            argv.push_back(const_cast<char*>(args[i].c_str()));
        }
        argv.push_back(nullptr);
        ::execvp(exe.c_str(), argv.data());
        _exit(127);
    }

    ::close(pipefd[1]);
    char buf[1024];
    ssize_t n = 0;
    while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) {
        if (captured_output.size() < 16384) {
            captured_output.append(buf, static_cast<size_t>(n));
        }
    }
    ::close(pipefd[0]);

    int status = 0;
    if (::waitpid(pid, &status, 0) < 0) return false;
    if (WIFEXITED(status)) {
        exit_code = WEXITSTATUS(status);
    } else {
        exit_code = -1;
    }
    return true;
}
#endif

std::string escape_for_root_macro_arg(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '\\') {
            out.push_back('/');
        } else if (c == '"') {
            out += "\\\"";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::string csv_escape(const std::string& s) {
    if (s.find_first_of(",\"\r\n") == std::string::npos) return s;
    std::string out = "\"";
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '"') out += "\"\"";
        else out.push_back(s[i]);
    }
    out.push_back('"');
    return out;
}

std::string fmt_opt_double(bool has_val, double v, int prec = 6) {
    if (!has_val || !std::isfinite(v)) return "";
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    return oss.str();
}

#ifdef USE_CERN_ROOT
static const double kRootChargeTol = 1e-3;

inline int64_t quantize_charge_root(double q) {
    return static_cast<int64_t>(std::llround(q * 1000.0));
}

int find_charge_index_root(const std::vector<double>& unique_charges, double q) {
    auto it = std::lower_bound(unique_charges.begin(), unique_charges.end(), q - kRootChargeTol);
    if (it != unique_charges.end() && std::fabs(*it - q) <= kRootChargeTol) {
        return static_cast<int>(it - unique_charges.begin());
    }
    if (it != unique_charges.begin()) {
        --it;
        if (std::fabs(*it - q) <= kRootChargeTol) {
            return static_cast<int>(it - unique_charges.begin());
        }
    }
    return -1;
}

bool extract_root_in_process(const std::string& root_path, const std::string& out_path,
                             std::string& err_msg) {
    ROOT::EnableImplicitMT();

    std::unique_ptr<TFile> file(TFile::Open(root_path.c_str(), "READ"));
    if (!file || file->IsZombie()) {
        err_msg = "Failed to open ROOT file via TFile::Open: " + root_path;
        return false;
    }

    TTree* tree = dynamic_cast<TTree*>(file->Get("CalibrationTree"));
    if (!tree) {
        err_msg = "TTree 'CalibrationTree' not found in " + root_path;
        return false;
    }

    const bool has_pix_id = (tree->GetBranch("pixID") != nullptr);
    const uint32_t n_cols = ITK_DEFAULT_COLS;
    const uint32_t n_rows = ITK_DEFAULT_ROWS;
    const uint64_t total_pixels = itk_total_pixels(n_cols, n_rows);

    std::map<int64_t, double> quantized_charges;
    size_t min_vec_len = (std::numeric_limits<size_t>::max)();
    size_t max_vec_len = 0;

    {
        TTreeReader reader(tree);
        TTreeReaderValue<std::vector<double>> charges_val(reader, "charges");
        while (reader.Next()) {
            const auto& cvec = *charges_val;
            const size_t len = cvec.size();
            if (len > 0) {
                if (len < min_vec_len) min_vec_len = len;
                if (len > max_vec_len) max_vec_len = len;
            }
            for (size_t i = 0; i < len; ++i) {
                const double q = cvec[i];
                if (!std::isfinite(q)) continue;
                const int64_t key = quantize_charge_root(q);
                if (quantized_charges.find(key) == quantized_charges.end()) {
                    quantized_charges[key] = q;
                }
            }
        }
    }

    if (quantized_charges.empty()) {
        err_msg = "No valid charge entries found in CalibrationTree of " + root_path;
        return false;
    }

    std::vector<double> unique_charges;
    unique_charges.reserve(quantized_charges.size());
    for (const auto& kv : quantized_charges) {
        if (unique_charges.empty() || std::fabs(kv.second - unique_charges.back()) > kRootChargeTol) {
            unique_charges.push_back(kv.second);
        }
    }

    const uint32_t n_charges = static_cast<uint32_t>(unique_charges.size());
    if (min_vec_len == (std::numeric_limits<size_t>::max)()) {
        min_vec_len = n_charges;
    }
    const uint32_t flags =
        (min_vec_len != n_charges || max_vec_len != n_charges) ? ITK_FLAG_PLATEAU_COMPRESSED : 0u;

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const size_t cube_elems = static_cast<size_t>(n_charges) * static_cast<size_t>(total_pixels);

    std::vector<float> tot_zoh(cube_elems, 0.0f);
    std::vector<float> tot_raw(cube_elems, qnan);
    std::vector<float> least_charge(static_cast<size_t>(total_pixels), qnan);
    std::vector<uint8_t> dead_mask(static_cast<size_t>(total_pixels), 1u);

    {
        TTreeReader reader(tree);
        TTreeReaderValue<std::vector<double>> charges_val(reader, "charges");
        TTreeReaderValue<std::vector<double>> tots_val(reader, "tots");
        std::unique_ptr<TTreeReaderValue<Int_t>> pix_id_val;
        if (has_pix_id) {
            pix_id_val.reset(new TTreeReaderValue<Int_t>(reader, "pixID"));
        }

        std::vector<std::pair<double, double>> sorted_pairs;
        std::vector<double> q_sorted;
        std::vector<double> t_sorted;
        uint64_t entry_idx = 0;

        while (reader.Next()) {
            const int64_t pid = has_pix_id ? static_cast<int64_t>(**pix_id_val)
                                           : static_cast<int64_t>(entry_idx);
            ++entry_idx;
            if (pid < 0 || static_cast<uint64_t>(pid) >= total_pixels) continue;
            const size_t pix = static_cast<size_t>(pid);

            const auto& cvec = *charges_val;
            const auto& tvec = *tots_val;
            const size_t len = (std::min)(cvec.size(), tvec.size());
            if (len == 0) continue;

            bool is_sorted = true;
            for (size_t i = 1; i < len; ++i) {
                if (cvec[i] < cvec[i - 1]) {
                    is_sorted = false;
                    break;
                }
            }

            const double* q_ptr = cvec.data();
            const double* t_ptr = tvec.data();
            if (!is_sorted) {
                sorted_pairs.resize(len);
                for (size_t i = 0; i < len; ++i) sorted_pairs[i] = std::make_pair(cvec[i], tvec[i]);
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

            for (size_t i = 0; i < len; ++i) {
                const double q = q_ptr[i];
                const double t = t_ptr[i];
                const int k = find_charge_index_root(unique_charges, q);
                if (k >= 0 && std::isfinite(t)) {
                    tot_raw[static_cast<size_t>(k) * static_cast<size_t>(total_pixels) + pix] =
                        static_cast<float>(t);
                }
            }

            bool has_positive = false;
            float first_pos_charge = qnan;
            for (uint32_t k = 0; k < n_charges; ++k) {
                const float tv = tot_raw[static_cast<size_t>(k) * static_cast<size_t>(total_pixels) + pix];
                if (std::isfinite(tv) && tv > 0.0f) {
                    has_positive = true;
                    first_pos_charge = static_cast<float>(unique_charges[k]);
                    break;
                }
            }

            if (!has_positive) {
                dead_mask[pix] = 1u;
                least_charge[pix] = qnan;
                continue;
            }

            dead_mask[pix] = 0u;
            least_charge[pix] = first_pos_charge;

            // Derive ZOH directly from final deduplicated tot_raw slice (bit-identical to built-in reader)
            float last_tot = 0.0f;
            for (uint32_t k = 0; k < n_charges; ++k) {
                const float rv = tot_raw[static_cast<size_t>(k) * static_cast<size_t>(total_pixels) + pix];
                if (std::isfinite(rv) && rv >= 0.0f) {
                    last_tot = rv;
                }
                tot_zoh[static_cast<size_t>(k) * static_cast<size_t>(total_pixels) + pix] = last_tot;
            }
        }
    }

    uint32_t total_dead = 0u;
    for (size_t i = 0; i < static_cast<size_t>(total_pixels); ++i) {
        total_dead += dead_mask[i];
    }

    ITKBinHeader hdr{};
    std::memcpy(hdr.magic, ITK_BIN_MAGIC, 8);
    hdr.n_cols = n_cols;
    hdr.n_rows = n_rows;
    hdr.n_charges = n_charges;
    hdr.flags = flags;
    hdr.total_dead_pixels = total_dead;
    hdr.reserved = 0u;

    const std::string tmp_path = out_path + ".tmp";
    std::ofstream ofs(tmp_path.c_str(), std::ios::binary | std::ios::trunc);
    if (!ofs) {
        err_msg = "Failed to open temporary cache file for writing: " + tmp_path;
        return false;
    }
    ofs.write(reinterpret_cast<const char*>(&hdr), static_cast<std::streamsize>(sizeof(hdr)));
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
    if (!ofs.good()) {
        ofs.close();
        std::remove(tmp_path.c_str());
        err_msg = "I/O write failure while writing cache: " + tmp_path;
        return false;
    }
    ofs.close();

#ifdef _WIN32
    if (MoveFileExA(tmp_path.c_str(), out_path.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        std::remove(tmp_path.c_str());
        err_msg = "Failed to finalize cache file rename: " + out_path;
        return false;
    }
#else
    if (std::rename(tmp_path.c_str(), out_path.c_str()) != 0) {
        std::remove(tmp_path.c_str());
        err_msg = "Failed to finalize cache file rename: " + out_path;
        return false;
    }
#endif
    return true;
}
#endif

// Core empirical statistics computation for one (charge_idx, region) slice.
// Reuses caller-owned `scratch` buffer for zero repeated heap allocations.
void compute_slice_stats(
    const float* slice,
    int n_rows,
    int c0, int c1,
    int r0, int r1,
    int charge_idx,
    double charge,
    bool include_zero,
    std::vector<float>& scratch,
    ChargeStatPoint& out_summary,
    DetailedChargeStats* out_detailed,
    bool need_median = true) {

    const int n_c = c1 - c0 + 1;
    const int n_r = r1 - r0 + 1;
    const int n_pixels = n_c * n_r;

    out_summary = ChargeStatPoint{};
    out_summary.charge_idx = charge_idx;
    out_summary.charge = charge;

    if (need_median) scratch.clear();
    if (!slice || n_pixels <= 0) {
        if (out_detailed) {
            out_detailed->summary = out_summary;
            out_detailed->hist_counts.assign(HIST_BINS, 0);
            out_detailed->hist_density.assign(HIST_BINS, 0.0);
            out_detailed->row_means.assign(static_cast<size_t>(n_r > 0 ? n_r : 0),
                                           std::numeric_limits<double>::quiet_NaN());
            out_detailed->col_means.assign(static_cast<size_t>(n_c > 0 ? n_c : 0),
                                           std::numeric_limits<double>::quiet_NaN());
        }
        return;
    }

    const double qnan = std::numeric_limits<double>::quiet_NaN();
    std::vector<double> row_sum;
    std::vector<int> row_cnt;
    int hist_total = 0;

    if (out_detailed) {
        out_detailed->hist_counts.assign(HIST_BINS, 0);
        out_detailed->hist_density.assign(HIST_BINS, 0.0);
        out_detailed->row_means.assign(static_cast<size_t>(n_r), qnan);
        out_detailed->col_means.assign(static_cast<size_t>(n_c), qnan);
        row_sum.assign(static_cast<size_t>(n_r), 0.0);
        row_cnt.assign(static_cast<size_t>(n_r), 0);
    }

    int active_count = 0;
    int zero_count = 0;
    int negative_count = 0;
    int missing_count = 0;
    int hist_underflow = 0;
    int hist_overflow = 0;
    size_t valid_count = 0;
    double shift_ref = 0.0;
    double s1 = 0.0;
    double s2 = 0.0;
    float min_v = (std::numeric_limits<float>::infinity)();
    float max_v = -(std::numeric_limits<float>::infinity)();

    int* hist_ptr = out_detailed ? out_detailed->hist_counts.data() : nullptr;
    double* row_sum_ptr = out_detailed ? row_sum.data() : nullptr;
    int* row_cnt_ptr = out_detailed ? row_cnt.data() : nullptr;

    for (int c = c0; c <= c1; ++c) {
        const float* col_ptr = slice + static_cast<size_t>(c) * static_cast<size_t>(n_rows);
        double col_sum = 0.0;
        int col_cnt = 0;

        for (int r = r0; r <= r1; ++r) {
            const float v = col_ptr[r];
            if (!std::isfinite(v)) {
                ++missing_count;
                continue;
            }
            const bool is_pos = (v > 0.0f);
            if (is_pos) {
                ++active_count;
            } else if (v == 0.0f) {
                ++zero_count;
            } else {
                ++negative_count;
            }

            if ((include_zero && v >= 0.0f) || is_pos) {
                if (need_median) scratch.push_back(v);
                const double dv = static_cast<double>(v);
                if (valid_count == 0u) {
                    shift_ref = dv;
                }
                const double d = dv - shift_ref;
                s1 += d;
                s2 += d * d;
                ++valid_count;

                if (v < min_v) min_v = v;
                if (v > max_v) max_v = v;

                if (out_detailed) {
                    col_sum += dv;
                    ++col_cnt;
                    const size_t ri = static_cast<size_t>(r - r0);
                    row_sum_ptr[ri] += dv;
                    ++row_cnt_ptr[ri];

                    if (dv < HIST_MIN) {
                        ++hist_underflow;
                    } else if (dv > HIST_MAX) {
                        ++hist_overflow;
                    } else {
                        int b = static_cast<int>(dv * 10.0);
                        if (b < 0) b = 0;
                        if (b >= HIST_BINS) b = HIST_BINS - 1;
                        while (b > 0 && dv < kHistEdgeTable.edges[b]) --b;
                        while (b < HIST_BINS - 1 && dv >= kHistEdgeTable.edges[b + 1]) ++b;
                        ++hist_ptr[b];
                        ++hist_total;
                    }
                }
            }
        }

        if (out_detailed) {
            out_detailed->col_means[static_cast<size_t>(c - c0)] =
                (col_cnt > 0) ? (col_sum / static_cast<double>(col_cnt)) : qnan;
        }
    }

    out_summary.valid_count = static_cast<int>(valid_count);
    out_summary.active_count = active_count;
    out_summary.zero_count = zero_count;
    out_summary.negative_count = negative_count;
    out_summary.missing_count = missing_count;
    out_summary.hit_eff_pct = (n_pixels > 0)
        ? (100.0 * static_cast<double>(active_count) / static_cast<double>(n_pixels))
        : 0.0;
    const int present_count = active_count + zero_count + negative_count;
    out_summary.present_active_pct = (present_count > 0)
        ? (100.0 * static_cast<double>(active_count) / static_cast<double>(present_count))
        : 0.0;

    if (valid_count > 0u) {
        const double dn = static_cast<double>(valid_count);
        const double mean_offset = s1 / dn;
        const double mean = shift_ref + mean_offset;
        const double var = (valid_count > 1u)
            ? (std::max)(0.0, (s2 - s1 * mean_offset) / static_cast<double>(valid_count - 1u))
            : 0.0;
        out_summary.has_value = true;
        out_summary.mean = mean;
        out_summary.std_dev = std::sqrt(var);
        out_summary.min_val = static_cast<double>(min_v);
        out_summary.max_val = static_cast<double>(max_v);

        if (need_median) {
            const size_t mid = valid_count / 2u;
            std::nth_element(scratch.begin(), scratch.begin() + static_cast<std::ptrdiff_t>(mid), scratch.end());
            const double upper = static_cast<double>(scratch[mid]);
            if ((valid_count & 1u) == 1u) {
                out_summary.median = upper;
            } else {
                const float lower = *std::max_element(
                    scratch.begin(), scratch.begin() + static_cast<std::ptrdiff_t>(mid));
                out_summary.median = 0.5 * (static_cast<double>(lower) + upper);
            }
        } else {
            out_summary.median = qnan;
        }
    }

    if (out_detailed) {
        out_detailed->summary = out_summary;
        out_detailed->hist_underflow = hist_underflow;
        out_detailed->hist_overflow = hist_overflow;
        out_detailed->hist_in_range = hist_total;
        for (int ri = 0; ri < n_r; ++ri) {
            const size_t idx = static_cast<size_t>(ri);
            out_detailed->row_means[idx] =
                (row_cnt[idx] > 0) ? (row_sum[idx] / static_cast<double>(row_cnt[idx])) : qnan;
        }
        if (hist_total > 0) {
            const double denom = static_cast<double>(hist_total) * HIST_WIDTH;
            for (int b = 0; b < HIST_BINS; ++b) {
                const size_t bi = static_cast<size_t>(b);
                out_detailed->hist_density[bi] =
                    static_cast<double>(out_detailed->hist_counts[bi]) / denom;
            }
        }
    }
}

RegionDef clamp_region(const RegionDef& reg, int n_cols, int n_rows) {
    RegionDef out = reg;
    int c0 = (std::max)(0, (std::min)(n_cols - 1, reg.col_min));
    int c1 = (std::max)(0, (std::min)(n_cols - 1, reg.col_max));
    if (c0 > c1) std::swap(c0, c1);
    int r0 = (std::max)(0, (std::min)(n_rows - 1, reg.row_min));
    int r1 = (std::max)(0, (std::min)(n_rows - 1, reg.row_max));
    if (r0 > r1) std::swap(r0, r1);
    out.col_min = c0;
    out.col_max = c1;
    out.row_min = r0;
    out.row_max = r1;
    return out;
}

PixelVsTarget make_pixel_vs_target(
    const std::string& target_name,
    const ChargeStatPoint& stat,
    bool has_tot,
    double pix_tot) {
    PixelVsTarget out{};
    out.target_name = target_name;
    out.has_target = stat.has_value;
    if (stat.has_value) {
        out.target_mean = stat.mean;
        out.target_std = stat.std_dev;
    }
    if (has_tot && stat.has_value) {
        out.has_delta = true;
        out.delta = pix_tot - stat.mean;
        if (stat.std_dev > 0.0) {
            out.has_zscore = true;
            out.zscore = (pix_tot - stat.mean) / stat.std_dev;
        }
    }
    return out;
}

void scan_dir_for_ext(const std::string& dir, const std::string& ext_lower,
                      std::vector<std::string>& out_paths,
                      std::set<std::string>& seen_keys) {
    if (dir.empty() || !dir_exists(dir)) return;

#ifdef _WIN32
    std::string pattern = path_join(dir, "*");
    WIN32_FIND_DATAA fd{};
    HANDLE hFind = FindFirstFileA(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        std::string name(fd.cFileName);
        if (ends_with_ci(name, ext_lower)) {
            std::string full = canonical_path_str(path_join(dir, name));
            std::string key = to_lower_ascii(full);
            if (seen_keys.insert(key).second) {
                out_paths.push_back(full);
            }
        }
    } while (FindNextFileA(hFind, &fd) != 0);
    FindClose(hFind);
#else
    DIR* d = ::opendir(dir.c_str());
    if (!d) return;
    struct dirent* ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        std::string name(ent->d_name);
        if (name == "." || name == "..") continue;
        if (ends_with_ci(name, ext_lower)) {
            std::string joined = path_join(dir, name);
            if (!file_exists(joined)) continue;
            std::string full = canonical_path_str(joined);
            if (seen_keys.insert(full).second) {
                out_paths.push_back(full);
            }
        }
    }
    ::closedir(d);
#endif
}

} // namespace

// ============================================================================
// ITKDataset Lifecycle & Loading
// ============================================================================

ITKDataset::ITKDataset() = default;

ITKDataset::~ITKDataset() {
    close();
}

void ITKDataset::close() {
#ifdef _WIN32
    if (mmap_base_) {
        UnmapViewOfFile(mmap_base_);
        mmap_base_ = nullptr;
    }
    if (win_map_handle_) {
        CloseHandle(static_cast<HANDLE>(win_map_handle_));
        win_map_handle_ = nullptr;
    }
    if (win_file_handle_) {
        CloseHandle(static_cast<HANDLE>(win_file_handle_));
        win_file_handle_ = nullptr;
    }
#else
    if (mmap_base_) {
        ::munmap(mmap_base_, mmap_size_);
        mmap_base_ = nullptr;
    }
    if (posix_fd_ >= 0) {
        ::close(posix_fd_);
        posix_fd_ = -1;
    }
#endif
    mmap_size_ = 0;
    loaded_ = false;
    charges_ptr_ = nullptr;
    tot_zoh_ = nullptr;
    tot_raw_ = nullptr;
    least_charge_ = nullptr;
    dead_mask_ = nullptr;
    {
        std::lock_guard<std::mutex> lk(dead_list_mtx_);
        dead_list_ready_ = false;
        dead_list_.clear();
    }
    info_ = DatasetInfo{};
}

bool ITKDataset::validate_itkbin_file(const std::string& bin_path, DatasetInfo* out_info) {
    uint64_t fsize = 0;
    int64_t mtime = 0;
    if (!stat_file_meta(bin_path, fsize, mtime)) return false;
    if (fsize < ITK_HEADER_SIZE) return false;

    std::ifstream ifs(bin_path.c_str(), std::ios::binary);
    if (!ifs) return false;
    ITKBinHeader hdr{};
    ifs.read(reinterpret_cast<char*>(&hdr), static_cast<std::streamsize>(sizeof(hdr)));
    if (!ifs.good()) return false;

    if (!itk_validate_header(&hdr, fsize)) return false;

    if (out_info) {
        out_info->n_cols = static_cast<int>(hdr.n_cols);
        out_info->n_rows = static_cast<int>(hdr.n_rows);
        out_info->total_pixels = static_cast<int>(itk_total_pixels(hdr.n_cols, hdr.n_rows));
        out_info->n_charges = static_cast<int>(hdr.n_charges);
        out_info->is_plateau_compressed = ((hdr.flags & ITK_FLAG_PLATEAU_COMPRESSED) != 0u);
        out_info->total_dead_pixels = static_cast<int>(hdr.total_dead_pixels);
    }
    return true;
}

bool ITKDataset::mmap_itkbin(const std::string& bin_path, std::string& err_msg) {
    close();

#ifdef _WIN32
    HANDLE hFile = CreateFileA(
        bin_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        err_msg = "Failed to open .itkbin file for mmap: " + bin_path;
        return false;
    }

    LARGE_INTEGER li{};
    if (!GetFileSizeEx(hFile, &li) || li.QuadPart < static_cast<LONGLONG>(ITK_HEADER_SIZE)) {
        CloseHandle(hFile);
        err_msg = "Invalid or truncated .itkbin file: " + bin_path;
        return false;
    }
    const uint64_t fsize = static_cast<uint64_t>(li.QuadPart);

    HANDLE hMap = CreateFileMappingA(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!hMap) {
        CloseHandle(hFile);
        err_msg = "CreateFileMappingA failed for: " + bin_path;
        return false;
    }

    void* view = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        CloseHandle(hMap);
        CloseHandle(hFile);
        err_msg = "MapViewOfFile failed for: " + bin_path;
        return false;
    }

    const ITKBinHeader* hdr = reinterpret_cast<const ITKBinHeader*>(view);
    if (!itk_validate_header(hdr, fsize)) {
        UnmapViewOfFile(view);
        CloseHandle(hMap);
        CloseHandle(hFile);
        err_msg = "Corrupt or incompatible .itkbin header: " + bin_path;
        return false;
    }

    win_file_handle_ = hFile;
    win_map_handle_ = hMap;
    mmap_base_ = view;
    mmap_size_ = static_cast<size_t>(fsize);
#else
    int fd = ::open(bin_path.c_str(), O_RDONLY);
    if (fd < 0) {
        err_msg = "Failed to open .itkbin file for mmap: " + bin_path;
        return false;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(ITK_HEADER_SIZE)) {
        ::close(fd);
        err_msg = "Invalid or truncated .itkbin file: " + bin_path;
        return false;
    }
    const uint64_t fsize = static_cast<uint64_t>(st.st_size);

    void* view = ::mmap(nullptr, static_cast<size_t>(fsize), PROT_READ, MAP_PRIVATE, fd, 0);
    if (view == MAP_FAILED) {
        ::close(fd);
        err_msg = "POSIX mmap() failed for: " + bin_path;
        return false;
    }

    const ITKBinHeader* hdr = reinterpret_cast<const ITKBinHeader*>(view);
    if (!itk_validate_header(hdr, fsize)) {
        ::munmap(view, static_cast<size_t>(fsize));
        ::close(fd);
        err_msg = "Corrupt or incompatible .itkbin header: " + bin_path;
        return false;
    }

    posix_fd_ = fd;
    mmap_base_ = view;
    mmap_size_ = static_cast<size_t>(fsize);
#endif

    const uint8_t* base = static_cast<const uint8_t*>(mmap_base_);
    const ITKBinHeader* h = reinterpret_cast<const ITKBinHeader*>(base);

    charges_ptr_ = reinterpret_cast<const double*>(base + itk_offset_charges());
    tot_zoh_ = reinterpret_cast<const float*>(base + itk_offset_tot_zoh(h->n_charges));
    tot_raw_ = reinterpret_cast<const float*>(
        base + itk_offset_tot_raw(h->n_cols, h->n_rows, h->n_charges));
    least_charge_ = reinterpret_cast<const float*>(
        base + itk_offset_least_charge(h->n_cols, h->n_rows, h->n_charges));
    dead_mask_ = base + itk_offset_dead_mask(h->n_cols, h->n_rows, h->n_charges);

    info_.n_cols = static_cast<int>(h->n_cols);
    info_.n_rows = static_cast<int>(h->n_rows);
    info_.total_pixels = static_cast<int>(itk_total_pixels(h->n_cols, h->n_rows));
    info_.n_charges = static_cast<int>(h->n_charges);
    info_.is_plateau_compressed = ((h->flags & ITK_FLAG_PLATEAU_COMPRESSED) != 0u);
    info_.total_dead_pixels = static_cast<int>(h->total_dead_pixels);
    info_.charges.assign(charges_ptr_, charges_ptr_ + h->n_charges);

    dead_list_ready_ = false;
    dead_list_.clear();
    loaded_ = true;
    return true;
}

bool ITKDataset::build_cache_for_root(const std::string& root_path, const std::string& bin_path,
                                      std::string& engine_used, std::string& err_msg) {
    std::ostringstream failures;
    const std::string app_dir = detect_app_dir();
    const std::string exe_dir = get_exe_dir();

    // Tier 1: In-process native CERN ROOT (when compiled with -DUSE_CERN_ROOT)
#ifdef USE_CERN_ROOT
    {
        std::string root_err;
        if (extract_root_in_process(root_path, bin_path, root_err) &&
            validate_itkbin_file(bin_path, nullptr)) {
            engine_used = "cern_root_native_cpp";
            return true;
        }
        failures << "[cern_root_native_cpp] " << root_err << "; ";
    }
#endif

    // Tier 2: Built-in zero-dependency pure C++17 CERN ROOT TFile/TBasket reader (ZLIB/uncompressed)
    {
        std::string builtin_err;
        if (extract_root_builtin(root_path, bin_path, builtin_err) &&
            validate_itkbin_file(bin_path, nullptr)) {
            engine_used = "native_cpp_root_reader";
            return true;
        }
        failures << "[native_cpp_root_reader] " << builtin_err << "; ";
    }

    // Tier 3: External compiled engine/itk_root_extractor(.exe)
    {
#ifdef _WIN32
        const std::string ext_name = "itk_root_extractor.exe";
#else
        const std::string ext_name = "itk_root_extractor";
#endif
        std::vector<std::string> candidates;
        candidates.push_back(path_join(path_join(app_dir, "engine"), ext_name));
        candidates.push_back(path_join(exe_dir, ext_name));

        for (size_t i = 0; i < candidates.size(); ++i) {
            if (file_exists(candidates[i])) {
                int code = -1;
                std::string output;
                std::vector<std::string> args;
                args.push_back(root_path);
                args.push_back(bin_path);
                args.push_back("--mt");
                if (run_subprocess(candidates[i], args, code, output) &&
                    code == 0 && validate_itkbin_file(bin_path, nullptr)) {
                    engine_used = "cern_root_extractor";
                    return true;
                }
                failures << "[cern_root_extractor] exit=" << code << " " << output << "; ";
            }
        }
    }

    // Tier 3: External `root` CLI invoking engine/extract_root_to_cache.C
    {
        std::string root_cli;
        std::string macro_path = path_join(path_join(app_dir, "engine"), "extract_root_to_cache.C");
        if (file_exists(macro_path) && find_executable_in_path("root", root_cli)) {
            std::string macro_expr =
                escape_for_root_macro_arg(macro_path) + "(\"" +
                escape_for_root_macro_arg(root_path) + "\",\"" +
                escape_for_root_macro_arg(bin_path) + "\")";
            int code = -1;
            std::string output;
            std::vector<std::string> args;
            args.push_back("-l");
            args.push_back("-b");
            args.push_back("-q");
            args.push_back(macro_expr);
            if (run_subprocess(root_cli, args, code, output) &&
                code == 0 && validate_itkbin_file(bin_path, nullptr)) {
                engine_used = "cern_root_macro";
                return true;
            }
            failures << "[cern_root_macro] exit=" << code << " " << output << "; ";
        }
    }

    const bool has_ext_tools =
        file_exists(path_join(path_join(app_dir, "engine"),
                              "extract_root_to_cache.C"));
    if (has_ext_tools) {
        failures << "To extract an uncached .root file, compile with -DUSE_CERN_ROOT=ON, "
                    "install CERN ROOT (`root` in PATH), or open a pre-built .itkbin cache.";
    } else {
        failures << "The built-in reader supports ZLIB and uncompressed ROOT files; "
                    "for LZ4/ZSTD/LZMA ROOT files, recompile with -DUSE_CERN_ROOT=ON or open a pre-built .itkbin cache.";
    }
    err_msg = "Failed to build .itkbin cache for ROOT file '" + root_path + "'. " + failures.str();
    return false;
}

bool ITKDataset::load(const std::string& path, bool force_rebuild, std::string& err_msg) {
    err_msg.clear();
    const auto t0 = std::chrono::steady_clock::now();

    if (path.empty() || !file_exists(path)) {
        err_msg = "Input file not found: " + path;
        return false;
    }

    const std::string canon_path = canonical_path_str(path);
    const std::string base_name = path_basename(canon_path);

    if (ends_with_ci(canon_path, ".itkbin")) {
        if (!mmap_itkbin(canon_path, err_msg)) {
            return false;
        }
        const auto t1 = std::chrono::steady_clock::now();
        info_.filename = base_name;
        info_.source_path = canon_path;
        info_.cache_path = canon_path;
        info_.engine_used = "native_cpp_mmap";
        info_.cache_hit = true;
        info_.load_time_ms =
            std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(t1 - t0).count();
        return true;
    }

    if (ends_with_ci(canon_path, ".calib")) {
        err_msg = "'.calib' files are 1D ToT-to-Charge lookup tables (LUT), not 400x384 pixel calibration trees. "
                  "Please open a pixel calibration '.root' file (e.g. pixel_calib_*.root) or '.itkbin' cache.";
        return false;
    }

    if (!ends_with_ci(canon_path, ".root")) {
        err_msg = "Unsupported file format '" + base_name + "'. Please open a CERN '.root' calibration file or '.itkbin' cache.";
        return false;
    }

    uint64_t fsize = 0;
    int64_t mtime_sec = 0;
    if (!stat_file_meta(canon_path, fsize, mtime_sec)) {
        err_msg = "Failed to stat input file: " + canon_path;
        return false;
    }

    const std::string app_dir = detect_app_dir();
    const std::string cache_dir = resolve_writable_cache_dir(app_dir);
    if (cache_dir.empty()) {
        err_msg = "Failed to find a writable cache directory (tried app directory, LOCALAPPDATA, and TEMP).";
        return false;
    }

    char hash_hex[16];
    std::snprintf(hash_hex, sizeof(hash_hex), "%08x", fnv1a_path_hash32(canon_path));
    std::ostringstream cache_name;
    cache_name << path_stem(canon_path) << "_" << hash_hex << "_" << fsize << "_" << mtime_sec << ".itkbin";
    const std::string cache_path = path_join(cache_dir, cache_name.str());

    bool cache_hit = false;
    std::string engine_used;

    if (!force_rebuild && validate_itkbin_file(cache_path, nullptr)) {
        cache_hit = true;
        engine_used = "native_cpp_mmap";
    } else {
        // Close existing mapping in case it points to the same cache_path being rebuilt
        close();
        if (!build_cache_for_root(canon_path, cache_path, engine_used, err_msg)) {
            return false;
        }
        cache_hit = false;
    }

    if (!mmap_itkbin(cache_path, err_msg)) {
        return false;
    }

    const auto t1 = std::chrono::steady_clock::now();
    info_.filename = base_name;
    info_.source_path = canon_path;
    info_.cache_path = cache_path;
    info_.engine_used = engine_used;
    info_.cache_hit = cache_hit;
    info_.load_time_ms =
        std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(t1 - t0).count();
    return true;
}

// ============================================================================
// Direct Zero-Copy Lookups
// ============================================================================

const float* ITKDataset::chip_map_ptr(int charge_idx, DataMode mode) const {
    if (!loaded_ || charge_idx < 0 || charge_idx >= info_.n_charges) return nullptr;
    const float* cube = (mode == DataMode::ZOH) ? tot_zoh_ : tot_raw_;
    return cube + static_cast<size_t>(charge_idx) * static_cast<size_t>(info_.total_pixels);
}

float ITKDataset::pixel_tot(int col, int row, int charge_idx, DataMode mode) const {
    if (!loaded_ || col < 0 || col >= info_.n_cols || row < 0 || row >= info_.n_rows) {
        return std::numeric_limits<float>::quiet_NaN();
    }
    const float* slice = chip_map_ptr(charge_idx, mode);
    if (!slice) return std::numeric_limits<float>::quiet_NaN();
    return slice[static_cast<size_t>(col) * static_cast<size_t>(info_.n_rows) +
                 static_cast<size_t>(row)];
}

float ITKDataset::pixel_least_charge(int col, int row) const {
    if (!loaded_ || !least_charge_ ||
        col < 0 || col >= info_.n_cols || row < 0 || row >= info_.n_rows) {
        return std::numeric_limits<float>::quiet_NaN();
    }
    return least_charge_[static_cast<size_t>(col) * static_cast<size_t>(info_.n_rows) +
                         static_cast<size_t>(row)];
}

bool ITKDataset::pixel_is_dead(int col, int row) const {
    if (!loaded_ || !dead_mask_ ||
        col < 0 || col >= info_.n_cols || row < 0 || row >= info_.n_rows) {
        return true;
    }
    return dead_mask_[static_cast<size_t>(col) * static_cast<size_t>(info_.n_rows) +
                      static_cast<size_t>(row)] != 0u;
}

const std::vector<DeadPixelEntry>& ITKDataset::dead_pixels() const {
    std::lock_guard<std::mutex> lk(dead_list_mtx_);
    if (!dead_list_ready_ && loaded_ && dead_mask_) {
        dead_list_.clear();
        const int cap = (info_.total_dead_pixels > 0)
            ? (std::min)(info_.total_dead_pixels, info_.total_pixels)
            : 0;
        dead_list_.reserve(static_cast<size_t>(cap));
        const int n_cols = info_.n_cols;
        const int n_rows = info_.n_rows;
        for (int c = 0; c < n_cols; ++c) {
            const size_t col_base = static_cast<size_t>(c) * static_cast<size_t>(n_rows);
            for (int r = 0; r < n_rows; ++r) {
                const size_t pid = col_base + static_cast<size_t>(r);
                if (dead_mask_[pid] != 0u) {
                    DeadPixelEntry e{};
                    e.pix_id = static_cast<int>(pid);
                    e.col = c;
                    e.row = r;
                    dead_list_.push_back(e);
                }
            }
        }
        dead_list_ready_ = true;
    }
    return dead_list_;
}

// ============================================================================
// High-Speed Empirical Analytics (NO CURVE FITTING)
// ============================================================================

DetailedChargeStats ITKDataset::compute_chip_summary(int charge_idx, DataMode mode, bool include_zero) const {
    DetailedChargeStats out{};
    if (!loaded_ || charge_idx < 0 || charge_idx >= info_.n_charges) {
        out.hist_counts.assign(HIST_BINS, 0);
        out.hist_density.assign(HIST_BINS, 0.0);
        return out;
    }
    std::vector<float> scratch;
    scratch.reserve(static_cast<size_t>(info_.total_pixels));

    ChargeStatPoint summary{};
    compute_slice_stats(
        chip_map_ptr(charge_idx, mode),
        info_.n_rows,
        0, info_.n_cols - 1,
        0, info_.n_rows - 1,
        charge_idx,
        info_.charges[static_cast<size_t>(charge_idx)],
        include_zero,
        scratch,
        summary,
        &out);
    return out;
}

DetailedChargeStats ITKDataset::compute_region_detailed_slice(
    const RegionDef& reg, int charge_idx, DataMode mode, bool include_zero) const {
    DetailedChargeStats out{};
    if (!loaded_ || charge_idx < 0 || charge_idx >= info_.n_charges) {
        out.hist_counts.assign(HIST_BINS, 0);
        out.hist_density.assign(HIST_BINS, 0.0);
        return out;
    }
    const RegionDef cr = clamp_region(reg, info_.n_cols, info_.n_rows);
    thread_local std::vector<float> tl_scratch;
    const size_t npix = static_cast<size_t>(cr.col_max - cr.col_min + 1) *
                        static_cast<size_t>(cr.row_max - cr.row_min + 1);
    if (tl_scratch.capacity() < npix) tl_scratch.reserve(npix);

    ChargeStatPoint summary{};
    compute_slice_stats(
        chip_map_ptr(charge_idx, mode),
        info_.n_rows,
        cr.col_min, cr.col_max,
        cr.row_min, cr.row_max,
        charge_idx,
        info_.charges[static_cast<size_t>(charge_idx)],
        include_zero,
        tl_scratch,
        summary,
        &out,
        true);
    return out;
}

RegionCompareBundle ITKDataset::compare_regions(
    const std::vector<RegionDef>& regions,
    const std::vector<int>& charge_indices,
    DataMode mode,
    bool include_zero) const {

    const auto t0 = std::chrono::steady_clock::now();
    RegionCompareBundle bundle{};
    if (!loaded_ || info_.n_charges <= 0) {
        return bundle;
    }

    // Filter valid requested charge indices while preserving order
    std::vector<int> valid_charges;
    valid_charges.reserve(charge_indices.size());
    for (size_t i = 0; i < charge_indices.size(); ++i) {
        const int k = charge_indices[i];
        if (k >= 0 && k < info_.n_charges) {
            valid_charges.push_back(k);
        }
    }
    bundle.charge_indices = valid_charges;

    // Map each charge step k -> first slot in valid_charges (or -1 if not requested)
    std::vector<int> first_slot(static_cast<size_t>(info_.n_charges), -1);
    for (size_t qi = 0; qi < valid_charges.size(); ++qi) {
        const size_t k = static_cast<size_t>(valid_charges[qi]);
        if (first_slot[k] < 0) {
            first_slot[k] = static_cast<int>(qi);
        }
    }

    // Pre-clamp all regions and pre-allocate outputs so worker threads write to disjoint slots lock-free
    std::vector<RegionDef> clamped_regions;
    clamped_regions.reserve(regions.size());
    for (size_t i = 0; i < regions.size(); ++i) {
        clamped_regions.push_back(clamp_region(regions[i], info_.n_cols, info_.n_rows));
    }

    const float* cube = (mode == DataMode::ZOH) ? tot_zoh_ : tot_raw_;
    const size_t slice_stride = static_cast<size_t>(info_.total_pixels);
    const int n_charges = info_.n_charges;
    const int n_rows = info_.n_rows;
    const size_t n_reg_count = clamped_regions.size();

    bundle.regions.resize(n_reg_count);

    for (size_t ri = 0; ri < n_reg_count; ++ri) {
        const RegionDef& reg = clamped_regions[ri];
        RegionResult& rr = bundle.regions[ri];
        rr.region = reg;
        const int c0 = reg.col_min;
        const int c1 = reg.col_max;
        const int r0 = reg.row_min;
        const int r1 = reg.row_max;
        rr.n_pixels = (c1 - c0 + 1) * (r1 - r0 + 1);

        int n_dead = 0;
        for (int c = c0; c <= c1; ++c) {
            const uint8_t* dm_col = dead_mask_ + static_cast<size_t>(c) * static_cast<size_t>(n_rows);
            for (int r = r0; r <= r1; ++r) {
                n_dead += static_cast<int>(dm_col[r] != 0u);
            }
        }
        rr.n_dead_all_pulses = n_dead;

        rr.full_curve.resize(static_cast<size_t>(n_charges));
        rr.at_charges.resize(valid_charges.size());
    }

    // Parallelize across every (region, charge) slice across all CPU cores
    const size_t total_tasks = n_reg_count * static_cast<size_t>(n_charges);
    ThreadPool::instance().parallel_for(0u, total_tasks, [&](size_t task_idx) {
        const size_t ri = task_idx / static_cast<size_t>(n_charges);
        const int k = static_cast<int>(task_idx % static_cast<size_t>(n_charges));
        const RegionDef& reg = clamped_regions[ri];
        RegionResult& rr = bundle.regions[ri];

        const float* slice = cube + static_cast<size_t>(k) * slice_stride;
        const double q = info_.charges[static_cast<size_t>(k)];
        const int slot = first_slot[static_cast<size_t>(k)];
        DetailedChargeStats* det_ptr = (slot >= 0) ? &rr.at_charges[static_cast<size_t>(slot)] : nullptr;
        const bool need_median = (det_ptr != nullptr);

        thread_local std::vector<float> tl_scratch;
        if (need_median && tl_scratch.capacity() < static_cast<size_t>(rr.n_pixels)) {
            tl_scratch.reserve(static_cast<size_t>(rr.n_pixels));
        }

        compute_slice_stats(
            slice, n_rows,
            reg.col_min, reg.col_max,
            reg.row_min, reg.row_max,
            k, q, include_zero,
            tl_scratch, rr.full_curve[static_cast<size_t>(k)], det_ptr, need_median);
    }, 1u);

    // Fill any duplicate charge slots if caller repeated a charge index
    for (size_t ri = 0; ri < n_reg_count; ++ri) {
        RegionResult& rr = bundle.regions[ri];
        for (size_t qi = 0; qi < valid_charges.size(); ++qi) {
            const int k = valid_charges[qi];
            const int slot = first_slot[static_cast<size_t>(k)];
            if (slot >= 0 && static_cast<size_t>(slot) != qi) {
                rr.at_charges[qi] = rr.at_charges[static_cast<size_t>(slot)];
            }
        }
    }

    // Pairwise empirical differences & ratios across every requested charge step
    const size_t n_reg = bundle.regions.size();
    if (n_reg >= 2 && !valid_charges.empty()) {
        bundle.pairwise.reserve(valid_charges.size() * (n_reg * (n_reg - 1) / 2));
        for (size_t qi = 0; qi < valid_charges.size(); ++qi) {
            const int k = valid_charges[qi];
            const double q = info_.charges[static_cast<size_t>(k)];
            for (size_t i = 0; i < n_reg; ++i) {
                const ChargeStatPoint& sa = bundle.regions[i].at_charges[qi].summary;
                for (size_t j = i + 1; j < n_reg; ++j) {
                    const ChargeStatPoint& sb = bundle.regions[j].at_charges[qi].summary;
                    PairwiseDiff pd{};
                    pd.charge_idx = k;
                    pd.charge = q;
                    pd.idx_a = static_cast<int>(i);
                    pd.idx_b = static_cast<int>(j);
                    pd.name_a = bundle.regions[i].region.name;
                    pd.name_b = bundle.regions[j].region.name;
                    if (sa.has_value && sb.has_value) {
                        pd.valid = true;
                        pd.mean_a = sa.mean;
                        pd.mean_b = sb.mean;
                        pd.delta = sb.mean - sa.mean;
                        if (sa.valid_count > 0 && sb.valid_count > 0) {
                            const double va = (sa.valid_count > 1)
                                ? (sa.std_dev * sa.std_dev / static_cast<double>(sa.valid_count))
                                : 0.0;
                            const double vb = (sb.valid_count > 1)
                                ? (sb.std_dev * sb.std_dev / static_cast<double>(sb.valid_count))
                                : 0.0;
                            pd.delta_se = std::sqrt(va + vb);
                            pd.delta_se_valid = (sa.valid_count > 1 || sb.valid_count > 1);
                        }
                        if (std::fabs(sa.mean) > 1e-12) {
                            pd.ratio_valid = true;
                            pd.ratio = sb.mean / sa.mean;
                            pd.pct_offset = (pd.ratio - 1.0) * 100.0;
                        }
                    }
                    bundle.pairwise.push_back(pd);
                }
            }
        }
    }

    const auto t1 = std::chrono::steady_clock::now();
    bundle.compute_ms =
        std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(t1 - t0).count();
    return bundle;
}

std::vector<PixelReport> ITKDataset::inspect_pixels(
    const std::vector<PixelPin>& pixels,
    const std::vector<int>& charge_indices,
    const std::vector<RegionDef>& regions,
    DataMode mode,
    bool include_zero) const {

    std::vector<PixelReport> reports;
    if (!loaded_ || pixels.empty()) return reports;

    std::vector<int> valid_charges;
    valid_charges.reserve(charge_indices.size());
    for (size_t i = 0; i < charge_indices.size(); ++i) {
        const int k = charge_indices[i];
        if (k >= 0 && k < info_.n_charges) {
            valid_charges.push_back(k);
        }
    }

    // Precompute whole-chip and per-region stats at each requested charge step once
    const size_t n_q = valid_charges.size();
    const size_t n_reg = regions.size();

    std::vector<ChargeStatPoint> chip_stats(n_q);
    std::vector<RegionDef> clamped_regions;
    clamped_regions.reserve(n_reg);
    for (size_t ri = 0; ri < n_reg; ++ri) {
        clamped_regions.push_back(clamp_region(regions[ri], info_.n_cols, info_.n_rows));
    }

    // Flat [qi * n_reg + ri]
    std::vector<ChargeStatPoint> reg_stats(n_q * n_reg);

    ThreadPool::instance().parallel_for(0u, n_q, [&](size_t qi) {
        const int k = valid_charges[qi];
        const double q = info_.charges[static_cast<size_t>(k)];
        const float* slice = chip_map_ptr(k, mode);
        thread_local std::vector<float> tl_scratch;

        compute_slice_stats(
            slice, info_.n_rows,
            0, info_.n_cols - 1,
            0, info_.n_rows - 1,
            k, q, include_zero, tl_scratch, chip_stats[qi], nullptr, false);

        for (size_t ri = 0; ri < n_reg; ++ri) {
            const RegionDef& rdef = clamped_regions[ri];
            compute_slice_stats(
                slice, info_.n_rows,
                rdef.col_min, rdef.col_max,
                rdef.row_min, rdef.row_max,
                k, q, include_zero, tl_scratch, reg_stats[qi * n_reg + ri], nullptr, false);
        }
    }, 1u);

    const int n_charges = info_.n_charges;
    const size_t total_pixels = static_cast<size_t>(info_.total_pixels);
    reports.reserve(pixels.size());

    for (size_t pi = 0; pi < pixels.size(); ++pi) {
        const int col = (std::max)(0, (std::min)(info_.n_cols - 1, pixels[pi].col));
        const int row = (std::max)(0, (std::min)(info_.n_rows - 1, pixels[pi].row));
        const size_t pid = static_cast<size_t>(col) * static_cast<size_t>(info_.n_rows) +
                           static_cast<size_t>(row);

        PixelReport rep{};
        rep.pix_id = static_cast<int>(pid);
        rep.col = col;
        rep.row = row;
        rep.is_dead_all_pulses = (dead_mask_[pid] != 0u);

        const float lc = least_charge_[pid];
        if (std::isfinite(lc)) {
            rep.has_least_charge = true;
            rep.least_charge = static_cast<double>(lc);
        } else {
            rep.has_least_charge = false;
            rep.least_charge = 0.0;
        }

        rep.curve_zoh.resize(static_cast<size_t>(n_charges));
        rep.curve_raw.resize(static_cast<size_t>(n_charges));
        for (int k = 0; k < n_charges; ++k) {
            const size_t idx = static_cast<size_t>(k) * total_pixels + pid;
            rep.curve_zoh[static_cast<size_t>(k)] = tot_zoh_[idx];
            rep.curve_raw[static_cast<size_t>(k)] = tot_raw_[idx];
        }

        rep.at_charges.resize(n_q);
        for (size_t qi = 0; qi < n_q; ++qi) {
            const int k = valid_charges[qi];
            const float v = (mode == DataMode::ZOH)
                ? rep.curve_zoh[static_cast<size_t>(k)]
                : rep.curve_raw[static_cast<size_t>(k)];

            PixelAtCharge& pac = rep.at_charges[qi];
            pac.charge_idx = k;
            pac.charge = info_.charges[static_cast<size_t>(k)];
            pac.has_tot = std::isfinite(v);
            pac.tot = pac.has_tot ? static_cast<double>(v) : 0.0;

            pac.vs_chip = make_pixel_vs_target("Whole Chip", chip_stats[qi], pac.has_tot, pac.tot);
            pac.vs_regions.resize(n_reg);
            for (size_t ri = 0; ri < n_reg; ++ri) {
                pac.vs_regions[ri] = make_pixel_vs_target(
                    clamped_regions[ri].name,
                    reg_stats[qi * n_reg + ri],
                    pac.has_tot,
                    pac.tot);
            }
        }

        reports.push_back(std::move(rep));
    }

    return reports;
}

std::vector<PixelReport> ITKDataset::inspect_pixels_cached(
    const std::vector<PixelPin>& pixels,
    const std::vector<int>& charge_indices,
    const RegionResult& whole_chip,
    const RegionCompareBundle& reg_bundle,
    DataMode mode) const {

    std::vector<PixelReport> reports;
    if (!loaded_ || pixels.empty()) return reports;

    std::vector<int> valid_charges;
    valid_charges.reserve(charge_indices.size());
    for (int k : charge_indices) {
        if (k >= 0 && k < info_.n_charges) valid_charges.push_back(k);
    }

    const int n_charges = info_.n_charges;
    const size_t total_pixels = static_cast<size_t>(info_.total_pixels);
    const size_t n_q = valid_charges.size();
    const size_t n_reg = reg_bundle.regions.size();
    reports.reserve(pixels.size());

    for (size_t pi = 0; pi < pixels.size(); ++pi) {
        const int col = (std::max)(0, (std::min)(info_.n_cols - 1, pixels[pi].col));
        const int row = (std::max)(0, (std::min)(info_.n_rows - 1, pixels[pi].row));
        const size_t pid = static_cast<size_t>(col) * static_cast<size_t>(info_.n_rows) +
                           static_cast<size_t>(row);

        PixelReport rep{};
        rep.pix_id = static_cast<int>(pid);
        rep.col = col;
        rep.row = row;
        rep.is_dead_all_pulses = (dead_mask_[pid] != 0u);

        const float lc = least_charge_[pid];
        if (std::isfinite(lc)) {
            rep.has_least_charge = true;
            rep.least_charge = static_cast<double>(lc);
        } else {
            rep.has_least_charge = false;
            rep.least_charge = 0.0;
        }

        rep.curve_zoh.resize(static_cast<size_t>(n_charges));
        rep.curve_raw.resize(static_cast<size_t>(n_charges));
        for (int k = 0; k < n_charges; ++k) {
            const size_t idx = static_cast<size_t>(k) * total_pixels + pid;
            rep.curve_zoh[static_cast<size_t>(k)] = tot_zoh_[idx];
            rep.curve_raw[static_cast<size_t>(k)] = tot_raw_[idx];
        }

        rep.at_charges.resize(n_q);
        for (size_t qi = 0; qi < n_q; ++qi) {
            const int k = valid_charges[qi];
            const float v = (mode == DataMode::ZOH)
                ? rep.curve_zoh[static_cast<size_t>(k)]
                : rep.curve_raw[static_cast<size_t>(k)];

            PixelAtCharge& pac = rep.at_charges[qi];
            pac.charge_idx = k;
            pac.charge = info_.charges[static_cast<size_t>(k)];
            pac.has_tot = std::isfinite(v);
            pac.tot = pac.has_tot ? static_cast<double>(v) : 0.0;

            const ChargeStatPoint wc_stat = (k < static_cast<int>(whole_chip.full_curve.size()))
                ? whole_chip.full_curve[static_cast<size_t>(k)]
                : ChargeStatPoint{};
            pac.vs_chip = make_pixel_vs_target("Whole Chip", wc_stat, pac.has_tot, pac.tot);

            pac.vs_regions.resize(n_reg);
            for (size_t ri = 0; ri < n_reg; ++ri) {
                const auto& rr = reg_bundle.regions[ri];
                const ChargeStatPoint r_stat = (k < static_cast<int>(rr.full_curve.size()))
                    ? rr.full_curve[static_cast<size_t>(k)]
                    : ChargeStatPoint{};
                pac.vs_regions[ri] = make_pixel_vs_target(rr.region.name, r_stat, pac.has_tot, pac.tot);
            }
        }

        reports.push_back(std::move(rep));
    }

    return reports;
}

// ============================================================================
// CSV & CERN ROOT Macro Exports (STRICTLY EMPIRICAL — ZERO FITTING)
// ============================================================================

std::string ITKDataset::generate_csv(
    const RegionCompareBundle& reg_bundle,
    const std::vector<PixelReport>& pix_reports,
    DataMode mode,
    bool include_zero) const {

    std::ostringstream oss;
    oss << "# ATLAS ITkPixV2 (RD53C) Empirical Calibration Export\n";
    oss << "# File: " << info_.filename << "\n";
    oss << "# Mode: " << (mode == DataMode::ZOH ? "zoh" : "raw")
        << ", IncludeZero: " << (include_zero ? "true" : "false")
        << ", Geometry: " << info_.n_cols << "x" << info_.n_rows
        << ", DeadPixels: " << info_.total_dead_pixels << "\n\n";

    oss << "[REGION_COMPARISON]\n";
    oss << "region_id,region_name,col_min,col_max,row_min,row_max,n_pixels,n_dead_all_pulses,"
        << "charge_idx,charge_e,mean_tot,std_tot,median_tot,min_tot,max_tot,"
        << "active_count,zero_count,missing_count,hit_eff_pct\n";

    for (size_t ri = 0; ri < reg_bundle.regions.size(); ++ri) {
        const RegionResult& rr = reg_bundle.regions[ri];
        for (size_t qi = 0; qi < rr.at_charges.size(); ++qi) {
            const ChargeStatPoint& s = rr.at_charges[qi].summary;
            oss << rr.region.id << ","
                << csv_escape(rr.region.name) << ","
                << rr.region.col_min << "," << rr.region.col_max << ","
                << rr.region.row_min << "," << rr.region.row_max << ","
                << rr.n_pixels << "," << rr.n_dead_all_pulses << ","
                << s.charge_idx << "," << fmt_opt_double(true, s.charge, 2) << ","
                << fmt_opt_double(s.has_value, s.mean, 6) << ","
                << fmt_opt_double(s.has_value, s.std_dev, 6) << ","
                << fmt_opt_double(s.has_value, s.median, 6) << ","
                << fmt_opt_double(s.has_value, s.min_val, 6) << ","
                << fmt_opt_double(s.has_value, s.max_val, 6) << ","
                << s.active_count << "," << s.zero_count << "," << s.missing_count << ","
                << fmt_opt_double(true, s.hit_eff_pct, 4) << "\n";
        }
    }

    oss << "\n[PAIRWISE_DIFFERENCES]\n";
    oss << "charge_idx,charge_e,region_a,region_b,mean_a,mean_b,delta_b_minus_a,delta_se,ratio_b_over_a,pct_offset\n";
    for (size_t i = 0; i < reg_bundle.pairwise.size(); ++i) {
        const PairwiseDiff& pd = reg_bundle.pairwise[i];
        oss << pd.charge_idx << ","
            << fmt_opt_double(true, pd.charge, 2) << ","
            << csv_escape(pd.name_a) << ","
            << csv_escape(pd.name_b) << ","
            << fmt_opt_double(pd.valid, pd.mean_a, 6) << ","
            << fmt_opt_double(pd.valid, pd.mean_b, 6) << ","
            << fmt_opt_double(pd.valid, pd.delta, 6) << ","
            << fmt_opt_double(pd.valid && pd.delta_se_valid, pd.delta_se, 6) << ","
            << fmt_opt_double(pd.ratio_valid, pd.ratio, 6) << ","
            << fmt_opt_double(pd.ratio_valid, pd.pct_offset, 4) << "\n";
    }

    oss << "\n[PINNED_PIXELS]\n";
    oss << "pix_id,col,row,is_dead_all_pulses,least_charge_e,charge_idx,charge_e,pix_tot,"
        << "chip_mean,chip_std,delta_vs_chip,zscore_vs_chip,region_deltas\n";
    for (size_t pi = 0; pi < pix_reports.size(); ++pi) {
        const PixelReport& pr = pix_reports[pi];
        for (size_t qi = 0; qi < pr.at_charges.size(); ++qi) {
            const PixelAtCharge& pac = pr.at_charges[qi];
            std::ostringstream rdel;
            for (size_t ri = 0; ri < pac.vs_regions.size(); ++ri) {
                const PixelVsTarget& vt = pac.vs_regions[ri];
                if (ri > 0) rdel << "; ";
                rdel << vt.target_name << ":delta=" << fmt_opt_double(vt.has_delta, vt.delta, 4)
                     << ":z=" << fmt_opt_double(vt.has_zscore, vt.zscore, 4);
            }
            oss << pr.pix_id << "," << pr.col << "," << pr.row << ","
                << (pr.is_dead_all_pulses ? 1 : 0) << ","
                << fmt_opt_double(pr.has_least_charge, pr.least_charge, 2) << ","
                << pac.charge_idx << "," << fmt_opt_double(true, pac.charge, 2) << ","
                << fmt_opt_double(pac.has_tot, pac.tot, 6) << ","
                << fmt_opt_double(pac.vs_chip.has_target, pac.vs_chip.target_mean, 6) << ","
                << fmt_opt_double(pac.vs_chip.has_target, pac.vs_chip.target_std, 6) << ","
                << fmt_opt_double(pac.vs_chip.has_delta, pac.vs_chip.delta, 6) << ","
                << fmt_opt_double(pac.vs_chip.has_zscore, pac.vs_chip.zscore, 6) << ","
                << csv_escape(rdel.str()) << "\n";
        }
    }

    return oss.str();
}

std::string ITKDataset::generate_root_macro(
    const std::vector<int>& charge_indices,
    const std::vector<RegionDef>& regions,
    const std::vector<PixelPin>& pixels,
    DataMode mode,
    bool include_zero) const {

    std::ostringstream oss;
    const std::string escaped_file = escape_for_root_macro_arg(
        info_.source_path.empty() ? info_.filename : info_.source_path);
    const bool use_zoh = (mode == DataMode::ZOH);

    oss << "// Auto-generated ATLAS ITkPixV2 (RD53C) Empirical Analysis Macro\n";
    oss << "// Strictly empirical histograms, maps, and curves (zero parametric models).\n";
    oss << "// Run with: root -l -b -q 'analyze_itk_empirical.C'\n\n";
    oss << "#include <TCanvas.h>\n";
    oss << "#include <TFile.h>\n";
    oss << "#include <TGraph.h>\n";
    oss << "#include <TGraphErrors.h>\n";
    oss << "#include <TH1F.h>\n";
    oss << "#include <TH2F.h>\n";
    oss << "#include <TLegend.h>\n";
    oss << "#include <TMultiGraph.h>\n";
    oss << "#include <TStyle.h>\n";
    oss << "#include <TTree.h>\n";
    oss << "#include <TTreeReader.h>\n";
    oss << "#include <TTreeReaderValue.h>\n\n";
    oss << "#include <algorithm>\n";
    oss << "#include <cmath>\n";
    oss << "#include <iostream>\n";
    oss << "#include <map>\n";
    oss << "#include <memory>\n";
    oss << "#include <string>\n";
    oss << "#include <vector>\n\n";

    oss << "struct ITKMacroRegion {\n";
    oss << "    std::string name;\n";
    oss << "    int c0, c1, r0, r1;\n";
    oss << "};\n\n";

    oss << "void analyze_itk_empirical(const char* rootPath = \"" << escaped_file << "\") {\n";
    oss << "    gStyle->SetOptStat(0);\n";
    oss << "    gStyle->SetPalette(kViridis);\n\n";
    oss << "    const int N_COLS = " << info_.n_cols << ";\n";
    oss << "    const int N_ROWS = " << info_.n_rows << ";\n";
    oss << "    const int TOTAL_PIXELS = N_COLS * N_ROWS;\n";
    oss << "    const bool USE_ZOH = " << (use_zoh ? "true" : "false") << ";\n";
    oss << "    const bool INCLUDE_ZERO = " << (include_zero ? "true" : "false") << ";\n\n";

    oss << "    std::vector<int> selChargeIdx = {";
    for (size_t i = 0; i < charge_indices.size(); ++i) {
        if (i > 0) oss << ", ";
        oss << charge_indices[i];
    }
    oss << "};\n";

    oss << "    std::vector<ITKMacroRegion> regions = {\n";
    for (size_t i = 0; i < regions.size(); ++i) {
        const RegionDef cr = clamp_region(regions[i], info_.n_cols, info_.n_rows);
        oss << "        {\"" << escape_for_root_macro_arg(cr.name) << "\", "
            << cr.col_min << ", " << cr.col_max << ", " << cr.row_min << ", " << cr.row_max << "}";
        if (i + 1 < regions.size()) oss << ",";
        oss << "\n";
    }
    oss << "    };\n\n";

    oss << "    std::vector<std::pair<int,int>> pinnedPixels = {";
    for (size_t i = 0; i < pixels.size(); ++i) {
        if (i > 0) oss << ", ";
        oss << "{" << pixels[i].col << ", " << pixels[i].row << "}";
    }
    oss << "};\n\n";

    oss << "    std::unique_ptr<TFile> f(TFile::Open(rootPath, \"READ\"));\n";
    oss << "    if (!f || f->IsZombie()) {\n";
    oss << "        std::cerr << \"Cannot open ROOT file: \" << rootPath << std::endl;\n";
    oss << "        return;\n";
    oss << "    }\n";
    oss << "    TTree* tree = dynamic_cast<TTree*>(f->Get(\"CalibrationTree\"));\n";
    oss << "    if (!tree) {\n";
    oss << "        std::cerr << \"CalibrationTree not found.\" << std::endl;\n";
    oss << "        return;\n";
    oss << "    }\n\n";

    oss << "    // Pass 1: discover sorted unique charge steps\n";
    oss << "    std::map<long long, double> qMap;\n";
    oss << "    {\n";
    oss << "        TTreeReader r1(tree);\n";
    oss << "        TTreeReaderValue<std::vector<double>> charges(r1, \"charges\");\n";
    oss << "        while (r1.Next()) {\n";
    oss << "            for (double q : *charges) {\n";
    oss << "                if (std::isfinite(q)) qMap[(long long)std::llround(q * 1000.0)] = q;\n";
    oss << "            }\n";
    oss << "        }\n";
    oss << "    }\n";
    oss << "    std::vector<double> uCharges;\n";
    oss << "    for (const auto& kv : qMap) {\n";
    oss << "        if (uCharges.empty() || std::fabs(kv.second - uCharges.back()) > 1e-3)\n";
    oss << "            uCharges.push_back(kv.second);\n";
    oss << "    }\n";
    oss << "    const int nQ = (int)uCharges.size();\n";
    oss << "    if (nQ <= 0) {\n";
    oss << "        std::cerr << \"No finite charge steps found in CalibrationTree.\" << std::endl;\n";
    oss << "        return;\n";
    oss << "    }\n";
    oss << "    std::vector<int> validSelQ;\n";
    oss << "    for (int qi : selChargeIdx) {\n";
    oss << "        if (qi >= 0 && qi < nQ) validSelQ.push_back(qi);\n";
    oss << "    }\n";
    oss << "    if (validSelQ.empty()) validSelQ.push_back(nQ / 4);\n\n";

    oss << "    // Prepare 2D chip maps, 1D region histograms, and Welford empirical accumulators\n";
    oss << "    std::vector<TH2F*> chipMaps;\n";
    oss << "    for (int qi : validSelQ) {\n";
    oss << "        TString hname = Form(\"h2_chip_q%d\", qi);\n";
    oss << "        TString htitle = Form(\"Chip ToT Map @ %.0f e-;Column;Row;ToT\", uCharges[qi]);\n";
    oss << "        chipMaps.push_back(new TH2F(hname, htitle, N_COLS, 0, N_COLS, N_ROWS, 0, N_ROWS));\n";
    oss << "    }\n\n";

    oss << "    const size_t nReg = regions.size();\n";
    oss << "    std::vector<std::vector<double>> regMean(nReg, std::vector<double>(nQ, 0.0));\n";
    oss << "    std::vector<std::vector<double>> regM2(nReg, std::vector<double>(nQ, 0.0));\n";
    oss << "    std::vector<std::vector<int>> regCnt(nReg, std::vector<int>(nQ, 0));\n";
    oss << "    std::vector<std::vector<TH1F*>> regHists(nReg);\n";
    oss << "    for (size_t ri = 0; ri < nReg; ++ri) {\n";
    oss << "        for (int qi : validSelQ) {\n";
    oss << "            TString hn = Form(\"h1_r%zu_q%d\", ri, qi);\n";
    oss << "            TString ht = Form(\"%s ToT @ %.0f e-;ToT;Pixels\", regions[ri].name.c_str(), uCharges[qi]);\n";
    oss << "            regHists[ri].push_back(new TH1F(hn, ht, 160, 0.0, 16.0));\n";
    oss << "        }\n";
    oss << "    }\n";
    oss << "    std::vector<std::vector<double>> pinCurves(pinnedPixels.size(), std::vector<double>(nQ, std::nan(\"\")));\n\n";

    oss << "    // Pass 2: stream CalibrationTree and fill empirical maps/histograms/curves\n";
    oss << "    const bool hasPixID = (tree->GetBranch(\"pixID\") != nullptr);\n";
    oss << "    TTreeReader r2(tree);\n";
    oss << "    TTreeReaderValue<std::vector<double>> charges(r2, \"charges\");\n";
    oss << "    TTreeReaderValue<std::vector<double>> tots(r2, \"tots\");\n";
    oss << "    std::unique_ptr<TTreeReaderValue<Int_t>> pixIDVal;\n";
    oss << "    if (hasPixID) pixIDVal.reset(new TTreeReaderValue<Int_t>(r2, \"pixID\"));\n\n";

    oss << "    auto findQIdx = [&](double q) -> int {\n";
    oss << "        auto it = std::lower_bound(uCharges.begin(), uCharges.end(), q - 1e-3);\n";
    oss << "        if (it != uCharges.end() && std::fabs(*it - q) <= 1e-3) return (int)(it - uCharges.begin());\n";
    oss << "        if (it != uCharges.begin()) { --it; if (std::fabs(*it - q) <= 1e-3) return (int)(it - uCharges.begin()); }\n";
    oss << "        return -1;\n";
    oss << "    };\n";
    oss << "    long long entryIdx = 0;\n";
    oss << "    std::vector<double> pixCurve(nQ, std::nan(\"\"));\n";
    oss << "    while (r2.Next()) {\n";
    oss << "        long long pid = hasPixID ? (long long)(**pixIDVal) : entryIdx;\n";
    oss << "        ++entryIdx;\n";
    oss << "        if (pid < 0 || pid >= TOTAL_PIXELS) continue;\n";
    oss << "        int col = (int)(pid / N_ROWS);\n";
    oss << "        int row = (int)(pid % N_ROWS);\n";
    oss << "        const auto& cv = *charges;\n";
    oss << "        const auto& tv = *tots;\n";
    oss << "        size_t len = std::min(cv.size(), tv.size());\n";
    oss << "        std::fill(pixCurve.begin(), pixCurve.end(), std::nan(\"\"));\n";
    oss << "        for (size_t i = 0; i < len; ++i) {\n";
    oss << "            int qk = findQIdx(cv[i]);\n";
    oss << "            if (qk >= 0 && std::isfinite(tv[i])) {\n";
    oss << "                pixCurve[qk] = tv[i];\n";
    oss << "            }\n";
    oss << "        }\n";
    oss << "        bool hasPos = false;\n";
    oss << "        for (int k = 0; k < nQ; ++k) {\n";
    oss << "            if (std::isfinite(pixCurve[k]) && pixCurve[k] > 0.0) { hasPos = true; break; }\n";
    oss << "        }\n";
    oss << "        if (USE_ZOH) {\n";
    oss << "            double last = 0.0;\n";
    oss << "            for (int k = 0; k < nQ; ++k) {\n";
    oss << "                if (std::isfinite(pixCurve[k]) && pixCurve[k] >= 0.0) last = pixCurve[k];\n";
    oss << "                pixCurve[k] = hasPos ? last : 0.0;\n";
    oss << "            }\n";
    oss << "        }\n\n";

    oss << "        for (size_t si = 0; si < chipMaps.size(); ++si) {\n";
    oss << "            int qi = validSelQ[si];\n";
    oss << "            if (std::isfinite(pixCurve[qi])) chipMaps[si]->SetBinContent(col + 1, row + 1, pixCurve[qi]);\n";
    oss << "        }\n";
    oss << "        for (size_t pi = 0; pi < pinnedPixels.size(); ++pi) {\n";
    oss << "            if (pinnedPixels[pi].first == col && pinnedPixels[pi].second == row) {\n";
    oss << "                pinCurves[pi] = pixCurve;\n";
    oss << "            }\n";
    oss << "        }\n";
    oss << "        for (size_t ri = 0; ri < nReg; ++ri) {\n";
    oss << "            const auto& reg = regions[ri];\n";
    oss << "            if (col < reg.c0 || col > reg.c1 || row < reg.r0 || row > reg.r1) continue;\n";
    oss << "            for (int k = 0; k < nQ; ++k) {\n";
    oss << "                double v = pixCurve[k];\n";
    oss << "                if (std::isfinite(v) && ((INCLUDE_ZERO && v >= 0.0) || v > 0.0)) {\n";
    oss << "                    regCnt[ri][k] += 1;\n";
    oss << "                    double delta = v - regMean[ri][k];\n";
    oss << "                    regMean[ri][k] += delta / regCnt[ri][k];\n";
    oss << "                    regM2[ri][k] += delta * (v - regMean[ri][k]);\n";
    oss << "                }\n";
    oss << "            }\n";
    oss << "            for (size_t si = 0; si < regHists[ri].size(); ++si) {\n";
    oss << "                int qi = validSelQ[si];\n";
    oss << "                double v = pixCurve[qi];\n";
    oss << "                if (std::isfinite(v) && ((INCLUDE_ZERO && v >= 0.0) || v > 0.0)) regHists[ri][si]->Fill(v);\n";
    oss << "            }\n";
    oss << "        }\n";
    oss << "    }\n\n";

    oss << "    // Build empirical TGraphErrors for region Mean ToT vs Charge via TMultiGraph\n";
    oss << "    const int colors[6] = {kAzure+1, kOrange+7, kGreen+2, kMagenta+1, kRed+1, kCyan+2};\n";
    oss << "    if (nReg > 0) {\n";
    oss << "        TCanvas* cCurves = new TCanvas(\"c_curves\", \"Empirical Mean ToT vs Charge\", 1100, 700);\n";
    oss << "        TMultiGraph* mg = new TMultiGraph();\n";
    oss << "        mg->SetTitle(\"Empirical Mean ToT vs Charge;Charge [e-];Mean ToT [BC]\");\n";
    oss << "        TLegend* leg = new TLegend(0.15, 0.70, 0.55, 0.88);\n";
    oss << "        leg->SetBorderSize(0); leg->SetFillStyle(0);\n";
    oss << "        for (size_t ri = 0; ri < nReg; ++ri) {\n";
    oss << "            auto* g = new TGraphErrors();\n";
    oss << "            g->SetLineColor(colors[ri % 6]);\n";
    oss << "            g->SetMarkerColor(colors[ri % 6]);\n";
    oss << "            g->SetMarkerStyle(20);\n";
    oss << "            g->SetLineWidth(2);\n";
    oss << "            int pt = 0;\n";
    oss << "            for (int k = 0; k < nQ; ++k) {\n";
    oss << "                if (regCnt[ri][k] > 0) {\n";
    oss << "                    double sd = (regCnt[ri][k] > 1) ? std::sqrt(std::max(0.0, regM2[ri][k] / (regCnt[ri][k] - 1))) : 0.0;\n";
    oss << "                    g->SetPoint(pt, uCharges[k], regMean[ri][k]);\n";
    oss << "                    g->SetPointError(pt, 0.0, sd);\n";
    oss << "                    ++pt;\n";
    oss << "                }\n";
    oss << "            }\n";
    oss << "            mg->Add(g, \"PL\");\n";
    oss << "            leg->AddEntry(g, Form(\"%s (mean +/- 1 sigma RMS)\", regions[ri].name.c_str()), \"lp\");\n";
    oss << "        }\n";
    oss << "        mg->Draw(\"A\");\n";
    oss << "        leg->Draw();\n";
    oss << "        cCurves->SaveAs(\"itk_empirical_curves.png\");\n";
    oss << "    }\n\n";

    oss << "    if (nReg > 0 && !validSelQ.empty()) {\n";
    oss << "        TCanvas* cHists = new TCanvas(\"c_hists\", \"Region ToT Distributions\", 1100, 700);\n";
    oss << "        TLegend* hleg = new TLegend(0.60, 0.70, 0.89, 0.88);\n";
    oss << "        hleg->SetBorderSize(0); hleg->SetFillStyle(0);\n";
    oss << "        double hmax = 0.0;\n";
    oss << "        for (size_t ri = 0; ri < nReg; ++ri) hmax = std::max(hmax, regHists[ri][0]->GetMaximum());\n";
    oss << "        for (size_t ri = 0; ri < nReg; ++ri) {\n";
    oss << "            if (ri == 0 && hmax > 0.0) regHists[ri][0]->SetMaximum(hmax * 1.2);\n";
    oss << "            regHists[ri][0]->SetLineColor(colors[ri % 6]); regHists[ri][0]->SetLineWidth(2);\n";
    oss << "            regHists[ri][0]->Draw(ri == 0 ? \"HIST\" : \"HIST SAME\");\n";
    oss << "            hleg->AddEntry(regHists[ri][0], regions[ri].name.c_str(), \"l\");\n";
    oss << "        }\n";
    oss << "        hleg->Draw();\n";
    oss << "        cHists->SaveAs(\"itk_region_hists.png\");\n";
    oss << "    }\n\n";

    oss << "    if (!pinnedPixels.empty()) {\n";
    oss << "        TCanvas* cPix = new TCanvas(\"c_pixels\", \"Pinned Pixel Traces\", 1100, 700);\n";
    oss << "        TMultiGraph* pmg = new TMultiGraph();\n";
    oss << "        pmg->SetTitle(\"Pinned Pixels ToT vs Charge;Charge [e-];ToT [BC]\");\n";
    oss << "        TLegend* pleg = new TLegend(0.15, 0.70, 0.45, 0.88);\n";
    oss << "        pleg->SetBorderSize(0); pleg->SetFillStyle(0);\n";
    oss << "        for (size_t pi = 0; pi < pinnedPixels.size(); ++pi) {\n";
    oss << "            auto* gp = new TGraph();\n";
    oss << "            gp->SetLineColor(colors[pi % 6]); gp->SetMarkerColor(colors[pi % 6]);\n";
    oss << "            gp->SetMarkerStyle(20); gp->SetLineWidth(2);\n";
    oss << "            int pt = 0;\n";
    oss << "            for (int k = 0; k < nQ; ++k) if (std::isfinite(pinCurves[pi][k])) gp->SetPoint(pt++, uCharges[k], pinCurves[pi][k]);\n";
    oss << "            pmg->Add(gp, \"PL\");\n";
    oss << "            pleg->AddEntry(gp, Form(\"Pixel (%d,%d)\", pinnedPixels[pi].first, pinnedPixels[pi].second), \"lp\");\n";
    oss << "        }\n";
    oss << "        pmg->Draw(\"A\"); pleg->Draw();\n";
    oss << "        cPix->SaveAs(\"itk_pinned_pixels.png\");\n";
    oss << "    }\n\n";

    oss << "    for (size_t si = 0; si < chipMaps.size(); ++si) {\n";
    oss << "        TCanvas* cMap = new TCanvas(Form(\"c_map_%zu\", si), \"Chip ToT Map\", 1000, 900);\n";
    oss << "        chipMaps[si]->Draw(\"COLZ\");\n";
    oss << "        cMap->SaveAs(chipMaps.size() == 1 ? \"itk_chip_map.png\" : Form(\"itk_chip_map_q%d.png\", validSelQ[si]));\n";
    oss << "    }\n";
    oss << "    std::cout << \"Empirical ATLAS ITkPixV2 analysis complete.\" << std::endl;\n";
    oss << "}\n";

    return oss.str();
}

// ============================================================================
// File Discovery Utility
// ============================================================================

std::vector<std::string> ITKDataset::discover_root_files(const std::string& app_dir_in) {
    const std::string app_dir = app_dir_in.empty() ? detect_app_dir() : app_dir_in;
    const std::string parent_dir = path_dirname(app_dir);
    const std::string cwd = get_cwd_str();
    const std::string cache_dir = path_join(app_dir, ".itk_cache");

    std::vector<std::string> search_dirs;
    search_dirs.push_back(app_dir);
    search_dirs.push_back(parent_dir);
    search_dirs.push_back(cwd);
    search_dirs.push_back(cache_dir);

    std::vector<std::string> found;
    std::set<std::string> seen;

    for (size_t i = 0; i < search_dirs.size(); ++i) {
        scan_dir_for_ext(search_dirs[i], ".root", found, seen);
    }
    if (found.empty()) {
        for (size_t i = 0; i < search_dirs.size(); ++i) {
            scan_dir_for_ext(search_dirs[i], ".itkbin", found, seen);
        }
    }

    std::sort(found.begin(), found.end(), [&](const std::string& a, const std::string& b) {
        return to_lower_ascii(path_basename(a)) < to_lower_ascii(path_basename(b));
    });

    return found;
}

} // namespace itk
