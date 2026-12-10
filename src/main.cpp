// RE4VR Desktop Mirror - plugin for the RE4VR (biohazardvr) REFramework build.
//
// Stage B: copy the game's back buffer on the game's own queue (ordered with its frame),
// then draw a 16:9 crop of that copy into our own window on our own queue. Two queues,
// one fence between them.

#include <windows.h>
#include <windowsx.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "reframework/API.h"

extern "C" {
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
}

using Microsoft::WRL::ComPtr;

static HMODULE g_module = nullptr;
static const REFrameworkPluginInitializeParam* g_param = nullptr;

// ---------------------------------------------------------------- config

struct Config {
    bool enabled = true;
    int hide_key = VK_F10;
    float zoom = 1.0f;   // 1.0 = full frame width, smaller = magnified crop
    float pan_x = 0.0f;  // -1..1, fraction of frame width
    float pan_y = 0.0f;  // -1..1
    float stretch_x = 1.0f; // >1 magnifies horizontally (crops sides)
    float stretch_y = 1.0f; // >1 magnifies vertically (crops top/bottom)

    // Framing used while VR is parked: the buffer then holds a centred 16:9 image with
    // black bars, so by default it is cropped exactly and the VR pan/stretch do not apply.
    float flat_zoom = 1.0f;
    float flat_pan_x = 0.0f;
    float flat_pan_y = 0.0f;
    float flat_stretch_x = 1.0f;
    float flat_stretch_y = 1.0f;

    bool probe_input = false;
    std::string vr_combo_lua = "vrmod:is_action_active(vrmod:get_action_trigger()) and vrmod:is_action_active(vrmod:get_action_a_button())";

    int vr_key = VK_F9;
    std::string vr_suspend_lua = "vrmod:set_vr_suspended(true)";
    std::string vr_resume_lua = "vrmod:set_vr_suspended(false)";
};

static Config g_config;

static std::atomic<bool> g_vr_active{false};
static std::atomic<HWND> g_game_hwnd{nullptr};
static std::atomic<ID3D12Device*> g_device{nullptr};
static std::atomic<ID3D12CommandQueue*> g_game_queue{nullptr};
static std::atomic<ID3D12Device*> g_mirror_device{nullptr};
static std::atomic<bool> g_mirror_up{false};
static std::atomic<bool> g_initialized{false};
static std::atomic<lua_State*> g_lua{nullptr};
static std::atomic<bool> g_vr_suspended{false};
static std::atomic<bool> g_device_changed{false};
static std::atomic<uint32_t> g_frames_seen{0};

static std::wstring data_dir() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(g_module, path, MAX_PATH);
    std::wstring s{path};
    auto pos = s.find_last_of(L"\\/");
    if (pos != std::wstring::npos) s = s.substr(0, pos); // ...\reframework\plugins
    pos = s.find_last_of(L"\\/");
    if (pos != std::wstring::npos) s = s.substr(0, pos); // ...\reframework
    return s;
}

static FILE* log_file() {
    static FILE* f = nullptr;
    static std::once_flag once;
    std::call_once(once, [] {
        const auto path = data_dir() + L"\\desktop_mirror_plugin.log";
        _wfopen_s(&f, path.c_str(), L"a");
    });
    return f;
}

static void log_line(const char* fmt, ...) {
    FILE* f = log_file();
    if (f == nullptr) return;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    fprintf(f, "[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);

    va_list args;
    va_start(args, fmt);
    vfprintf(f, fmt, args);
    va_end(args);
    fprintf(f, "\n");
    fflush(f);
}

static void on_lua_created(lua_State* state) {
    g_lua = state;
    // lua_version reads the state itself: this is the compatibility check for the ABI.
    const double version = state != nullptr ? static_cast<double>(lua_version(state)) : 0.0;
    log_line("lua: state created %p, version %.1f (compiled %s)", (void*)state, version, LUA_VERSION);
}

static void on_lua_destroyed(lua_State* state) {
    if (g_lua == state) {
        g_lua = nullptr;
        log_line("lua: state destroyed");
    }
}

// Read-only dump of the mod's Lua table, so its real API is known instead of guessed.
static void dump_vrmod_api(lua_State* state) {
    const char* code =
        "local t = {} "
        "for k, v in pairs(vrmod or {}) do t[#t + 1] = tostring(k) .. '=' .. type(v) end "
        "table.sort(t) "
        "return table.concat(t, ', ')";

    if (luaL_loadstring(state, code) != LUA_OK) {
        lua_pop(state, 1);
        log_line("vr api: dump failed to compile");
        return;
    }

    if (lua_pcall(state, 0, 1, 0) != LUA_OK) {
        const char* err = lua_tostring(state, -1);
        log_line("vr api: dump failed: %s", err != nullptr ? err : "?");
        lua_pop(state, 1);
        return;
    }

    const char* text = lua_tostring(state, -1);
    log_line("vr api: vrmod = %s", text != nullptr ? text : "(nil)");
    lua_pop(state, 1);
}

// Read-only probe: what do the mod's action getters actually return, and with what signature.
static void probe_input(lua_State* state) {
    const char* code =
        "local out = {} "
        "local function add(name, fn) "
        "  local ok, v = pcall(fn) "
        "  out[#out + 1] = name .. '=' .. (ok and (type(v) .. ':' .. tostring(v)) or 'ERR') "
        "end "
        "local grip = vrmod:get_action_grip() "
        "local a = vrmod:get_action_a_button() "
        "local b = vrmod:get_action_b_button() "
        "local trig = vrmod:get_action_trigger() "
        "add('grip_active', function() return vrmod:is_action_active(grip) end) "
        "add('grip_active_l', function() return vrmod:is_action_active(grip, 0) end) "
        "add('grip_active_r', function() return vrmod:is_action_active(grip, 1) end) "
        "add('a_active', function() return vrmod:is_action_active(a) end) "
        "add('a_active_l', function() return vrmod:is_action_active(a, 0) end) "
        "add('a_active_r', function() return vrmod:is_action_active(a, 1) end) "
        "add('b_active', function() return vrmod:is_action_active(b) end) "
        "add('trig_active', function() return vrmod:is_action_active(trig) end) "
        "add('actionset', function() return vrmod:get_active_action_set() end) "
        "return table.concat(out, ', ')";

    if (luaL_loadstring(state, code) != LUA_OK) {
        lua_pop(state, 1);
        return;
    }

    if (lua_pcall(state, 0, 1, 0) != LUA_OK) {
        lua_pop(state, 1);
        return;
    }

    const char* text = lua_tostring(state, -1);
    log_line("input probe: %s", text != nullptr ? text : "(nil)");
    lua_pop(state, 1);
}

static std::atomic<bool> g_combo_fired{false};

// Callable from the mod's Lua state: only raises a flag, the actual toggle happens on our
// own thread through the same path as the keyboard hotkey.
static int lua_mirror_combo(lua_State*) {
    g_combo_fired = true;
    return 0;
}

static bool g_combo_installed = false;
static std::chrono::steady_clock::time_point g_combo_retry_at{};

static void ensure_combo_installed(lua_State* state) {
    if (g_combo_installed || state == nullptr) return;
    g_combo_installed = true;

    lua_pushcfunction(state, &lua_mirror_combo);
    lua_setglobal(state, "mirror_combo");

    const std::string script =
        "if re and re.on_frame then "
        "  local expr = function() return (" + g_config.vr_combo_lua + ") end "
        "  local was = false "
        "  re.on_frame(function() "
        "    local ok, active = pcall(expr) "
        "    if not ok then return end "
        "    if active and not was and mirror_combo then mirror_combo() end "
        "    was = active "
        "  end) "
        "  _G.__mirror_combo_installed = true "
        "end";

    if (luaL_dostring(state, script.c_str()) != LUA_OK) {
        const char* err = lua_tostring(state, -1);
        log_line("combo: install failed: %s", err != nullptr ? err : "?");
        lua_pop(state, 1);
        g_combo_installed = false;
        g_combo_retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        return;
    }

    // Confirm the handler really registered instead of assuming it: re.on_frame is not
    // guaranteed to exist in every REFramework build.
    if (luaL_dostring(state, "return tostring(_G.__mirror_combo_installed)") == LUA_OK) {
        const char* flag = lua_tostring(state, -1);
        log_line("combo: installed=%s expr=(%s)", flag != nullptr ? flag : "?",
            g_config.vr_combo_lua.c_str());
        lua_pop(state, 1);
    } else {
        lua_pop(state, 1);
        log_line("combo: installed, could not read the flag");
    }
}

static void toggle_vr_suspend() {
    auto* state = g_lua.load();
    if (state == nullptr) {
        log_line("vr toggle: no lua state yet");
        return;
    }

    const bool suspend = !g_vr_suspended.load();
    const std::string& code = suspend ? g_config.vr_suspend_lua : g_config.vr_resume_lua;

    if (g_param != nullptr && g_param->functions != nullptr && g_param->functions->lock_lua != nullptr) {
        g_param->functions->lock_lua();
    }

    static bool api_dumped = false;
    if (!api_dumped) {
        api_dumped = true;
        dump_vrmod_api(state);
    }

    const int rc = luaL_dostring(state, code.c_str());
    if (rc != LUA_OK) {
        const char* err = lua_tostring(state, -1);
        log_line("vr toggle: lua error: %s", err != nullptr ? err : "?");
        lua_pop(state, 1);
    } else {
        g_vr_suspended = suspend;
        log_line("vr toggle: suspended=%d", suspend ? 1 : 0);
    }

    if (g_param != nullptr && g_param->functions != nullptr && g_param->functions->unlock_lua != nullptr) {
        g_param->functions->unlock_lua();
    }
}
static void load_config() {
    const auto path = data_dir() + L"\\data\\desktop_mirror.ini";
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"r") != 0 || f == nullptr) {
        FILE* out = nullptr;
        std::wstring dir = data_dir() + L"\\data";
        CreateDirectoryW(dir.c_str(), nullptr);
        if (_wfopen_s(&out, path.c_str(), L"w") == 0 && out != nullptr) {
            fprintf(out, "; RE4VR Desktop Mirror\n");
            fprintf(out, "enabled=true\n");
            fprintf(out, "hide_key=F10\n");
            fprintf(out, "zoom=1.0\n");
            fprintf(out, "pan_x=0.0\n");
            fprintf(out, "pan_y=0.0\n");
            fprintf(out, "stretch_x=1.0\n");
            fprintf(out, "stretch_y=1.0\n");
            fprintf(out, "flat_zoom=1.0\n");
            fprintf(out, "flat_pan_x=0.0\n");
            fprintf(out, "flat_pan_y=0.0\n");
            fprintf(out, "flat_stretch_x=1.0\n");
            fprintf(out, "flat_stretch_y=1.0\n");
            fprintf(out, "probe_input=false\n");
            fprintf(out, "vr_combo_lua=vrmod:is_action_active(vrmod:get_action_trigger()) and vrmod:is_action_active(vrmod:get_action_a_button())\n");
            fprintf(out, "vr_key=F9\n");
            fprintf(out, "vr_suspend_lua=vrmod:set_vr_suspended(true)\n");
            fprintf(out, "vr_resume_lua=vrmod:set_vr_suspended(false)\n");
            fclose(out);
        }
        log_line("config: created defaults at %ls", path.c_str());
        return;
    }

    char line[256]{};
    while (fgets(line, sizeof(line), f) != nullptr) {
        std::string s{line};
        const auto eq = s.find('=');
        if (eq == std::string::npos) continue;

        std::string key = s.substr(0, eq);
        std::string value = s.substr(eq + 1);
        while (!value.empty() && (value.back() == '\n' || value.back() == '\r' || value.back() == ' ')) value.pop_back();
        while (!key.empty() && key.back() == ' ') key.pop_back();

        if (key == "enabled") g_config.enabled = (value == "true" || value == "1");
        else if (key == "zoom") g_config.zoom = static_cast<float>(atof(value.c_str()));
        else if (key == "pan_x") g_config.pan_x = static_cast<float>(atof(value.c_str()));
        else if (key == "pan_y") g_config.pan_y = static_cast<float>(atof(value.c_str()));
        else if (key == "stretch_x") g_config.stretch_x = static_cast<float>(atof(value.c_str()));
        else if (key == "stretch_y") g_config.stretch_y = static_cast<float>(atof(value.c_str()));
        else if (key == "flat_zoom") g_config.flat_zoom = static_cast<float>(atof(value.c_str()));
        else if (key == "flat_pan_x") g_config.flat_pan_x = static_cast<float>(atof(value.c_str()));
        else if (key == "flat_pan_y") g_config.flat_pan_y = static_cast<float>(atof(value.c_str()));
        else if (key == "flat_stretch_x") g_config.flat_stretch_x = static_cast<float>(atof(value.c_str()));
        else if (key == "flat_stretch_y") g_config.flat_stretch_y = static_cast<float>(atof(value.c_str()));
        else if (key == "vr_suspend_lua") g_config.vr_suspend_lua = value;
        else if (key == "vr_resume_lua") g_config.vr_resume_lua = value;
        else if (key == "probe_input") g_config.probe_input = (value == "true" || value == "1");
        else if (key == "vr_combo_lua") g_config.vr_combo_lua = value;
        else if (key == "vr_key" && value.size() >= 2 && value[0] == 'F') {
            const int n = atoi(value.c_str() + 1);
            if (n >= 1 && n <= 12) g_config.vr_key = VK_F1 + n - 1;
        }
        else if (key == "hide_key" && value.size() >= 2 && value[0] == 'F') {
            const int n = atoi(value.c_str() + 1);
            if (n >= 1 && n <= 12) g_config.hide_key = VK_F1 + n - 1;
        }
    }
    fclose(f);
    log_line("config: enabled=%d hide_key=%d zoom=%.2f pan=%.2f,%.2f stretch=%.2f,%.2f",
        g_config.enabled ? 1 : 0, g_config.hide_key, g_config.zoom, g_config.pan_x, g_config.pan_y,
        g_config.stretch_x, g_config.stretch_y);
}

// ---------------------------------------------------------------- shaders

static const char* k_hlsl = R"(
cbuffer Crop : register(b0) { float4 uv_rect; };

struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

VSOut vs_main(uint id : SV_VertexID) {
    float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
    VSOut o;
    o.pos = float4(p[id], 0.0, 1.0);
    float2 t = float2((p[id].x + 1.0) * 0.5, 1.0 - (p[id].y + 1.0) * 0.5);
    o.uv = uv_rect.xy + t * uv_rect.zw;
    return o;
}

Texture2D frame_tex : register(t0);
SamplerState frame_sampler : register(s0);

float4 ps_main(VSOut i) : SV_TARGET {
    return frame_tex.Sample(frame_sampler, i.uv);
}
)";

// ---------------------------------------------------------------- mirror state

struct Mirror {
    HWND hwnd = nullptr;
    ID3D12Device* device = nullptr;

    ComPtr<IDXGISwapChain3> swap_chain;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    UINT rtv_size = 0;

    ComPtr<ID3D12RootSignature> root_sig;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> srv_heap;

    // Frame copy, produced on the game's queue, consumed on ours.
    ComPtr<ID3D12Resource> copy_tex;
    ComPtr<ID3D12CommandAllocator> copy_alloc;
    ComPtr<ID3D12GraphicsCommandList> copy_list;
    ComPtr<ID3D12Fence> copy_fence;
    uint64_t copy_value = 0;
    uint64_t copy_released_value = 0;
    uint64_t consumed_value = 0;
    UINT copy_w = 0, copy_h = 0;
    DXGI_FORMAT copy_fmt = DXGI_FORMAT_UNKNOWN;

    ComPtr<ID3D12Fence> draw_fence;
    uint64_t last_draw_gen = 0;

    HANDLE fence_event = nullptr;
    std::atomic<bool> hidden{false};
    int width = 0, height = 0;
};

static Mirror g_mirror;
static std::recursive_mutex g_mirror_mutex;

// Published to the drawing thread.
static std::atomic<ID3D12Resource*> g_copy_tex{nullptr};

// Normalised source rectangle currently drawn, used to map mouse input back into the game.
struct CropRect { float u0 = 0.0f, v0 = 0.0f, du = 1.0f, dv = 1.0f; };
static CropRect g_crop;
static std::atomic<uint64_t> g_copy_value{0};

static void forward_mouse(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    HWND game = g_game_hwnd.load();
    if (game == nullptr) return;

    RECT our_client{};
    RECT game_client{};
    GetClientRect(hwnd, &our_client);
    GetClientRect(game, &game_client);
    if (our_client.right <= 0 || our_client.bottom <= 0 ||
        game_client.right <= 0 || game_client.bottom <= 0) {
        return;
    }

    float x = 0.0f;
    float y = 0.0f;
    if (msg == WM_MOUSEWHEEL) {
        // Wheel coordinates are screen coordinates.
        POINT pt{ GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
        ScreenToClient(hwnd, &pt);
        x = static_cast<float>(pt.x);
        y = static_cast<float>(pt.y);
    } else {
        x = static_cast<float>(GET_X_LPARAM(lparam));
        y = static_cast<float>(GET_Y_LPARAM(lparam));
    }

    const float u = x / static_cast<float>(our_client.right);
    const float v = y / static_cast<float>(our_client.bottom);
    const float su = g_crop.u0 + u * g_crop.du;
    const float sv = g_crop.v0 + v * g_crop.dv;

    const int gx = static_cast<int>(su * static_cast<float>(game_client.right));
    const int gy = static_cast<int>(sv * static_cast<float>(game_client.bottom));

    PostMessageW(game, msg, wparam, MAKELPARAM(gx, gy));
}

static LRESULT CALLBACK mirror_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_MOUSEWHEEL:
            forward_mouse(hwnd, msg, wparam, lparam);
            return 0;
        case WM_NCHITTEST:
            // Take the hit and forward it: HTTRANSPARENT stops at our window anyway when the
            // window below belongs to another thread, so clicks would be swallowed.
            return HTCLIENT;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_CLOSE:
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static void get_monitor_rect(HWND owner, RECT& out) {
    HMONITOR monitor = MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info)) {
        out = info.rcMonitor;
    } else {
        out = RECT{0, 0, 2560, 1440};
    }
}

static bool create_pipeline(ID3D12Device* device) {
    D3D12_ROOT_PARAMETER params[2]{};

    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = 4;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    range.BaseShaderRegister = 0;
    range.OffsetInDescriptorsFromTableStart = 0;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC samp{};
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.ShaderRegister = 0;
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    samp.MaxLOD = D3D12_FLOAT32_MAX;

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 2;
    rs_desc.pParameters = params;
    rs_desc.NumStaticSamplers = 1;
    rs_desc.pStaticSamplers = &samp;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> sig;
    ComPtr<ID3DBlob> error;
    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &error)) ||
        FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_mirror.root_sig)))) {
        log_line("pipeline: root signature failed");
        return false;
    }

    ComPtr<ID3DBlob> vs;
    ComPtr<ID3DBlob> ps;
    if (FAILED(D3DCompile(k_hlsl, strlen(k_hlsl), nullptr, nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vs, &error))) {
        log_line("pipeline: vs compile failed: %s", error != nullptr ? (const char*)error->GetBufferPointer() : "?");
        return false;
    }
    if (FAILED(D3DCompile(k_hlsl, strlen(k_hlsl), nullptr, nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &ps, &error))) {
        log_line("pipeline: ps compile failed: %s", error != nullptr ? (const char*)error->GetBufferPointer() : "?");
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = g_mirror.root_sig.Get();
    pso_desc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    pso_desc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso_desc.SampleMask = UINT_MAX;
    pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso_desc.RasterizerState.DepthClipEnable = TRUE;
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.NumRenderTargets = 1;
    pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso_desc.SampleDesc.Count = 1;

    if (FAILED(device->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&g_mirror.pso)))) {
        log_line("pipeline: CreateGraphicsPipelineState failed");
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC srv_desc{};
    srv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv_desc.NumDescriptors = 1;
    srv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&srv_desc, IID_PPV_ARGS(&g_mirror.srv_heap)))) {
        log_line("pipeline: srv heap failed");
        return false;
    }

    return true;
}

static void destroy_mirror() {
    std::lock_guard<std::recursive_mutex> lock(g_mirror_mutex);
    if (g_mirror.fence_event != nullptr) { CloseHandle(g_mirror.fence_event); g_mirror.fence_event = nullptr; }
    g_copy_tex = nullptr;
    g_copy_value = 0;
    g_mirror.copy_tex.Reset();
    g_mirror.copy_list.Reset();
    g_mirror.copy_alloc.Reset();
    g_mirror.copy_fence.Reset();
    g_mirror.draw_fence.Reset();
    g_mirror.pso.Reset();
    g_mirror.root_sig.Reset();
    g_mirror.srv_heap.Reset();
    g_mirror.rtv_heap.Reset();
    g_mirror.swap_chain.Reset();
    g_mirror.list.Reset();
    g_mirror.allocator.Reset();
    g_mirror.queue.Reset();
    if (g_mirror.hwnd != nullptr) { DestroyWindow(g_mirror.hwnd); g_mirror.hwnd = nullptr; }
    g_mirror.device = nullptr;
    g_mirror_device = nullptr;
    g_mirror_up = false;
    g_mirror.width = g_mirror.height = 0;
    g_mirror.copy_w = g_mirror.copy_h = 0;
    g_mirror.copy_fmt = DXGI_FORMAT_UNKNOWN;
    // Fence values restart with the new fences; a stale generation would make every
    // later capture wait for a fence value that never arrives.
    g_mirror.copy_value = 0;
    g_mirror.copy_released_value = 0;
    g_mirror.consumed_value = 0;
    g_mirror.last_draw_gen = 0;
}

static bool create_mirror(HWND owner, ID3D12Device* device) {
    std::lock_guard<std::recursive_mutex> lock(g_mirror_mutex);
    auto fail = [](const char* what) {
        log_line("mirror: %s - cleaning up", what);
        destroy_mirror();
        return false;
    };

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &mirror_proc;
    wc.hInstance = g_module;
    wc.lpszClassName = L"RE4VRDesktopMirrorWindow";
    RegisterClassExW(&wc);

    RECT rect{};
    get_monitor_rect(owner, rect);

    g_mirror.hwnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName,
        L"RE4VR Desktop Mirror", WS_POPUP | WS_VISIBLE,
        rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
        owner, nullptr, g_module, nullptr);

    if (g_mirror.hwnd == nullptr) {
        return fail("CreateWindowEx failed");
    }

    // SWP_NOACTIVATE is essential: without it SetWindowPos makes the window active and the
    // game stops receiving the keyboard.
    SetWindowPos(g_mirror.hwnd, HWND_TOP, rect.left, rect.top,
        rect.right - rect.left, rect.bottom - rect.top, SWP_SHOWWINDOW | SWP_NOACTIVATE);

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_mirror.queue)))) {
        return fail("CreateCommandQueue failed");
    }

    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
        return fail("CreateDXGIFactory2 failed");
    }

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = static_cast<UINT>(rect.right - rect.left);
    sd.Height = static_cast<UINT>(rect.bottom - rect.top);
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferCount = 3;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.SampleDesc.Count = 1;

    ComPtr<IDXGISwapChain1> sc1;
    if (FAILED(factory->CreateSwapChainForHwnd(g_mirror.queue.Get(), g_mirror.hwnd, &sd, nullptr, nullptr, &sc1))) {
        return fail("CreateSwapChainForHwnd failed");
    }

    if (FAILED(sc1.As(&g_mirror.swap_chain))) {
        return fail("swap chain 3 unavailable");
    }

    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap_desc.NumDescriptors = 3;
    if (FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&g_mirror.rtv_heap)))) {
        return fail("CreateDescriptorHeap failed");
    }
    g_mirror.rtv_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_mirror.allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_mirror.allocator.Get(), nullptr, IID_PPV_ARGS(&g_mirror.list)))) {
        return fail("command list creation failed");
    }
    g_mirror.list->Close();

    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_mirror.draw_fence))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_mirror.copy_fence)))) {
        return fail("CreateFence failed");
    }

    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_mirror.copy_alloc))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_mirror.copy_alloc.Get(), nullptr, IID_PPV_ARGS(&g_mirror.copy_list)))) {
        return fail("copy list creation failed");
    }
    g_mirror.copy_list->Close();

    if (!create_pipeline(device)) {
        return fail("pipeline creation failed");
    }

    g_mirror.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_mirror.device = device;
    g_mirror_device = device;
    g_mirror_up = true;
    g_mirror.width = static_cast<int>(sd.Width);
    g_mirror.height = static_cast<int>(sd.Height);

    if (g_mirror.hidden) {
        ShowWindow(g_mirror.hwnd, SW_HIDE);
    }

    log_line("mirror: window created %dx%d hidden=%d", g_mirror.width, g_mirror.height, g_mirror.hidden ? 1 : 0);
    return true;
}

// Runs on the game's thread inside its Present, on the game's queue, so the copy is ordered
// with the frame that produced the back buffer.
static void capture_frame(ID3D12Resource* backbuffer, UINT width, UINT height, DXGI_FORMAT format) {
    std::lock_guard<std::recursive_mutex> lock(g_mirror_mutex);
    if (backbuffer == nullptr || g_mirror.copy_list == nullptr || g_game_queue == nullptr) return;

    if (g_mirror.copy_tex == nullptr || g_mirror.copy_w != width || g_mirror.copy_h != height || g_mirror.copy_fmt != format) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;

        ComPtr<ID3D12Resource> tex;
        if (FAILED(g_mirror.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&tex)))) {
            log_line("capture: texture creation failed %ux%u", width, height);
            return;
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        g_mirror.device->CreateShaderResourceView(tex.Get(), &srv, g_mirror.srv_heap->GetCPUDescriptorHandleForHeapStart());

        g_mirror.copy_tex = tex;
        g_mirror.copy_w = width;
        g_mirror.copy_h = height;
        g_mirror.copy_fmt = format;
        g_copy_tex = tex.Get();
        g_mirror.consumed_value = 0;
        log_line("capture: texture %ux%u fmt=%u", width, height, (unsigned)format);
    }

    // Wait for the previous copy to finish before reusing its allocator, and for our own
    // draw to finish before overwriting the texture it samples.
    if (g_mirror.copy_value > 0 && g_mirror.copy_fence->GetCompletedValue() < g_mirror.copy_value) {
        return;
    }
    if (g_mirror.consumed_value != 0 && g_mirror.draw_fence != nullptr &&
        g_mirror.draw_fence->GetCompletedValue() < g_mirror.consumed_value) {
        return;
    }

    D3D12_RESOURCE_BARRIER barriers[2]{};
    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Transition.pResource = backbuffer;
    barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;

    barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[1].Transition.pResource = g_mirror.copy_tex.Get();
    barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;

    g_mirror.copy_alloc->Reset();
    g_mirror.copy_list->Reset(g_mirror.copy_alloc.Get(), nullptr);
    g_mirror.copy_list->ResourceBarrier(2, barriers);
    g_mirror.copy_list->CopyResource(g_mirror.copy_tex.Get(), backbuffer);

    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g_mirror.copy_list->ResourceBarrier(2, barriers);
    g_mirror.copy_list->Close();

    auto* queue = g_game_queue.load();
    if (queue == nullptr) return;
    ID3D12CommandList* lists[] = { g_mirror.copy_list.Get() };
    queue->ExecuteCommandLists(1, lists);

    ++g_mirror.copy_value;
    queue->Signal(g_mirror.copy_fence.Get(), g_mirror.copy_value);
    g_copy_value = g_mirror.copy_value;

    static bool s_first_copy = false;
    if (!s_first_copy) {
        s_first_copy = true;
        log_line("capture: first copy %ux%u fmt=%u", width, height, (unsigned)format);
    }
}

static void draw_mirror() {
    // Present happens outside the lock: it can take milliseconds, and the game's thread
    // takes the same lock inside its own Present.
    ComPtr<IDXGISwapChain3> chain_for_present;
    {
    std::lock_guard<std::recursive_mutex> lock(g_mirror_mutex);
    if (g_mirror.swap_chain == nullptr || g_mirror.pso == nullptr || g_mirror.copy_tex == nullptr) return;

    // Release the copy command list as soon as the GPU is done with it: while it is alive it
    // holds a reference to the game's back buffer, and ResizeBuffers fails with
    // DXGI_ERROR_INVALID_CALL while such a reference exists.
    if (g_mirror.copy_list != nullptr && g_mirror.copy_value > g_mirror.copy_released_value &&
        g_mirror.copy_fence->GetCompletedValue() >= g_mirror.copy_value) {
        g_mirror.copy_alloc->Reset();
        g_mirror.copy_list->Reset(g_mirror.copy_alloc.Get(), nullptr);
        g_mirror.copy_list->Close();
        g_mirror.copy_released_value = g_mirror.copy_value;
    }

    const uint64_t available = g_copy_value.load();
    if (available == 0 || available == g_mirror.consumed_value) return;

    ComPtr<ID3D12Resource> backbuffer;
    if (FAILED(g_mirror.swap_chain->GetBuffer(g_mirror.swap_chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&backbuffer)))) return;

    // Our queue must wait until the game's queue finished the copy.
    g_mirror.queue->Wait(g_mirror.copy_fence.Get(), available);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = backbuffer.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;

    // The allocator must not be reset while the GPU may still be reading it.
    if (g_mirror.last_draw_gen > 0 && g_mirror.draw_fence->GetCompletedValue() < g_mirror.last_draw_gen) {
        if (g_mirror.fence_event == nullptr) {
            return; // cannot wait safely without an event
        }
        g_mirror.draw_fence->SetEventOnCompletion(g_mirror.last_draw_gen, g_mirror.fence_event);
        if (WaitForSingleObject(g_mirror.fence_event, 500) != WAIT_OBJECT_0) {
            return;
        }
    }

    g_mirror.allocator->Reset();
    g_mirror.list->Reset(g_mirror.allocator.Get(), nullptr);
    g_mirror.list->ResourceBarrier(1, &barrier);

    // Crop of the source frame: a 16:9 window, scaled by zoom, shifted by pan.
    const float src_w = static_cast<float>(g_mirror.copy_w);
    const float src_h = static_cast<float>(g_mirror.copy_h);

    const bool flat_mode = g_vr_suspended.load();
    const float cfg_zoom = flat_mode ? g_config.flat_zoom : g_config.zoom;
    const float cfg_pan_x = flat_mode ? g_config.flat_pan_x : g_config.pan_x;
    const float cfg_pan_y = flat_mode ? g_config.flat_pan_y : g_config.pan_y;
    const float cfg_stretch_x = flat_mode ? g_config.flat_stretch_x : g_config.stretch_x;
    const float cfg_stretch_y = flat_mode ? g_config.flat_stretch_y : g_config.stretch_y;

    const float zoom = cfg_zoom <= 0.05f ? 0.05f : (cfg_zoom > 1.0f ? 1.0f : cfg_zoom);

    // stretch_y > 1 samples a shorter vertical slice and stretches it over the full height,
    // which magnifies vertically and cuts the top and bottom - that is the correction wanted
    // for the eye image, whose vertical field does not match 16:9.
    const float stretch_x = cfg_stretch_x < 0.25f ? 0.25f : cfg_stretch_x;
    const float stretch_y = cfg_stretch_y < 0.25f ? 0.25f : cfg_stretch_y;

    float crop_w = src_w * zoom / stretch_x;
    float crop_h = crop_w * 9.0f / 16.0f / stretch_y;
    if (crop_w > src_w) {
        crop_w = src_w;
        crop_h = crop_w * 9.0f / 16.0f / stretch_y;
    }
    if (crop_h > src_h) {
        crop_h = src_h;
        crop_w = crop_h * 16.0f / 9.0f * stretch_y;
    }

    float cx = src_w * 0.5f + cfg_pan_x * src_w * 0.5f;
    float cy = src_h * 0.5f + cfg_pan_y * src_h * 0.5f;
    cx = cx < crop_w * 0.5f ? crop_w * 0.5f : (cx > src_w - crop_w * 0.5f ? src_w - crop_w * 0.5f : cx);
    cy = cy < crop_h * 0.5f ? crop_h * 0.5f : (cy > src_h - crop_h * 0.5f ? src_h - crop_h * 0.5f : cy);

    g_crop = CropRect{ (cx - crop_w * 0.5f) / src_w, (cy - crop_h * 0.5f) / src_h, crop_w / src_w, crop_h / src_h };

    const float uv[4] = {
        (cx - crop_w * 0.5f) / src_w,
        (cy - crop_h * 0.5f) / src_h,
        crop_w / src_w,
        crop_h / src_h
    };

    const auto index = g_mirror.swap_chain->GetCurrentBackBufferIndex();
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_mirror.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(index) * g_mirror.rtv_size;

    D3D12_RENDER_TARGET_VIEW_DESC rtv_desc{};
    rtv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    g_mirror.device->CreateRenderTargetView(backbuffer.Get(), &rtv_desc, rtv);

    g_mirror.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    g_mirror.list->ClearRenderTargetView(rtv, black, 0, nullptr);
    D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(g_mirror.width), static_cast<float>(g_mirror.height), 0.0f, 1.0f};
    D3D12_RECT scissor{0, 0, g_mirror.width, g_mirror.height};
    g_mirror.list->RSSetViewports(1, &viewport);
    g_mirror.list->RSSetScissorRects(1, &scissor);
    g_mirror.list->SetGraphicsRootSignature(g_mirror.root_sig.Get());
    g_mirror.list->SetPipelineState(g_mirror.pso.Get());
    g_mirror.list->SetGraphicsRoot32BitConstants(0, 4, uv, 0);
    g_mirror.list->SetDescriptorHeaps(1, g_mirror.srv_heap.GetAddressOf());
    g_mirror.list->SetGraphicsRootDescriptorTable(1, g_mirror.srv_heap->GetGPUDescriptorHandleForHeapStart());
    g_mirror.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_mirror.list->DrawInstanced(3, 1, 0, 0);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    g_mirror.list->ResourceBarrier(1, &barrier);
    g_mirror.list->Close();

    ID3D12CommandList* lists[] = { g_mirror.list.Get() };
    g_mirror.queue->ExecuteCommandLists(1, lists);

    g_mirror.consumed_value = available;
    g_mirror.last_draw_gen = available;
    g_mirror.queue->Signal(g_mirror.draw_fence.Get(), available);
    chain_for_present = g_mirror.swap_chain;
    }

    if (chain_for_present == nullptr) {
        return;
    }

    const HRESULT hr = chain_for_present->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        log_line("mirror: device removed on Present (0x%08lx) - closing", (unsigned long)hr);
        g_device_changed = true;
        return;
    }
    if (SUCCEEDED(hr)) {
        static bool s_first = false;
        if (!s_first) { s_first = true; log_line("mirror: first frame presented"); }
    } else if (hr != DXGI_ERROR_WAS_STILL_DRAWING) {
        static int s_fail = 0;
        if (s_fail++ < 5) log_line("mirror: Present failed 0x%08lx", (unsigned long)hr);
    }
}

static void toggle_mirror() {
    std::lock_guard<std::recursive_mutex> lock(g_mirror_mutex);
    g_mirror.hidden = !g_mirror.hidden.load();
    if (g_mirror.hwnd != nullptr) {
        ShowWindow(g_mirror.hwnd, g_mirror.hidden ? SW_HIDE : SW_SHOWNOACTIVATE);
    }
    log_line("mirror: hidden=%d", g_mirror.hidden ? 1 : 0);
}

// ---------------------------------------------------------------- plugin contract

static void on_present_cb() {
    static bool s_cb_entered = false;
    if (!s_cb_entered) {
        s_cb_entered = true;
        log_line("present cb: first call");
    }

    if (!g_config.enabled) return;

    const auto* data = g_param != nullptr ? g_param->renderer_data : nullptr;
    if (data == nullptr || data->swapchain == nullptr) {
        static bool s_null = false;
        if (!s_null) { s_null = true; log_line("present cb: no renderer data or swap chain yet"); }
        return;
    }

    auto* game_chain = static_cast<IDXGISwapChain*>(data->swapchain);

    // QueryInterface instead of static_cast: the pointer is opaque to us and casting it to
    // an interface the object may not implement would be undefined behaviour.
    static ComPtr<IDXGISwapChain3> cached_chain3;
    if (cached_chain3 == nullptr) {
        game_chain->QueryInterface(IID_PPV_ARGS(&cached_chain3));
    }
    auto* game_chain3 = cached_chain3.Get();

    // The current back buffer, not buffer 0: with the flip model those are different
    // buffers and only the current one holds the frame that is about to be presented.
    //
    // The reference is local on purpose. Holding a back buffer reference across frames
    // makes any ResizeBuffers fail with DXGI_ERROR_INVALID_CALL - which is exactly what the
    // mod does when it re-creates the swap chain, and what crashed the game.
    ComPtr<ID3D12Resource> frame_buffer;
    if (FAILED(game_chain->GetBuffer(game_chain3 != nullptr ? game_chain3->GetCurrentBackBufferIndex() : 0,
            IID_PPV_ARGS(&frame_buffer)))) {
        static bool s_getbuffer = false;
        if (!s_getbuffer) { s_getbuffer = true; log_line("present cb: GetBuffer failed"); }
        return;
    }
    auto* buffer = frame_buffer.Get();

    const auto desc = buffer->GetDesc();
    const bool portrait = desc.Height > desc.Width;

    static uint32_t portrait_streak = 0;
    portrait_streak = portrait ? portrait_streak + 1 : 0;
    const bool vr_stable = portrait_streak >= 30;

    if (vr_stable != g_vr_active) {
        log_line("present: vr %s after %u portrait frames", vr_stable ? "active" : "inactive", portrait_streak);
    }
    g_vr_active = vr_stable;

    auto* device = static_cast<ID3D12Device*>(data->device);
    g_device = device;
    g_game_queue = static_cast<ID3D12CommandQueue*>(data->command_queue);
    g_game_hwnd = [&] {
        DXGI_SWAP_CHAIN_DESC sc{};
        return SUCCEEDED(game_chain->GetDesc(&sc)) ? sc.OutputWindow : nullptr;
    }();

    auto* mirror_device = g_mirror_device.load();
    if (mirror_device != nullptr && device != nullptr && mirror_device != device) {
        g_device_changed = true;
    }

    g_frames_seen++;

    if (g_mirror_up && !g_mirror.hidden.load() && vr_stable) {
        static auto last_capture = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - last_capture >= std::chrono::milliseconds(33)) {
            last_capture = now;
            capture_frame(buffer, static_cast<UINT>(desc.Width), desc.Height, desc.Format);
        }
    }
}

static DWORD WINAPI mirror_thread(void*) {
    Sleep(2000);
    bool key_was_down = false;

    for (;;) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        // Hotkeys are polled before any VR/mirror state check: when VR is suspended the
        // mirror is closed, and the resume key must still work.
        const bool key_down = (GetAsyncKeyState(g_config.hide_key) & 0x8000) != 0;
        if (key_down && !key_was_down) {
            toggle_mirror();
        }
        key_was_down = key_down;

        static bool vr_key_was_down = false;
        const bool vr_key_down = (GetAsyncKeyState(g_config.vr_key) & 0x8000) != 0;
        if (vr_key_down && !vr_key_was_down) {
            toggle_vr_suspend();
        }
        vr_key_was_down = vr_key_down;

        if (g_combo_fired.exchange(false)) {
            // A held combo must not toggle twice; the edge detection handles repeats, this
            // guards against a double post from the frame callback.
            static auto last_combo = std::chrono::steady_clock::now() - std::chrono::seconds(1);
            const auto now = std::chrono::steady_clock::now();
            if (now - last_combo >= std::chrono::milliseconds(500)) {
                last_combo = now;
                toggle_vr_suspend();
            }
        }

        // Install the combo handler once the mod's Lua state exists and VR is running.
        if (!g_combo_installed && g_vr_active.load() && std::chrono::steady_clock::now() >= g_combo_retry_at) {
            auto* lua_state = g_lua.load();
            if (lua_state != nullptr) {
                if (g_param != nullptr && g_param->functions != nullptr && g_param->functions->lock_lua != nullptr) {
                    g_param->functions->lock_lua();
                }
                ensure_combo_installed(lua_state);
                if (g_param != nullptr && g_param->functions != nullptr && g_param->functions->unlock_lua != nullptr) {
                    g_param->functions->unlock_lua();
                }
            }
        }

        if (g_device_changed.exchange(false)) {
            destroy_mirror();
            log_line("mirror: rebuilt (device changed)");
        }

        // g_vr_suspended is set by our own hotkey: the mod keeps presenting frames while
        // VR is parked, so the back buffer may stay portrait and the shape check alone would
        // leave the mirror on screen.
        if (!g_config.enabled || !g_vr_active) {
            if (g_mirror.hwnd != nullptr) {
                destroy_mirror();
                log_line("mirror: closed (vr inactive)");
            }
            Sleep(100);
            continue;
        }

        if (g_mirror.hwnd == nullptr) {
            auto* device = g_device.load();
            HWND owner = g_game_hwnd.load();
            if (device == nullptr || owner == nullptr) { Sleep(50); continue; }
            if (!create_mirror(owner, device)) { Sleep(1000); continue; }
        }


        if (!g_mirror.hidden.load()) {
            draw_mirror();
        }

        if (g_config.probe_input) {
            static auto last_probe = std::chrono::steady_clock::now();
            const auto now = std::chrono::steady_clock::now();
            if (now - last_probe >= std::chrono::seconds(1)) {
                last_probe = now;
                auto* lua_state = g_lua.load();
                if (lua_state != nullptr) {
                    if (g_param != nullptr && g_param->functions != nullptr && g_param->functions->lock_lua != nullptr) {
                        g_param->functions->lock_lua();
                    }
                    probe_input(lua_state);
                    if (g_param != nullptr && g_param->functions != nullptr && g_param->functions->unlock_lua != nullptr) {
                        g_param->functions->unlock_lua();
                    }
                }
            }
        }

        Sleep(16);
    }

    return 0;
}

extern "C" __declspec(dllexport) void reframework_plugin_required_version(REFrameworkPluginVersion* version) {
    if (version == nullptr) return;
    version->major = 1;
    version->minor = 0;
    version->patch = 0;
}

extern "C" __declspec(dllexport) bool reframework_plugin_initialize(const REFrameworkPluginInitializeParam* param) {
    if (g_initialized.exchange(true)) {
        log_line("initialize: called twice, ignoring");
        return true;
    }

    g_param = param;
    load_config();

    const auto* data = param != nullptr ? param->renderer_data : nullptr;
    log_line("initialize: renderer=%d device=%p swapchain=%p queue=%p",
        data != nullptr ? data->renderer_type : -1,
        data != nullptr ? data->device : nullptr,
        data != nullptr ? data->swapchain : nullptr,
        data != nullptr ? data->command_queue : nullptr);

    if (!g_config.enabled) {
        // Fully inert: no callback, no thread, no window. This is what makes a disabled
        // run comparable with a run where the DLL is not installed at all.
        log_line("initialize: disabled by config, doing nothing");
        return true;
    }

    if (param != nullptr && param->functions != nullptr && param->functions->on_present != nullptr && param->functions->on_present(&on_present_cb)) {
        log_line("initialize: on_present registered");

        if (param->functions->on_lua_state_created != nullptr) {
            param->functions->on_lua_state_created(&on_lua_created);
        }
        if (param->functions->on_lua_state_destroyed != nullptr) {
            param->functions->on_lua_state_destroyed(&on_lua_destroyed);
        }
        CreateThread(nullptr, 0, &mirror_thread, nullptr, 0, nullptr);
        log_line("initialize: mirror thread started");
    } else {
        log_line("initialize: no on_present");
        return false;
    }

    return true;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}
