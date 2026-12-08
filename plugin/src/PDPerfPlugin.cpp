// RE2 DLSS backend
//
// A from-scratch implementation of the PDPerfPlugin.dll interface that REFramework's
// TemporalUpscaler loads (dependencies/pd-perfmod/include/PDPerfPlugin.h), backed by
// NVIDIA DLSS Super Resolution through the NGX SDK (D3D12 only).
//
// TemporalUpscaler does the engine side: it lowers the game's render resolution, jitters the
// projection, finds the scene color / depth / motion vectors and copies our output texture to the
// back buffer. This DLL only runs DLSS on those inputs.
//
// Contract with TemporalUpscaler (read from its source, D3D12 path):
//   * SetupDirectX(ID3D12CommandQueue*, D3D12) once, on the game's present queue.
//   * InitUpscaler() returns an ID3D12Resource* of back-buffer size and format, which must be in
//     D3D12_RESOURCE_STATE_UNORDERED_ACCESS whenever TemporalUpscaler records its copy.
//   * EvaluateUpscaler() is called during Present, before TemporalUpscaler executes its copy on the
//     same queue, so submitting our work to that queue first orders it before the copy.
//
// Exports TemporalUpscaler looks up with GetProcAddress (not in PDPerfPlugin.h):
//   * EvaluateUpscalerInCommandList() records DLSS into a command list of the game, into
//     UpscaleParams::destination. TemporalUpscaler calls it while the game builds its frame, right
//     before the UI is drawn, so DLSS only ever sees the 3D scene. It never waits for the GPU.
//   * ServiceUpscalers() is called once per frame at Present: feature re-creation a game command
//     list asked for, and releasing features that game command lists may still have referenced.
//   * SetPresetOverride() sets the DLSS model preset chosen in REFramework's menu.
//
// UpscaleParams::sharpness (0..1, the menu's sharpness slider) adds a contrast-adaptive sharpening
// pass after DLSS, which has none of its own since 3.7 (sharpen.hlsl).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <PDPerfPlugin.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>

#include <sharpen_cs.h> // kSharpenCs: sharpen.hlsl, compiled by the build

using Microsoft::WRL::ComPtr;

namespace {

constexpr const char* kBackendName = "RE2 DLSS backend 1.0 (NGX SDK 310.9.16)";

// NGX requires a GUID-like project id for engines without an NVIDIA-issued application id.
constexpr const char* kProjectId = "6f2c1a9e-4b7d-4c3a-9e15-2d8b7f0a5c61";

// Values TemporalUpscaler passes for the graphics API, upscale method and quality level
// (the commented enums at the top of PDPerfPlugin.h).
enum class GraphicsApi : int { D3D11 = 0, D3D12 = 1, Vulkan = 2 };
enum class UpscaleMethod : int { DLSS = 0, FSR2 = 1, XeSS = 2 };
enum class QualityLevel : int { Performance = 0, Balanced = 1, Quality = 2, UltraPerformance = 3 };

// What PDPerfPlugin.ini may force instead of the quality chosen in REFramework's menu.
enum class QualityOverride { None, DLAA, Quality, Balanced, Performance, UltraPerformance };

struct Config {
    unsigned int preset{NVSDK_NGX_DLSS_Hint_Render_Preset_Default};
    QualityOverride quality_override{QualityOverride::None};
    float render_scale{0.0f}; // 0 = the ratio DLSS recommends for the quality mode
    bool auto_exposure{false};
    float jitter_sign_x{1.0f};
    float jitter_sign_y{1.0f};
    float motion_scale_mul_x{1.0f};
    float motion_scale_mul_y{1.0f};
    bool verbose{false};
    bool ngx_logging{false};
};

struct Feature {
    NVSDK_NGX_Handle* handle{nullptr};
    NVSDK_NGX_Parameter* params{nullptr};
    ComPtr<ID3D12Resource> output{};
    uint32_t display_w{0};
    uint32_t display_h{0};
    uint32_t render_w{0}; // what GetRenderWidth/Height report to TemporalUpscaler
    uint32_t render_h{0};
    uint32_t create_w{0}; // input size the NGX feature was created with
    uint32_t create_h{0};
    uint32_t wanted_w{0}; // input size a game command list asked for, created at the next ServiceUpscalers()
    uint32_t wanted_h{0};
    uint32_t recreations{0};
    bool dynamic{false}; // created at display size because the render size kept changing
    NVSDK_NGX_PerfQuality_Value quality{NVSDK_NGX_PerfQuality_Value_Balanced};
    NVSDK_NGX_PerfQuality_Value create_quality{NVSDK_NGX_PerfQuality_Value_Balanced};
    int create_flags{0};
    float mv_scale_x{1.0f};
    float mv_scale_y{1.0f};
    uint64_t evaluations{0};
    uint32_t failures{0};
    std::chrono::steady_clock::time_point last_evaluate{};
    ComPtr<ID3D12Resource> sharpen_input{}; // what DLSS writes into while its output gets sharpened
    bool sharpening{false};
};

constexpr size_t kAllocators = 4;

struct Gpu {
    ComPtr<ID3D12Device> device{};
    ComPtr<ID3D12CommandQueue> queue{};
    D3D12_COMMAND_LIST_TYPE type{D3D12_COMMAND_LIST_TYPE_DIRECT};
    std::array<ComPtr<ID3D12CommandAllocator>, kAllocators> allocators{};
    std::array<UINT64, kAllocators> allocator_fence{};
    size_t current{0};
    ComPtr<ID3D12GraphicsCommandList> list{};
    bool recording{false};
    ComPtr<ID3D12Fence> fence{};
    UINT64 last_signaled{0};
    HANDLE event{nullptr};
};

std::recursive_mutex g_mutex{};
std::mutex g_log_mutex{};
FILE* g_log_file{nullptr};
void (*g_log_delegate)(char* message, int size){nullptr};

Config g_cfg{};
Gpu g_gpu{};
bool g_ngx_attempted{false};
bool g_ngx_ready{false};
bool g_dlss_available{false};
bool g_debug{false};
NVSDK_NGX_Parameter* g_caps{nullptr};
std::unordered_map<int, Feature> g_features{};
uint32_t g_last_render_w{0};
uint32_t g_last_render_h{0};
std::optional<unsigned int> g_preset_override{}; // set from REFramework's menu, wins over PDPerfPlugin.ini

// A feature replaced or released while command lists of the game that evaluate it may not have run
// yet (they are recorded ahead of their submission). Released only after it has been unused for a
// while and the queue finished everything submitted before the release.
struct RetiredFeature {
    NVSDK_NGX_Handle* handle{nullptr};
    NVSDK_NGX_Parameter* params{nullptr};
    ComPtr<ID3D12Resource> output{};
    std::chrono::steady_clock::time_point retired_at{};
};

constexpr auto kRetireDelay = std::chrono::milliseconds(1000);
std::vector<RetiredFeature> g_retired{};

std::wstring g_module_dir{};
std::wstring g_exe_dir{};

std::wstring dir_of(const wchar_t* path) {
    std::wstring p{path};
    const auto slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring{L"."} : p.substr(0, slash);
}

void init_paths() {
    if (!g_module_dir.empty()) {
        return;
    }

    wchar_t buffer[MAX_PATH * 4]{};
    HMODULE self{};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&init_paths), &self);
    GetModuleFileNameW(self, buffer, (DWORD)std::size(buffer));
    g_module_dir = dir_of(buffer);

    GetModuleFileNameW(nullptr, buffer, (DWORD)std::size(buffer));
    g_exe_dir = dir_of(buffer);
}

void write_log(bool to_delegate, const char* fmt, ...) {
    char message[2048]{};
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    {
        std::scoped_lock _{g_log_mutex};

        if (g_log_file == nullptr) {
            init_paths();
            const auto path = g_module_dir + L"\\PDPerfPlugin_DLSS.log";
            g_log_file = _wfsopen(path.c_str(), L"w", _SH_DENYWR);
        }

        if (g_log_file != nullptr) {
            SYSTEMTIME t{};
            GetLocalTime(&t);
            fprintf(g_log_file, "%02d:%02d:%02d.%03d  %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, message);
            fflush(g_log_file);
        }
    }

    if (to_delegate && g_log_delegate != nullptr) {
        g_log_delegate(message, (int)strlen(message));
    }
}

#define LOG(...) write_log(true, __VA_ARGS__)
#define LOG_FILE(...) write_log(false, __VA_ARGS__)

void NVSDK_CONV ngx_log_callback(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
    if (message == nullptr) {
        return;
    }

    std::string line{message};

    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.pop_back();
    }

    write_log(false, "[NGX] %s", line.c_str());
}

std::wstring ini_string(const wchar_t* key, const wchar_t* fallback) {
    const auto path = g_module_dir + L"\\PDPerfPlugin.ini";
    wchar_t buffer[256]{};
    GetPrivateProfileStringW(L"DLSS", key, fallback, buffer, (DWORD)std::size(buffer), path.c_str());

    std::wstring value{buffer};
    // Allow trailing comments after the value: "K ; comment"
    if (const auto c = value.find_first_of(L";#"); c != std::wstring::npos) {
        value.resize(c);
    }
    while (!value.empty() && iswspace(value.back())) {
        value.pop_back();
    }
    while (!value.empty() && iswspace(value.front())) {
        value.erase(value.begin());
    }

    for (auto& ch : value) {
        ch = (wchar_t)towlower(ch);
    }

    return value;
}

float ini_float(const wchar_t* key, float fallback) {
    const auto value = ini_string(key, L"");

    if (value.empty()) {
        return fallback;
    }

    wchar_t* end{};
    const auto parsed = wcstof(value.c_str(), &end);
    return end == value.c_str() ? fallback : parsed;
}

bool ini_bool(const wchar_t* key, bool fallback) {
    const auto value = ini_string(key, L"");

    if (value.empty()) {
        return fallback;
    }

    return value == L"1" || value == L"true" || value == L"yes" || value == L"on";
}

void load_config() {
    init_paths();

    Config cfg{};

    const auto preset = ini_string(L"Preset", L"default");

    if (preset == L"j") {
        cfg.preset = NVSDK_NGX_DLSS_Hint_Render_Preset_J;
    } else if (preset == L"k") {
        cfg.preset = NVSDK_NGX_DLSS_Hint_Render_Preset_K;
    } else if (preset == L"l") {
        cfg.preset = NVSDK_NGX_DLSS_Hint_Render_Preset_L;
    } else if (preset == L"m") {
        cfg.preset = NVSDK_NGX_DLSS_Hint_Render_Preset_M;
    } else {
        cfg.preset = NVSDK_NGX_DLSS_Hint_Render_Preset_Default;
    }

    if (g_preset_override.has_value()) {
        cfg.preset = *g_preset_override;
    }

    const auto quality = ini_string(L"QualityOverride", L"none");

    if (quality == L"dlaa") {
        cfg.quality_override = QualityOverride::DLAA;
    } else if (quality == L"quality") {
        cfg.quality_override = QualityOverride::Quality;
    } else if (quality == L"balanced") {
        cfg.quality_override = QualityOverride::Balanced;
    } else if (quality == L"performance") {
        cfg.quality_override = QualityOverride::Performance;
    } else if (quality == L"ultra_performance" || quality == L"ultraperformance") {
        cfg.quality_override = QualityOverride::UltraPerformance;
    } else {
        cfg.quality_override = QualityOverride::None;
    }

    cfg.render_scale = std::clamp(ini_float(L"RenderScale", 0.0f), 0.0f, 1.0f);
    cfg.auto_exposure = ini_bool(L"AutoExposure", false);
    cfg.jitter_sign_x = ini_float(L"JitterSignX", 1.0f) < 0.0f ? -1.0f : 1.0f;
    cfg.jitter_sign_y = ini_float(L"JitterSignY", 1.0f) < 0.0f ? -1.0f : 1.0f;
    cfg.motion_scale_mul_x = ini_float(L"MotionScaleMultiplierX", 1.0f);
    cfg.motion_scale_mul_y = ini_float(L"MotionScaleMultiplierY", 1.0f);
    cfg.verbose = ini_bool(L"Verbose", false);
    cfg.ngx_logging = ini_bool(L"NGXLogging", false);

    g_cfg = cfg;

    static const char* preset_names[] = {"default", "?", "?", "?", "?", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O"};
    static const char* override_names[] = {"none", "dlaa", "quality", "balanced", "performance", "ultra_performance"};

    LOG_FILE("config: Preset=%s QualityOverride=%s RenderScale=%.3f AutoExposure=%d JitterSign=%.0f,%.0f MotionScaleMultiplier=%.3f,%.3f Verbose=%d NGXLogging=%d",
             g_cfg.preset < std::size(preset_names) ? preset_names[g_cfg.preset] : "?",
             override_names[(int)g_cfg.quality_override], g_cfg.render_scale, g_cfg.auto_exposure ? 1 : 0,
             g_cfg.jitter_sign_x, g_cfg.jitter_sign_y, g_cfg.motion_scale_mul_x, g_cfg.motion_scale_mul_y,
             g_cfg.verbose ? 1 : 0, g_cfg.ngx_logging ? 1 : 0);
}

const char* quality_name(NVSDK_NGX_PerfQuality_Value q) {
    switch (q) {
    case NVSDK_NGX_PerfQuality_Value_MaxPerf: return "Performance";
    case NVSDK_NGX_PerfQuality_Value_Balanced: return "Balanced";
    case NVSDK_NGX_PerfQuality_Value_MaxQuality: return "Quality";
    case NVSDK_NGX_PerfQuality_Value_UltraPerformance: return "Ultra Performance";
    case NVSDK_NGX_PerfQuality_Value_UltraQuality: return "Ultra Quality";
    case NVSDK_NGX_PerfQuality_Value_DLAA: return "DLAA";
    default: return "?";
    }
}

NVSDK_NGX_PerfQuality_Value pick_quality(int requested) {
    switch (g_cfg.quality_override) {
    case QualityOverride::DLAA: return NVSDK_NGX_PerfQuality_Value_DLAA;
    case QualityOverride::Quality: return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    case QualityOverride::Balanced: return NVSDK_NGX_PerfQuality_Value_Balanced;
    case QualityOverride::Performance: return NVSDK_NGX_PerfQuality_Value_MaxPerf;
    case QualityOverride::UltraPerformance: return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    case QualityOverride::None: break;
    }

    switch ((QualityLevel)requested) {
    case QualityLevel::Performance: return NVSDK_NGX_PerfQuality_Value_MaxPerf;
    case QualityLevel::Balanced: return NVSDK_NGX_PerfQuality_Value_Balanced;
    case QualityLevel::Quality: return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    case QualityLevel::UltraPerformance: return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    default: return NVSDK_NGX_PerfQuality_Value_Balanced;
    }
}

// ---------------------------------------------------------------------------------------------
// Command submission on the game's queue
// ---------------------------------------------------------------------------------------------

bool gpu_wait(UINT64 value, DWORD timeout_ms) {
    if (value == 0 || g_gpu.fence == nullptr || g_gpu.fence->GetCompletedValue() >= value) {
        return true;
    }

    if (FAILED(g_gpu.fence->SetEventOnCompletion(value, g_gpu.event))) {
        return false;
    }

    if (WaitForSingleObject(g_gpu.event, timeout_ms) != WAIT_OBJECT_0) {
        LOG("GPU wait for fence %llu timed out after %lu ms", (unsigned long long)value, timeout_ms);
        return false;
    }

    return true;
}

bool gpu_setup(ID3D12CommandQueue* queue) {
    g_gpu.queue = queue;

    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&g_gpu.device))) || g_gpu.device == nullptr) {
        LOG("Could not get the D3D12 device from the command queue");
        return false;
    }

    g_gpu.type = queue->GetDesc().Type;

    for (auto& allocator : g_gpu.allocators) {
        if (FAILED(g_gpu.device->CreateCommandAllocator(g_gpu.type, IID_PPV_ARGS(&allocator)))) {
            LOG("CreateCommandAllocator failed");
            return false;
        }
    }

    if (FAILED(g_gpu.device->CreateCommandList(0, g_gpu.type, g_gpu.allocators[0].Get(), nullptr, IID_PPV_ARGS(&g_gpu.list)))) {
        LOG("CreateCommandList failed");
        return false;
    }

    g_gpu.list->Close();
    g_gpu.list->SetName(L"RE2 DLSS backend");

    if (FAILED(g_gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_gpu.fence)))) {
        LOG("CreateFence failed");
        return false;
    }

    g_gpu.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return g_gpu.event != nullptr;
}

ID3D12GraphicsCommandList* gpu_begin() {
    if (g_gpu.recording) {
        return g_gpu.list.Get();
    }

    auto& allocator = g_gpu.allocators[g_gpu.current];

    if (!gpu_wait(g_gpu.allocator_fence[g_gpu.current], 5000)) {
        return nullptr;
    }

    if (FAILED(allocator->Reset()) || FAILED(g_gpu.list->Reset(allocator.Get(), nullptr))) {
        LOG("Could not reset the command list");
        return nullptr;
    }

    g_gpu.recording = true;
    return g_gpu.list.Get();
}

void gpu_submit() {
    if (!g_gpu.recording) {
        return;
    }

    g_gpu.recording = false;

    if (FAILED(g_gpu.list->Close())) {
        LOG("Closing the command list failed");
        return;
    }

    ID3D12CommandList* lists[] = {g_gpu.list.Get()};
    g_gpu.queue->ExecuteCommandLists(1, lists);
    g_gpu.queue->Signal(g_gpu.fence.Get(), ++g_gpu.last_signaled);
    g_gpu.allocator_fence[g_gpu.current] = g_gpu.last_signaled;
    g_gpu.current = (g_gpu.current + 1) % kAllocators;
}

void gpu_wait_idle() {
    gpu_submit();
    gpu_wait(g_gpu.last_signaled, 5000);
}

void retire_feature(NVSDK_NGX_Handle* handle, NVSDK_NGX_Parameter* params, ComPtr<ID3D12Resource> output) {
    if (handle == nullptr && params == nullptr && output == nullptr) {
        return;
    }

    g_retired.push_back({handle, params, std::move(output), std::chrono::steady_clock::now()});
}

// Only from Present or the game's setup calls: it waits for the queue, which must never happen on a
// thread that is building one of the game's command lists.
void collect_retired_features(bool everything) {
    if (g_retired.empty() || g_gpu.queue == nullptr) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    const auto due = [&](const RetiredFeature& r) { return everything || now - r.retired_at >= kRetireDelay; };

    if (std::none_of(g_retired.begin(), g_retired.end(), due)) {
        return;
    }

    // Everything submitted so far, the game's lists included, must be done with these features.
    gpu_submit();
    g_gpu.queue->Signal(g_gpu.fence.Get(), ++g_gpu.last_signaled);

    if (!gpu_wait(g_gpu.last_signaled, 5000)) {
        return; // keep them rather than free memory the GPU may still use
    }

    for (auto it = g_retired.begin(); it != g_retired.end();) {
        if (!due(*it)) {
            ++it;
            continue;
        }

        if (it->handle != nullptr) {
            NVSDK_NGX_D3D12_ReleaseFeature(it->handle);
        }

        if (it->params != nullptr) {
            NVSDK_NGX_D3D12_DestroyParameters(it->params);
        }

        it = g_retired.erase(it);
    }
}

// ---------------------------------------------------------------------------------------------
// Sharpening: with a sharpness above 0, DLSS writes into an intermediate texture and a compute
// pass (sharpen.hlsl) writes the sharpened result into the output.
// ---------------------------------------------------------------------------------------------

// How sharpen.hlsl treats the values of a texture format (its g_space)
enum class SharpenSpace : uint32_t { Encoded = 0, Linear = 1 };

// sharpen.hlsl's root constants (cbuffer Constants)
struct SharpenConstants {
    float weight;
    uint32_t width;
    uint32_t height;
    SharpenSpace space;
};

static_assert(sizeof(SharpenConstants) == 4 * sizeof(uint32_t));

enum class SharpenRootParameter : UINT { Constants = 0, Views = 1 };

// Descriptor pairs (input SRV, output UAV) used in turn. A pair must not be rewritten before the GPU
// ran the command list that uses it; the game is at most a few frames ahead of the GPU.
constexpr UINT kSharpenDescriptorPairs = 64;

struct Sharpener {
    ComPtr<ID3D12RootSignature> root_signature{};
    ComPtr<ID3D12PipelineState> pipeline{};
    ComPtr<ID3D12DescriptorHeap> heap{};
    UINT increment{0};
    UINT next_pair{0};
    bool ready{false};
    bool reported_format{false};
};

Sharpener g_sharpener{};

void sharpener_setup() {
    auto& s = g_sharpener;

    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; // t0: what DLSS wrote
    ranges[0].NumDescriptors = 1;
    ranges[0].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; // u0: the output
    ranges[1].NumDescriptors = 1;
    ranges[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER parameters[2]{};
    auto& constants = parameters[(UINT)SharpenRootParameter::Constants];
    constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    constants.Constants.Num32BitValues = sizeof(SharpenConstants) / sizeof(uint32_t);
    constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    auto& views = parameters[(UINT)SharpenRootParameter::Views];
    views.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    views.DescriptorTable.NumDescriptorRanges = (UINT)std::size(ranges);
    views.DescriptorTable.pDescriptorRanges = ranges;
    views.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = (UINT)std::size(parameters);
    desc.pParameters = parameters;

    ComPtr<ID3DBlob> blob{};
    ComPtr<ID3DBlob> error{};
    auto hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);

    if (SUCCEEDED(hr)) {
        hr = g_gpu.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&s.root_signature));
    }

    if (FAILED(hr)) {
        LOG("Sharpening is unavailable: creating its root signature failed (0x%08X)", (unsigned)hr);
        return;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = s.root_signature.Get();
    pipeline.CS = {kSharpenCs, sizeof(kSharpenCs)};
    hr = g_gpu.device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&s.pipeline));

    if (FAILED(hr)) {
        LOG("Sharpening is unavailable: creating its pipeline failed (0x%08X)", (unsigned)hr);
        return;
    }

    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = kSharpenDescriptorPairs * 2;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = g_gpu.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&s.heap));

    if (FAILED(hr)) {
        LOG("Sharpening is unavailable: creating its descriptor heap failed (0x%08X)", (unsigned)hr);
        return;
    }

    s.increment = g_gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    s.ready = true;
}

// Output formats the pass handles (RE2's is R11G11B10_FLOAT); any other output stays unsharpened.
std::optional<SharpenSpace> sharpen_space(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return SharpenSpace::Linear;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return SharpenSpace::Encoded;
    default:
        return std::nullopt;
    }
}

// The texture DLSS writes into when `output` gets sharpened: same size and format, created on first use.
ID3D12Resource* sharpen_input_for(Feature& feature, ID3D12Resource* output) {
    const auto out_desc = output->GetDesc();

    if (feature.sharpen_input != nullptr) {
        const auto desc = feature.sharpen_input->GetDesc();

        if (desc.Width == out_desc.Width && desc.Height == out_desc.Height && desc.Format == out_desc.Format) {
            return feature.sharpen_input.Get();
        }

        retire_feature(nullptr, nullptr, std::move(feature.sharpen_input));
    }

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = out_desc.Width;
    desc.Height = out_desc.Height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = out_desc.Format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    // UNORDERED_ACCESS whenever DLSS writes it, like any DLSS output
    const auto hr = g_gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                          nullptr, IID_PPV_ARGS(&feature.sharpen_input));

    if (FAILED(hr) || feature.sharpen_input == nullptr) {
        if (feature.failures++ < 5) {
            LOG("Sharpening: creating the %llux%u texture DLSS writes into failed (0x%08X)", (unsigned long long)desc.Width, desc.Height,
                (unsigned)hr);
        }

        feature.sharpen_input = nullptr;
        return nullptr;
    }

    feature.sharpen_input->SetName(L"RE2 DLSS output before sharpening");
    return feature.sharpen_input.Get();
}

// Records the pass from `input` (written by DLSS) into `output`, both in UNORDERED_ACCESS before and
// after. Sets its own descriptor heap, compute root signature and pipeline state on the list, as DLSS does.
void record_sharpening(ID3D12GraphicsCommandList* list, ID3D12Resource* input, ID3D12Resource* output, SharpenSpace space, float strength) {
    auto& s = g_sharpener;
    const auto desc = output->GetDesc();
    const auto pair = s.next_pair++ % kSharpenDescriptorPairs;

    auto cpu = s.heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = s.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)pair * 2 * s.increment;
    gpu.ptr += (UINT64)pair * 2 * s.increment;

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = desc.Format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_gpu.device->CreateShaderResourceView(input, &srv, cpu);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = desc.Format;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    cpu.ptr += s.increment;
    g_gpu.device->CreateUnorderedAccessView(output, nullptr, &uav, cpu);

    D3D12_RESOURCE_BARRIER to_read{};
    to_read.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_read.Transition.pResource = input;
    to_read.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_read.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    to_read.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    list->ResourceBarrier(1, &to_read);

    ID3D12DescriptorHeap* heaps[] = {s.heap.Get()};
    list->SetDescriptorHeaps((UINT)std::size(heaps), heaps);
    list->SetComputeRootSignature(s.root_signature.Get());
    list->SetPipelineState(s.pipeline.Get());

    // Each neighbour weighs -strength / (1 + 4 * strength): in a flat area the pixel becomes
    // e + 4 * strength * (e - mean of the 4 neighbours). At strength 1 that is -0.2, CAS's strongest.
    const SharpenConstants constants{-strength / (1.0f + 4.0f * strength), (uint32_t)desc.Width, desc.Height, space};
    list->SetComputeRoot32BitConstants((UINT)SharpenRootParameter::Constants, sizeof(constants) / sizeof(uint32_t), &constants, 0);
    list->SetComputeRootDescriptorTable((UINT)SharpenRootParameter::Views, gpu);
    list->Dispatch(((UINT)desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);

    D3D12_RESOURCE_BARRIER after[2]{};
    after[0] = to_read; // back to UNORDERED_ACCESS for DLSS's next frame
    after[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    after[0].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    after[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; // the pass's writes finish before the output is used
    after[1].UAV.pResource = output;
    list->ResourceBarrier((UINT)std::size(after), after);
}

// ---------------------------------------------------------------------------------------------
// NGX
// ---------------------------------------------------------------------------------------------

bool ngx_setup() {
    if (g_ngx_attempted) {
        return g_ngx_ready;
    }

    g_ngx_attempted = true;

    const wchar_t* paths[] = {g_exe_dir.c_str(), g_module_dir.c_str()};

    NVSDK_NGX_FeatureCommonInfo info{};
    info.PathListInfo.Path = paths;
    info.PathListInfo.Length = (unsigned int)std::size(paths);
    info.LoggingInfo.LoggingCallback = &ngx_log_callback;
    info.LoggingInfo.MinimumLoggingLevel = g_cfg.ngx_logging ? NVSDK_NGX_LOGGING_LEVEL_ON : NVSDK_NGX_LOGGING_LEVEL_OFF;
    info.LoggingInfo.DisableOtherLoggingSinks = true;

    auto result = NVSDK_NGX_D3D12_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "RE Engine (RE2)",
                                                      g_module_dir.c_str(), g_gpu.device.Get(), &info);

    if (NVSDK_NGX_FAILED(result)) {
        LOG("NGX init failed: 0x%08X (no NVIDIA RTX GPU, or the driver is too old)", (unsigned)result);
        return false;
    }

    result = NVSDK_NGX_D3D12_GetCapabilityParameters(&g_caps);

    if (NVSDK_NGX_FAILED(result) || g_caps == nullptr) {
        LOG("NGX GetCapabilityParameters failed: 0x%08X", (unsigned)result);
        return false;
    }

    int needs_updated_driver = 0;
    unsigned int min_major = 0;
    unsigned int min_minor = 0;
    NVSDK_NGX_Parameter_GetI(g_caps, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needs_updated_driver);
    NVSDK_NGX_Parameter_GetUI(g_caps, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &min_major);
    NVSDK_NGX_Parameter_GetUI(g_caps, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &min_minor);

    if (needs_updated_driver != 0) {
        LOG("DLSS needs a newer NVIDIA driver (at least %u.%u)", min_major, min_minor);
    }

    int available = 0;
    NVSDK_NGX_Parameter_GetI(g_caps, NVSDK_NGX_Parameter_SuperSampling_Available, &available);

    if (available == 0) {
        int init_result = 0;
        NVSDK_NGX_Parameter_GetI(g_caps, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &init_result);
        LOG("DLSS Super Resolution is not available on this system (FeatureInitResult 0x%08X)", (unsigned)init_result);
        return false;
    }

    g_ngx_ready = true;
    g_dlss_available = true;
    LOG("NGX initialised, DLSS Super Resolution is available");
    return true;
}

// Quality mode to create the feature with for a given input size: the requested mode when the
// input is the size we asked TemporalUpscaler to render at, otherwise the mode matching the ratio
// (REFramework's "Use Native Res (DLAA)" renders at display size - 1 without asking us).
NVSDK_NGX_PerfQuality_Value quality_for_size(const Feature& feature, uint32_t w, uint32_t h) {
    if (w == feature.render_w && h == feature.render_h) {
        return feature.quality;
    }

    const auto ratio = (float)w / (float)feature.display_w;

    if (ratio >= 0.9f) {
        return NVSDK_NGX_PerfQuality_Value_DLAA;
    }
    if (ratio >= 0.62f) {
        return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    }
    if (ratio >= 0.54f) {
        return NVSDK_NGX_PerfQuality_Value_Balanced;
    }
    if (ratio >= 0.4f) {
        return NVSDK_NGX_PerfQuality_Value_MaxPerf;
    }
    return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
}

// (Re)creates the NGX DLSS feature of `feature` for an input of in_w x in_h. Games with built-in
// DLSS create it at their render size, so tools that hook NGX see the usual contract.
bool create_ngx_feature(Feature& feature, uint32_t in_w, uint32_t in_h, NVSDK_NGX_PerfQuality_Value quality) {
    if (feature.handle != nullptr) {
        retire_feature(feature.handle, nullptr, nullptr);
        feature.handle = nullptr;
    }

    if (feature.params == nullptr) {
        const auto result = NVSDK_NGX_D3D12_AllocateParameters(&feature.params);

        if (NVSDK_NGX_FAILED(result) || feature.params == nullptr) {
            LOG("NVSDK_NGX_D3D12_AllocateParameters failed (0x%08X)", (unsigned)result);
            feature.params = nullptr;
            return false;
        }
    }

    // Preset hints for every mode; 0 (default) lets DLSS pick its recommended model per mode.
    NVSDK_NGX_Parameter_SetUI(feature.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, g_cfg.preset);
    NVSDK_NGX_Parameter_SetUI(feature.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, g_cfg.preset);
    NVSDK_NGX_Parameter_SetUI(feature.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, g_cfg.preset);
    NVSDK_NGX_Parameter_SetUI(feature.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, g_cfg.preset);
    NVSDK_NGX_Parameter_SetUI(feature.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, g_cfg.preset);
    NVSDK_NGX_Parameter_SetUI(feature.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, g_cfg.preset);

    NVSDK_NGX_DLSS_Create_Params create{};
    create.Feature.InWidth = in_w;
    create.Feature.InHeight = in_h;
    create.Feature.InTargetWidth = feature.display_w;
    create.Feature.InTargetHeight = feature.display_h;
    create.Feature.InPerfQualityValue = quality;
    create.InFeatureCreateFlags = feature.create_flags;
    create.InEnableOutputSubrects = false;

    auto list = gpu_begin();

    if (list == nullptr) {
        return false;
    }

    const auto result = NGX_D3D12_CREATE_DLSS_EXT(list, 1, 1, &feature.handle, feature.params, &create);
    gpu_wait_idle();

    if (NVSDK_NGX_FAILED(result) || feature.handle == nullptr) {
        LOG("Creating the DLSS feature (%ux%u -> %ux%u, %s) failed (0x%08X)", in_w, in_h, feature.display_w, feature.display_h,
            quality_name(quality), (unsigned)result);
        feature.handle = nullptr;
        return false;
    }

    feature.create_w = in_w;
    feature.create_h = in_h;
    feature.create_quality = quality;
    feature.evaluations = 0; // new history: the first evaluate resets it
    return true;
}

void release_feature(int id) {
    const auto it = g_features.find(id);

    if (it == g_features.end()) {
        return;
    }

    auto& feature = it->second;
    retire_feature(feature.handle, feature.params, std::move(feature.output));
    retire_feature(nullptr, nullptr, std::move(feature.sharpen_input));

    LOG_FILE("released DLSS feature %d after %llu evaluations", id, (unsigned long long)feature.evaluations);
    g_features.erase(it);
}

void* init_feature(const InitParams& in) {
    if (!g_ngx_ready) {
        LOG("InitUpscaler: DLSS is not ready (see PDPerfPlugin_DLSS.log)");
        return nullptr;
    }

    if ((UpscaleMethod)in.upscaleMethod != UpscaleMethod::DLSS) {
        LOG("InitUpscaler: upscale method %d is not provided by this backend", in.upscaleMethod);
        return nullptr;
    }

    if (in.displaySizeX <= 1 || in.displaySizeY <= 1) {
        LOG("InitUpscaler: invalid display size %dx%d", in.displaySizeX, in.displaySizeY);
        return nullptr;
    }

    release_feature(in.id);
    collect_retired_features(false);

    load_config(); // pick up PDPerfPlugin.ini edits whenever the feature is recreated

    Feature feature{};
    feature.display_w = (uint32_t)in.displaySizeX;
    feature.display_h = (uint32_t)in.displaySizeY;
    feature.quality = pick_quality(in.qualityLevel);

    // Render resolution: the ratio DLSS recommends for the mode, unless the ini forces a scale.
    uint32_t render_w = feature.display_w;
    uint32_t render_h = feature.display_h;

    if (g_cfg.render_scale > 0.0f) {
        render_w = (uint32_t)std::lround(feature.display_w * g_cfg.render_scale);
        render_h = (uint32_t)std::lround(feature.display_h * g_cfg.render_scale);
    } else {
        unsigned int max_w = 0, max_h = 0, min_w = 0, min_h = 0;
        float sharpness = 0.0f;
        const auto result = NGX_DLSS_GET_OPTIMAL_SETTINGS(g_caps, feature.display_w, feature.display_h, feature.quality,
                                                          &render_w, &render_h, &max_w, &max_h, &min_w, &min_h, &sharpness);

        if (NVSDK_NGX_FAILED(result) || render_w == 0 || render_h == 0) {
            LOG("NGX_DLSS_GET_OPTIMAL_SETTINGS failed (0x%08X), using 2/3 scale", (unsigned)result);
            render_w = feature.display_w * 2 / 3;
            render_h = feature.display_h * 2 / 3;
        }
    }

    // TemporalUpscaler needs the render size to differ from the back buffer, otherwise the game
    // draws the scene straight into it and no separate color buffer exists (its own DLAA mode
    // uses back buffer size - 1 for the same reason).
    feature.render_w = std::clamp<uint32_t>(render_w, 1, feature.display_w - 1);
    feature.render_h = std::clamp<uint32_t>(render_h, 1, feature.display_h - 1);

    feature.create_flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;

    if (in.depthInverted) {
        feature.create_flags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    }
    if (in.motionVetorsJittered) {
        feature.create_flags |= NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
    }
    if (in.isContentHDR) {
        feature.create_flags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
    }
    if (in.enableAutoExposure || g_cfg.auto_exposure) {
        feature.create_flags |= NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    }

    // Output texture: back-buffer size and format, written by DLSS through a UAV and copied to the
    // back buffer by TemporalUpscaler, which expects it in the UNORDERED_ACCESS state.
    const auto format = in.format != 0 ? (DXGI_FORMAT)in.format : DXGI_FORMAT_R8G8B8A8_UNORM;

    D3D12_FEATURE_DATA_FORMAT_SUPPORT format_support{format};
    if (SUCCEEDED(g_gpu.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &format_support, sizeof(format_support))) &&
        (format_support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0) {
        LOG("InitUpscaler: back buffer format %d cannot be written through a UAV", (int)format);
        return nullptr;
    }

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = feature.display_w;
    desc.Height = feature.display_h;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    auto hr = g_gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                    nullptr, IID_PPV_ARGS(&feature.output));

    if (FAILED(hr) || feature.output == nullptr) {
        LOG("InitUpscaler: creating the %ux%u output texture failed (0x%08X)", feature.display_w, feature.display_h, (unsigned)hr);
        return nullptr;
    }

    feature.output->SetName(L"RE2 DLSS output");

    if (!create_ngx_feature(feature, feature.render_w, feature.render_h, feature.quality)) {
        if (feature.params != nullptr) {
            NVSDK_NGX_D3D12_DestroyParameters(feature.params);
        }
        return nullptr;
    }

    g_last_render_w = feature.render_w;
    g_last_render_h = feature.render_h;

    LOG("DLSS feature %d ready: %s, render %ux%u -> output %ux%u, format %d, flags 0x%X",
        in.id, quality_name(feature.quality), feature.render_w, feature.render_h, feature.display_w, feature.display_h,
        (int)format, feature.create_flags);

    auto& stored = g_features[in.id];
    stored = std::move(feature);
    return stored.output.Get();
}

void log_resource(const char* name, ID3D12Resource* resource) {
    if (resource == nullptr) {
        LOG_FILE("  %s: null", name);
        return;
    }

    const auto desc = resource->GetDesc();
    LOG_FILE("  %s: %llux%u format %d flags 0x%X", name, (unsigned long long)desc.Width, desc.Height, (int)desc.Format, (unsigned)desc.Flags);
}

// Records DLSS into `target`, a command list of the game, or into our own list when it is null (then
// submitted when in.execute is set). Writes UpscaleParams::destination when given, otherwise our
// output texture. Returns whether an evaluation was recorded.
bool evaluate(const UpscaleParams& in, ID3D12GraphicsCommandList* target) {
    const auto it = g_features.find(in.id);

    if (it == g_features.end()) {
        return false;
    }

    auto& feature = it->second;
    auto color = static_cast<ID3D12Resource*>(in.color);
    auto depth = static_cast<ID3D12Resource*>(in.depth);
    auto motion = static_cast<ID3D12Resource*>(in.motionVector);
    auto output = in.destination != nullptr ? static_cast<ID3D12Resource*>(in.destination) : feature.output.Get();

    if (color == nullptr || depth == nullptr || motion == nullptr || output == nullptr) {
        if (feature.failures++ < 5) {
            LOG("EvaluateUpscaler: missing input (color %p depth %p motion %p output %p)", color, depth, motion, output);
        }
        return false;
    }

    if (const auto desc = output->GetDesc(); desc.Width != feature.display_w || desc.Height != feature.display_h) {
        if (feature.failures++ < 5) {
            LOG("EvaluateUpscaler: output is %llux%u, the DLSS feature outputs %ux%u", (unsigned long long)desc.Width, desc.Height,
                feature.display_w, feature.display_h);
        }
        return false;
    }

    if (feature.evaluations == 0 || g_cfg.verbose) {
        LOG_FILE("first evaluate of feature %d: render size %.0fx%.0f, jitter %.4f,%.4f, motion scale %.2f,%.2f, %s",
                 in.id, in.renderSizeX, in.renderSizeY, in.jitterOffsetX, in.jitterOffsetY, in.motionScaleX, in.motionScaleY,
                 target != nullptr ? "recorded into the game's command list" : "on our own command list");
        log_resource("color", color);
        log_resource("depth", depth);
        log_resource("motion vectors", motion);
        log_resource("output", output);
    }

    // The render size must fit inside every input; clamp it rather than let DLSS read past them.
    auto render_w = (uint32_t)std::max(0.0f, in.renderSizeX);
    auto render_h = (uint32_t)std::max(0.0f, in.renderSizeY);

    for (auto [resource, base] : {std::pair{color, in.colorBase}, std::pair{depth, in.depthBase}, std::pair{motion, in.motionBase}}) {
        const auto desc = resource->GetDesc();
        render_w = std::min<uint32_t>(render_w, (uint32_t)desc.Width > base.X ? (uint32_t)desc.Width - base.X : 0);
        render_h = std::min<uint32_t>(render_h, desc.Height > base.Y ? desc.Height - base.Y : 0);
    }

    render_w = std::min(render_w, feature.display_w);
    render_h = std::min(render_h, feature.display_h);

    if (render_w == 0 || render_h == 0) {
        if (feature.failures++ < 5) {
            LOG("EvaluateUpscaler: render size %.0fx%.0f does not fit the inputs", in.renderSizeX, in.renderSizeY);
        }
        return false;
    }

    // Creating a feature waits for the GPU, which a thread building one of the game's command lists
    // must not do: ask for it and let ServiceUpscalers() create it at the next Present.
    if (target != nullptr && !feature.dynamic && (render_w != feature.create_w || render_h != feature.create_h)) {
        if (feature.wanted_w != render_w || feature.wanted_h != render_h) {
            LOG_FILE("game renders at %ux%u, DLSS feature %d was created for %ux%u: re-creating it at the next present",
                     render_w, render_h, in.id, feature.create_w, feature.create_h);
        }

        feature.wanted_w = render_w;
        feature.wanted_h = render_h;
        return false;
    }

    // The render size changed (e.g. the DLAA toggle in REFramework): recreate the feature for it.
    // If it keeps changing, create one at display size once and pass the size as a subrect instead.
    if (!feature.dynamic && (render_w != feature.create_w || render_h != feature.create_h)) {
        bool created{};

        if (++feature.recreations > 8) {
            feature.dynamic = true;
            created = create_ngx_feature(feature, feature.display_w, feature.display_h, feature.quality);
            LOG("Render size keeps changing; DLSS feature %d now uses dynamic resolution", in.id);
        } else {
            const auto quality = quality_for_size(feature, render_w, render_h);
            created = create_ngx_feature(feature, render_w, render_h, quality);
            LOG("Render size is now %ux%u; DLSS feature %d recreated (%s)", render_w, render_h, in.id, quality_name(quality));
        }

        if (!created) {
            return false;
        }
    }

    if (feature.handle == nullptr) {
        return false;
    }

    const auto now = std::chrono::steady_clock::now();
    const auto frame_ms = feature.evaluations == 0 ? 16.6f : std::chrono::duration<float, std::milli>(now - feature.last_evaluate).count();
    feature.last_evaluate = now;

    // Sharpening: DLSS writes into an intermediate texture, the sharpening pass into the output.
    const auto strength = std::clamp(in.sharpness, 0.0f, 1.0f);
    const auto space = sharpen_space(output->GetDesc().Format);
    ID3D12Resource* sharpen_input = nullptr;

    if (strength > 0.0f && g_sharpener.ready) {
        if (space.has_value()) {
            sharpen_input = sharpen_input_for(feature, output);
        } else if (!g_sharpener.reported_format) {
            g_sharpener.reported_format = true;
            LOG("Sharpening is not available for output format %d", (int)output->GetDesc().Format);
        }
    }

    if ((sharpen_input != nullptr) != feature.sharpening) {
        feature.sharpening = sharpen_input != nullptr;
        LOG_FILE("sharpening of DLSS feature %d %s (strength %.2f)", in.id, feature.sharpening ? "on" : "off", strength);
    }

    NVSDK_NGX_D3D12_DLSS_Eval_Params eval{};
    eval.Feature.pInColor = color;
    eval.Feature.pInOutput = sharpen_input != nullptr ? sharpen_input : output;
    eval.Feature.InSharpness = 0.0f; // DLSS 3.7+ ignores sharpening
    eval.pInDepth = depth;
    eval.pInMotionVectors = motion;
    eval.InJitterOffsetX = in.jitterOffsetX * g_cfg.jitter_sign_x;
    eval.InJitterOffsetY = in.jitterOffsetY * g_cfg.jitter_sign_y;
    eval.InRenderSubrectDimensions = {render_w, render_h};
    eval.InReset = (in.reset || feature.evaluations == 0) ? 1 : 0;
    eval.InMVScaleX = (in.motionScaleX != 0.0f ? in.motionScaleX : feature.mv_scale_x) * g_cfg.motion_scale_mul_x;
    eval.InMVScaleY = (in.motionScaleY != 0.0f ? in.motionScaleY : feature.mv_scale_y) * g_cfg.motion_scale_mul_y;
    eval.InColorSubrectBase = {in.colorBase.X, in.colorBase.Y};
    eval.InDepthSubrectBase = {in.depthBase.X, in.depthBase.Y};
    eval.InMVSubrectBase = {in.motionBase.X, in.motionBase.Y};
    eval.InPreExposure = 1.0f;
    eval.InExposureScale = 1.0f;
    eval.InFrameTimeDeltaInMsec = std::clamp(frame_ms, 1.0f, 200.0f);

    auto list = target != nullptr ? target : gpu_begin();

    if (list == nullptr) {
        return false;
    }

    const auto result = NGX_D3D12_EVALUATE_DLSS_EXT(list, feature.handle, feature.params, &eval);

    if (NVSDK_NGX_FAILED(result)) {
        if (feature.failures++ < 10) {
            LOG("DLSS evaluate failed: 0x%08X", (unsigned)result);
        }
    } else if (feature.evaluations == 0) {
        LOG("DLSS is running (render %ux%u -> %ux%u)", render_w, render_h, feature.display_w, feature.display_h);
    }

    if (NVSDK_NGX_SUCCEED(result) && sharpen_input != nullptr) {
        record_sharpening(list, sharpen_input, output, *space, strength);
    }

    ++feature.evaluations;

    if (target == nullptr && in.execute) {
        gpu_submit();
    }

    return NVSDK_NGX_SUCCEED(result);
}

// Feature (re)creation a game command list asked for (see evaluate), on our own command list.
void service_features() {
    for (auto& [id, feature] : g_features) {
        if (feature.wanted_w == 0 || feature.wanted_h == 0) {
            continue;
        }

        const auto w = feature.wanted_w;
        const auto h = feature.wanted_h;
        feature.wanted_w = 0;
        feature.wanted_h = 0;

        if (feature.dynamic || (w == feature.create_w && h == feature.create_h)) {
            continue;
        }

        if (++feature.recreations > 8) {
            feature.dynamic = true;
            create_ngx_feature(feature, feature.display_w, feature.display_h, feature.quality);
            LOG("Render size keeps changing; DLSS feature %d now uses dynamic resolution", id);
        } else {
            const auto quality = quality_for_size(feature, w, h);
            const auto created = create_ngx_feature(feature, w, h, quality);
            LOG("Render size is now %ux%u; DLSS feature %d %s (%s)", w, h, id, created ? "recreated" : "could not be recreated", quality_name(quality));
        }
    }
}

float halton(int index, int base) {
    float f = 1.0f;
    float result = 0.0f;

    for (int i = index; i > 0; i /= base) {
        f /= (float)base;
        result += f * (float)(i % base);
    }

    return result;
}

} // namespace

// =============================================================================================
// Exports (PDPerfPlugin.h)
// =============================================================================================

extern "C" __declspec(dllexport) bool __stdcall SetupDirectX(void* item, int graphicsAPI) {
    std::scoped_lock _{g_mutex};
    init_paths();
    load_config();

    if ((GraphicsApi)graphicsAPI != GraphicsApi::D3D12) {
        LOG("Only D3D12 is supported (got graphics API %d); switch the game to DirectX 12", graphicsAPI);
        return false;
    }

    if (item == nullptr) {
        LOG("SetupDirectX: no command queue");
        return false;
    }

    if (g_gpu.queue != nullptr) {
        return g_ngx_ready;
    }

    ComPtr<ID3D12CommandQueue> queue{};

    if (FAILED(static_cast<IUnknown*>(item)->QueryInterface(IID_PPV_ARGS(&queue))) || queue == nullptr) {
        LOG("SetupDirectX: the object passed is not an ID3D12CommandQueue");
        return false;
    }

    if (!gpu_setup(queue.Get())) {
        return false;
    }

    if (!ngx_setup()) {
        return false;
    }

    sharpener_setup();
    return true;
}

extern "C" __declspec(dllexport) void* __stdcall SimpleInit(int id, int upscaleMethod, int qualityLevel, int displaySizeX, int displaySizeY,
                                                            bool isContentHDR, bool depthInverted, bool YAxisInverted, bool motionVetorsJittered,
                                                            bool enableSharpening, bool enableAutoExposure, int format) {
    InitParams params{};
    params.id = id;
    params.upscaleMethod = upscaleMethod;
    params.qualityLevel = qualityLevel;
    params.displaySizeX = displaySizeX;
    params.displaySizeY = displaySizeY;
    params.format = format;
    params.isContentHDR = isContentHDR;
    params.depthInverted = depthInverted;
    params.YAxisInverted = YAxisInverted;
    params.motionVetorsJittered = motionVetorsJittered;
    params.enableSharpening = enableSharpening;
    params.enableAutoExposure = enableAutoExposure;
    return InitUpscaler(&params);
}

extern "C" __declspec(dllexport) void* __stdcall InitUpscaler(InitParams* params) {
    std::scoped_lock _{g_mutex};

    if (params == nullptr) {
        return nullptr;
    }

    return init_feature(*params);
}

extern "C" __declspec(dllexport) void __stdcall SimpleEvaluate(int id, void* color, void* motionVector, void* depth, void* mask, void* destination,
                                                               int renderSizeX, int renderSizeY, float sharpness, float jitterOffsetX, float jitterOffsetY,
                                                               int motionScaleX, int motionScaleY, bool reset, float nearPlane, float farPlane,
                                                               float verticalFOV, bool execute) {
    UpscaleParams params{};
    params.id = id;
    params.color = color;
    params.motionVector = motionVector;
    params.depth = depth;
    params.mask = mask;
    params.destination = destination;
    params.renderSizeX = (float)renderSizeX;
    params.renderSizeY = (float)renderSizeY;
    params.sharpness = sharpness;
    params.jitterOffsetX = jitterOffsetX;
    params.jitterOffsetY = jitterOffsetY;
    params.motionScaleX = (float)motionScaleX;
    params.motionScaleY = (float)motionScaleY;
    params.reset = reset;
    params.nearPlane = nearPlane;
    params.farPlane = farPlane;
    params.verticalFOV = verticalFOV;
    params.execute = execute;
    EvaluateUpscaler(&params);
}

extern "C" __declspec(dllexport) void __stdcall EvaluateUpscaler(UpscaleParams* params) {
    std::scoped_lock _{g_mutex};

    if (params == nullptr || !g_ngx_ready) {
        return;
    }

    evaluate(*params, nullptr);
}

// Records DLSS into commandList, a command list of the game that is being recorded, without
// submitting anything or waiting for the GPU. params->destination is the output (display size,
// UNORDERED_ACCESS); the inputs must be in NON_PIXEL_SHADER_RESOURCE. The caller restores the
// command list state NGX changes (descriptor heaps, pipeline state, compute root signature).
extern "C" __declspec(dllexport) bool __stdcall EvaluateUpscalerInCommandList(UpscaleParams* params, void* commandList) {
    std::scoped_lock _{g_mutex};

    if (params == nullptr || commandList == nullptr || !g_ngx_ready) {
        return false;
    }

    return evaluate(*params, static_cast<ID3D12GraphicsCommandList*>(commandList));
}

// Once per frame at Present (never while the game records a command list).
extern "C" __declspec(dllexport) void __stdcall ServiceUpscalers() {
    std::scoped_lock _{g_mutex};

    if (!g_ngx_ready) {
        return;
    }

    service_features();
    collect_retired_features(false);
}

// DLSS model preset from REFramework's menu: a negative value hands the choice back to
// PDPerfPlugin.ini, 0 lets DLSS pick its recommended preset per mode, otherwise an
// NVSDK_NGX_DLSS_Hint_Render_Preset value. Applies when the feature is next created.
extern "C" __declspec(dllexport) void __stdcall SetPresetOverride(int preset) {
    std::scoped_lock _{g_mutex};

    if (preset < 0) {
        g_preset_override.reset();
    } else {
        g_preset_override = (unsigned int)preset;
    }
}

extern "C" __declspec(dllexport) void __stdcall SetMotionScaleX(int id, float motionScaleX) {
    std::scoped_lock _{g_mutex};

    if (const auto it = g_features.find(id); it != g_features.end()) {
        it->second.mv_scale_x = motionScaleX;
    }
}

extern "C" __declspec(dllexport) void __stdcall SetMotionScaleY(int id, float motionScaleY) {
    std::scoped_lock _{g_mutex};

    if (const auto it = g_features.find(id); it != g_features.end()) {
        it->second.mv_scale_y = motionScaleY;
    }
}

extern "C" __declspec(dllexport) int __stdcall GetRenderWidth(int id) {
    std::scoped_lock _{g_mutex};
    const auto it = g_features.find(id);
    return (int)(it != g_features.end() ? it->second.render_w : g_last_render_w);
}

extern "C" __declspec(dllexport) int __stdcall GetRenderHeight(int id) {
    std::scoped_lock _{g_mutex};
    const auto it = g_features.find(id);
    return (int)(it != g_features.end() ? it->second.render_h : g_last_render_h);
}

extern "C" __declspec(dllexport) float __stdcall GetOptimalSharpness(int) {
    return 0.0f;
}

extern "C" __declspec(dllexport) float __stdcall GetOptimalMipmapBias(int id) {
    std::scoped_lock _{g_mutex};
    const auto it = g_features.find(id);

    if (it == g_features.end() || it->second.display_w == 0) {
        return 0.0f;
    }

    // NVIDIA's recommendation for DLSS: log2(render width / display width) - 1
    return std::log2((float)it->second.render_w / (float)it->second.display_w) - 1.0f;
}

extern "C" __declspec(dllexport) void __stdcall SetDebug(bool debug) {
    std::scoped_lock _{g_mutex};
    g_debug = debug;
}

extern "C" __declspec(dllexport) void __stdcall ReleaseUpscaleFeature(int id) {
    std::scoped_lock _{g_mutex};
    release_feature(id);
}

extern "C" __declspec(dllexport) int __stdcall GetJitterPhaseCount(int id) {
    std::scoped_lock _{g_mutex};
    const auto it = g_features.find(id);

    if (it == g_features.end() || it->second.render_w == 0) {
        return 8;
    }

    // Halton(2,3) with 8 samples per render pixel covered by one display pixel, as DLSS recommends
    const auto ratio = (float)it->second.display_w / (float)it->second.render_w;
    return std::max(8, (int)std::ceil(8.0f * ratio * ratio));
}

extern "C" __declspec(dllexport) int __stdcall GetJitterOffset(float* outX, float* outY, int index, int phaseCount) {
    if (outX == nullptr || outY == nullptr) {
        return -1;
    }

    const auto phases = std::max(1, phaseCount);
    const auto i = (int)(((unsigned)index % (unsigned)phases) + 1);

    *outX = halton(i, 2) - 0.5f;
    *outY = halton(i, 3) - 0.5f;
    return 0;
}

extern "C" __declspec(dllexport) void __stdcall InitLogDelegate(void (*Log)(char* message, int iSize)) {
    g_log_delegate = Log;
    init_paths();
    LOG("%s loaded", kBackendName);
}

extern "C" __declspec(dllexport) bool __stdcall IsUpscaleMethodAvailable(int upscaleMethod) {
    std::scoped_lock _{g_mutex};

    if ((UpscaleMethod)upscaleMethod != UpscaleMethod::DLSS) {
        return false;
    }

    // Called before the device exists; the real check happens in SetupDirectX.
    return g_ngx_attempted ? g_dlss_available : true;
}

extern "C" __declspec(dllexport) char* __stdcall GetUpscaleMethodName(int upscaleMethod) {
    static char dlss_name[] = "DLSS";

    if ((UpscaleMethod)upscaleMethod == UpscaleMethod::DLSS) {
        return dlss_name;
    }

    return nullptr;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
    }

    return TRUE;
}
