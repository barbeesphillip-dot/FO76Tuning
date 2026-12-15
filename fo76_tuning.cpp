// FO76 Tuning Recorder - ReShade add-on
// Press F10 in game (or use the button in ReShade's Add-ons tab) to record a
// benchmark. Writes FO76Tuning\report_NN_<label>.txt next to the game with:
//   - frame-time statistics (average FPS, 1% / 0.1% lows, stutters)
//   - GPU load, clocks, temperature, power and VRAM (from the NVIDIA driver's NVML)
//   - game process CPU use
//   - game settings (Fallout 76 / Project76 ini files), ReShade.ini, DLSS file versions
// It only reads data; it changes nothing in the game or in other add-ons.

#define IMGUI_DISABLE_INCLUDE_IMCONFIG_H
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include <windows.h>
#include <dxgi.h>
#include <shlobj.h>
#include <atomic>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" __declspec(dllexport) const char* NAME = "FO76 Tuning Recorder";
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "Records performance and settings to a report (F10) so they can be reviewed for the best settings.";

namespace {

constexpr const char* kVersion = "1.0.0";
HMODULE g_module = nullptr;

// ---------------------------------------------------------------- NVML (loaded at runtime)
struct NvmlUtil { unsigned int gpu, memory; };
struct NvmlMem  { unsigned long long total, free, used; };
using nvmlDevice_t = void*;
struct Nvml {
    HMODULE dll = nullptr;
    nvmlDevice_t dev = nullptr;
    int (*init)() = nullptr;
    int (*handle)(unsigned int, nvmlDevice_t*) = nullptr;
    int (*util)(nvmlDevice_t, NvmlUtil*) = nullptr;
    int (*mem)(nvmlDevice_t, NvmlMem*) = nullptr;
    int (*temp)(nvmlDevice_t, int, unsigned int*) = nullptr;
    int (*power)(nvmlDevice_t, unsigned int*) = nullptr;
    int (*clock)(nvmlDevice_t, int, unsigned int*) = nullptr;
    int (*name)(nvmlDevice_t, char*, unsigned int) = nullptr;
    int (*driver)(char*, unsigned int) = nullptr;
    bool ok = false;

    void Load() {
        if (dll) return;
        wchar_t sys[MAX_PATH] = {};
        GetSystemDirectoryW(sys, MAX_PATH);
        dll = LoadLibraryW((std::wstring(sys) + L"\\nvml.dll").c_str());
        if (!dll) return;
        auto get = [&](const char* n) { return GetProcAddress(dll, n); };
        init   = reinterpret_cast<int (*)()>(get("nvmlInit_v2"));
        handle = reinterpret_cast<int (*)(unsigned int, nvmlDevice_t*)>(get("nvmlDeviceGetHandleByIndex_v2"));
        util   = reinterpret_cast<int (*)(nvmlDevice_t, NvmlUtil*)>(get("nvmlDeviceGetUtilizationRates"));
        mem    = reinterpret_cast<int (*)(nvmlDevice_t, NvmlMem*)>(get("nvmlDeviceGetMemoryInfo"));
        temp   = reinterpret_cast<int (*)(nvmlDevice_t, int, unsigned int*)>(get("nvmlDeviceGetTemperature"));
        power  = reinterpret_cast<int (*)(nvmlDevice_t, unsigned int*)>(get("nvmlDeviceGetPowerUsage"));
        clock  = reinterpret_cast<int (*)(nvmlDevice_t, int, unsigned int*)>(get("nvmlDeviceGetClockInfo"));
        name   = reinterpret_cast<int (*)(nvmlDevice_t, char*, unsigned int)>(get("nvmlDeviceGetName"));
        driver = reinterpret_cast<int (*)(char*, unsigned int)>(get("nvmlSystemGetDriverVersion"));
        ok = init && handle && util && init() == 0 && handle(0, &dev) == 0;
    }
};
Nvml g_nvml;

struct GpuSample { unsigned util, clockMHz, tempC, powerMW; unsigned long long vramUsed; };

// ---------------------------------------------------------------- recording state
std::mutex g_mx;
std::atomic<bool> g_recording{false};
std::vector<double> g_frameMs;
std::vector<GpuSample> g_gpu;
std::thread g_sampler;
LARGE_INTEGER g_qpf{}, g_lastQpc{}, g_startQpc{};
ULONGLONG g_cpuStart = 0;
int g_durationSec = 30;
char g_label[64] = "default";
std::string g_status = "Idle. Press F10 in game or the button below.";
int g_reportNo = 0;
UINT g_bbW = 0, g_bbH = 0;
DXGI_FORMAT g_bbFmt = DXGI_FORMAT_UNKNOWN;
BOOL g_windowed = TRUE;

std::wstring ModuleDir() {
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(g_module, p, MAX_PATH);
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L"\\/"));
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}

ULONGLONG ProcessCpu100ns() {
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    auto v = [](FILETIME f) { return (static_cast<ULONGLONG>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    return v(k) + v(u);
}

void SamplerThread() {
    while (g_recording.load()) {
        if (g_nvml.ok) {
            GpuSample s{};
            NvmlUtil u{}; NvmlMem m{};
            if (g_nvml.util(g_nvml.dev, &u) == 0) s.util = u.gpu;
            if (g_nvml.clock) g_nvml.clock(g_nvml.dev, 0, &s.clockMHz);
            if (g_nvml.temp) g_nvml.temp(g_nvml.dev, 0, &s.tempC);
            if (g_nvml.power) g_nvml.power(g_nvml.dev, &s.powerMW);
            if (g_nvml.mem && g_nvml.mem(g_nvml.dev, &m) == 0) s.vramUsed = m.used;
            std::lock_guard<std::mutex> lk(g_mx);
            g_gpu.push_back(s);
        }
        for (int i = 0; i < 10 && g_recording.load(); ++i) Sleep(50);  // ~2 samples per second
    }
}

void StartRecording() {
    if (g_recording.load()) return;
    g_nvml.Load();
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_frameMs.clear();
        g_frameMs.reserve(static_cast<size_t>(g_durationSec) * 400);
        g_gpu.clear();
    }
    QueryPerformanceFrequency(&g_qpf);
    QueryPerformanceCounter(&g_startQpc);
    g_lastQpc = g_startQpc;
    g_cpuStart = ProcessCpu100ns();
    g_recording = true;
    if (g_sampler.joinable()) g_sampler.join();
    g_sampler = std::thread(SamplerThread);
    g_status = "Recording " + std::to_string(g_durationSec) + " s (" + g_label + ")... keep playing normally.";
    MessageBeep(MB_OK);
}

// ---------------------------------------------------------------- report helpers
std::string ReadFileLimited(const std::wstring& path, size_t limit = 64 * 1024) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return {};
    std::string s(limit, '\0');
    size_t n = fread(s.data(), 1, limit, f);
    fclose(f);
    s.resize(n);
    return s;
}

std::string MaskUser(std::string s) {
    char user[256] = {};
    DWORD n = sizeof(user);
    if (GetEnvironmentVariableA("USERNAME", user, n) && user[0]) {
        const std::string u(user);
        for (size_t p = s.find(u); p != std::string::npos; p = s.find(u, p + 6))
            s.replace(p, u.size(), "<user>");
    }
    return s;
}

std::string FileVersion(const std::wstring& path) {
    DWORD h = 0, sz = GetFileVersionInfoSizeW(path.c_str(), &h);
    if (!sz) return "-";
    std::vector<BYTE> buf(sz);
    if (!GetFileVersionInfoW(path.c_str(), 0, sz, buf.data())) return "-";
    VS_FIXEDFILEINFO* fi = nullptr; UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&fi), &len) || !fi) return "-";
    char v[64];
    snprintf(v, sizeof(v), "%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
             HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
    return v;
}

std::string CpuName() {
    char name[256] = {}; DWORD sz = sizeof(name);
    RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                 "ProcessorNameString", RRF_RT_REG_SZ, nullptr, name, &sz);
    return name;
}

std::string WindowsVersion() {
    using RtlGetVersionFn = LONG (WINAPI*)(OSVERSIONINFOW*);
    auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    OSVERSIONINFOW v{ sizeof(v) };
    if (!fn || fn(&v) != 0) return "unknown";
    char s[64];
    snprintf(s, sizeof(s), "%lu.%lu build %lu", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    return s;
}

double Percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t i = static_cast<size_t>(p / 100.0 * static_cast<double>(v.size() - 1));
    return v[i];
}

void AppendIniFiles(FILE* f, const std::wstring& dir, const wchar_t* pattern) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        fprintf(f, "\n----- %s -----\n", Narrow(fd.cFileName).c_str());
        fputs(MaskUser(ReadFileLimited(dir + L"\\" + fd.cFileName)).c_str(), f);
        fputc('\n', f);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void ListGameFiles(FILE* f, const std::wstring& dir) {
    const wchar_t* patterns[] = { L"*.addon64", L"*.addon", L"nvngx_*.dll", L"sl.*.dll", L"dxgi.dll",
                                  L"d3d11.dll", L"*.asi" };
    for (const wchar_t* pat : patterns) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\" + pat).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            const std::wstring full = dir + L"\\" + fd.cFileName;
            const unsigned long long size = (static_cast<unsigned long long>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            fprintf(f, "  %-34s %10llu KB  version %s\n", Narrow(fd.cFileName).c_str(), size / 1024,
                    FileVersion(full).c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

void WriteReport(double wallSec, ULONGLONG cpu100ns) {
    std::vector<double> ft;
    std::vector<GpuSample> gpu;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        ft = g_frameMs;
        gpu = g_gpu;
    }
    const std::wstring dir = ModuleDir();
    const std::wstring outDir = dir + L"\\FO76Tuning";
    CreateDirectoryW(outDir.c_str(), nullptr);

    std::string safeLabel;
    for (const char* c = g_label; *c; ++c)
        safeLabel += (isalnum(static_cast<unsigned char>(*c)) || *c == '-' || *c == '_') ? *c : '_';
    wchar_t name[160];
    swprintf(name, 160, L"\\report_%02d_%hs.txt", ++g_reportNo, safeLabel.c_str());
    const std::wstring path = outDir + name;
    FILE* f = _wfopen(path.c_str(), L"w");
    if (!f) { g_status = "Could not write the report file."; return; }

    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(f, "FO76 Tuning Recorder %s - report %02d \"%s\"\n", kVersion, g_reportNo, g_label);
    fprintf(f, "Recorded %04u-%02u-%02u %02u:%02u, %.1f s\n\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, wallSec);

    // System
    MEMORYSTATUSEX ms{ sizeof(ms) }; GlobalMemoryStatusEx(&ms);
    fprintf(f, "== System ==\nCPU: %s (%lu logical cores)\nRAM: %.1f GB\nWindows: %s\n", CpuName().c_str(),
            GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), ms.ullTotalPhys / 1073741824.0, WindowsVersion().c_str());
    if (g_nvml.ok) {
        char gname[96] = {}, drv[80] = {};
        if (g_nvml.name) g_nvml.name(g_nvml.dev, gname, sizeof(gname));
        if (g_nvml.driver) g_nvml.driver(drv, sizeof(drv));
        NvmlMem m{}; if (g_nvml.mem) g_nvml.mem(g_nvml.dev, &m);
        fprintf(f, "GPU: %s, driver %s, %.1f GB VRAM\n", gname, drv, m.total / 1073741824.0);
    } else {
        fprintf(f, "GPU: NVML not available (no GPU statistics)\n");
    }
    fprintf(f, "Output: %ux%u, format %d, %s\n\n", g_bbW, g_bbH, static_cast<int>(g_bbFmt),
            g_windowed ? "windowed/borderless" : "exclusive fullscreen");

    // Frame times
    fprintf(f, "== Performance ==\n");
    if (ft.size() < 10) {
        fprintf(f, "Too few frames recorded.\n");
    } else {
        double sum = 0; for (double v : ft) sum += v;
        const double avg = sum / static_cast<double>(ft.size());
        const double med = Percentile(ft, 50), p99 = Percentile(ft, 99), p999 = Percentile(ft, 99.9);
        const double mx = *std::max_element(ft.begin(), ft.end());
        size_t stutters = 0;
        for (double v : ft) if (v > med * 2.5 && v > 20.0) ++stutters;
        double var = 0; for (double v : ft) var += (v - avg) * (v - avg);
        fprintf(f, "Frames: %zu\nAverage FPS: %.1f (%.2f ms)\nMedian frame: %.2f ms\n", ft.size(), 1000.0 / avg, avg, med);
        fprintf(f, "1%% low FPS: %.1f (p99 %.2f ms)\n0.1%% low FPS: %.1f (p99.9 %.2f ms)\n", 1000.0 / p99, p99, 1000.0 / p999, p999);
        fprintf(f, "Worst frame: %.1f ms\nStutters (>2.5x median and >20 ms): %zu (%.2f per minute)\n", mx, stutters,
                stutters * 60.0 / std::max(wallSec, 1.0));
        fprintf(f, "Frame-time std dev: %.2f ms\n", sqrt(var / static_cast<double>(ft.size())));
    }
    const double cores = static_cast<double>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    const double cpuSec = cpu100ns / 1e7;
    fprintf(f, "Game CPU use: %.0f%% of whole CPU (%.2f cores busy on average)\n", 100.0 * cpuSec / (wallSec * cores),
            cpuSec / wallSec);
    if (!gpu.empty()) {
        double u = 0, c = 0, p = 0; unsigned umin = 100, umax = 0, tmax = 0; unsigned long long vmax = 0;
        for (const GpuSample& s : gpu) {
            u += s.util; c += s.clockMHz; p += s.powerMW;
            umin = std::min(umin, s.util); umax = std::max(umax, s.util);
            tmax = std::max(tmax, s.tempC); vmax = std::max(vmax, s.vramUsed);
        }
        const double n = static_cast<double>(gpu.size());
        fprintf(f, "GPU load: avg %.0f%% (min %u%%, max %u%%)\nGPU clock: avg %.0f MHz\nGPU temp: max %u C\n",
                u / n, umin, umax, c / n, tmax);
        fprintf(f, "GPU power: avg %.0f W\nVRAM used: max %.2f GB (whole system)\n", p / n / 1000.0, vmax / 1073741824.0);
        fprintf(f, "Bottleneck hint: %s\n", (u / n) >= 90 ? "GPU-bound (GPU near full load)"
                                         : (u / n) >= 70 ? "mixed" : "CPU/engine-bound (GPU waiting)");
    }

    // Files and settings
    fprintf(f, "\n== Files next to the game ==\n");
    ListGameFiles(f, dir);
    fprintf(f, "\n== ReShade settings ==");
    fputs(("\n" + MaskUser(ReadFileLimited(dir + L"\\ReShade.ini"))).c_str(), f);

    PWSTR docs = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs) {
        const std::wstring myGames = std::wstring(docs) + L"\\My Games\\Fallout 76";
        CoTaskMemFree(docs);
        fprintf(f, "\n== Game settings (Documents\\My Games\\Fallout 76) ==");
        AppendIniFiles(f, myGames, L"Project76*.ini");
        AppendIniFiles(f, myGames, L"Fallout76*.ini");
    }
    fclose(f);
    g_status = "Saved: FO76Tuning\\" + Narrow(name + 1) + " - send this file.";
}

void StopRecording() {
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    const double wall = static_cast<double>(now.QuadPart - g_startQpc.QuadPart) / static_cast<double>(g_qpf.QuadPart);
    const ULONGLONG cpu = ProcessCpu100ns() - g_cpuStart;
    g_recording = false;
    if (g_sampler.joinable()) g_sampler.join();
    MessageBeep(MB_ICONASTERISK);
    WriteReport(wall, cpu);
}

// ---------------------------------------------------------------- ReShade callbacks
void OnReshadePresent(reshade::api::effect_runtime* runtime) {
    if (runtime->is_key_pressed(VK_F10)) {
        if (g_recording.load()) StopRecording();
        else StartRecording();
    }
    if (!g_bbW) {
        auto* sc = reinterpret_cast<IDXGISwapChain*>(runtime->get_native());
        DXGI_SWAP_CHAIN_DESC d{};
        if (sc && SUCCEEDED(sc->GetDesc(&d))) {
            g_bbW = d.BufferDesc.Width; g_bbH = d.BufferDesc.Height;
            g_bbFmt = d.BufferDesc.Format; g_windowed = d.Windowed;
        }
    }
    if (!g_recording.load()) return;

    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    const double ms = 1000.0 * static_cast<double>(now.QuadPart - g_lastQpc.QuadPart) / static_cast<double>(g_qpf.QuadPart);
    g_lastQpc = now;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (ms > 0.0) g_frameMs.push_back(ms);
    }
    const double elapsed = static_cast<double>(now.QuadPart - g_startQpc.QuadPart) / static_cast<double>(g_qpf.QuadPart);
    if (elapsed >= g_durationSec) StopRecording();
}

void OnResize(reshade::api::effect_runtime*) { g_bbW = 0; }

void DrawSettings(reshade::api::effect_runtime*) {
    ImGui::TextWrapped("Records performance and settings to a report you can send for tuning advice.");
    ImGui::InputText("Label", g_label, sizeof(g_label));
    ImGui::SliderInt("Seconds", &g_durationSec, 10, 120);
    if (g_recording.load()) {
        if (ImGui::Button("Stop now")) StopRecording();
    } else if (ImGui::Button("Start recording (F10)")) {
        StartRecording();
    }
    ImGui::TextWrapped("%s", g_status.c_str());
}

} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        g_module = module;
        if (!reshade::register_addon(module)) return FALSE;
        reshade::register_event<reshade::addon_event::reshade_present>(&OnReshadePresent);
        reshade::register_event<reshade::addon_event::reshade_reloaded_effects>(&OnResize);
        reshade::register_overlay(nullptr, &DrawSettings);
        break;
    case DLL_PROCESS_DETACH:
        g_recording = false;
        if (g_sampler.joinable()) g_sampler.detach();
        reshade::unregister_addon(module);
        break;
    }
    return TRUE;
}
