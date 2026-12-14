// cotw_dlss - theHunter: Call of the Wild flat-screen DLSS/DLAA, loaded as an XINPUT9_1_0.dll proxy.
// Replaces the engine's TAA resolve (found in Alex's RenderDoc capture, EID 32425) with NVIDIA DLSS (DLAA, in==out).
// Config: cotw_dlss.ini beside this DLL.  Log: cotw_dlss\cotw_dlss.log in the same (game) folder.
//
// How it works (all verified against probe builds T/U and the RenderDoc capture):
//  * the game's draw calls reach d3d11.dll's shared method BODIES but not the vtable slots a vtable patch would hit,
//    so Draw/Map/Unmap are hooked inline (MinHook) at the addresses read from a throw-away dummy context.
//  * Draw(3) with: 1 RTV R11G11B10 (no depth), PS t0/t1 R11G11B10 same size, t2 R16G16_FLOAT, t3 depth = TAA resolve.
//  * DLSS (NGX, D3D11) runs on t0 (colour) + t3 (depth, reversed-Z) + t2 (motion vectors, UV units, prev = uv - mv),
//    writes an RGBA16F UAV texture, and a tiny pixel shader copies it into the engine's own RTV by replacing the
//    resolve's pixel shader for that one draw (original VS/state untouched; PS + slot-0 SRV restored afterwards).
//  * jitter: the engine's 704-byte camera constant block (VS cb0) holds a jittered view-projection matrix at +0; the
//    NDC jitter is  jx = m0*m3+m4*m7+m8*m11,  jy = m1*m3+m5*m7+m9*m11  (m = 16 floats row-major as stored).
//    It is read CPU-side by hooking Map/Unmap of 704-byte buffers.
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <xinput.h>
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cmath>
#include <mutex>
#include <string>
#include <unordered_map>
#include "MinHook.h"
#include "nvsdk_ngx.h"
#include "nvsdk_ngx_helpers.h"

// ------------------------------------------------------------------ logging / config
static FILE* g_log; static std::mutex g_logMx;
static void L(const char* f, ...);
#define LV(...) do { if (g_cfg.logLevel >= 2) L(__VA_ARGS__); } while (0)
static void L(const char* f, ...) {
    std::lock_guard<std::mutex> lk(g_logMx);
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a; va_start(a, f); vfprintf(g_log, f, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
}
static struct Config {
    int   preset = 10;       // NGX render preset (10 = J; 0 = SDK default)
    int   outFmt11 = 1;         // DLSS output as R11G11B10_FLOAT (lighter) instead of RGBA16F
    int   skipNativePass2 = 1;  // upscale mode: do not run the engine's own render-size motion-blur pass (its output is only consumed by the replaced FSR upscale)
    int   logLevel = 1;         // 0 = no log file, 1 = minimal (start-up, errors, key presses), 2 = detailed
    int   perfLog = 0;          // 1 = log GPU time of our passes every 5 s
    int   engineExposure = 1;   // F3: feed DLSS the engine's own exposure (read from the global constant buffer) instead of DLSS auto-exposure
    int   enabled = 1;       // F9: runtime on/off
    int   upMode = 0;        // F1: 0 = DLSS upscale when the game renders below display size (FSR on), 1 = DLAA at render size only
    int   scopeFix = 1;      // End: sniper scope cross-hair fix
    int   lodBias = 1;       // Home: texture LOD bias
    float lodOffset = 0.0f;  // upscaling: added to log2(render/display)
    float lodOffsetDlaa = -0.15f;   // DLAA (render == display): the bias itself
    float reticleGain = 2.0f;       // scope cross-hair alpha gain (alpha = (a - 0.1) * gain)
} g_cfg;
static std::wstring g_dir;   // folder of this DLL (= the game folder)
static void LoadConfig() {
    const std::wstring s = g_dir + L"cotw_dlss.ini";
    auto gi = [&](const wchar_t* key, int d) { return (int)GetPrivateProfileIntW(L"cotw_dlss", key, d, s.c_str()); };
    auto gf = [&](const wchar_t* key, float d) { wchar_t b[64]; wchar_t def[64]; swprintf(def, 64, L"%g", d); GetPrivateProfileStringW(L"cotw_dlss", key, def, b, 64, s.c_str()); return (float)_wtof(b); };
    g_cfg.preset = gi(L"preset", 10); g_cfg.engineExposure = gi(L"engine_exposure", 1); g_cfg.upMode = !gi(L"dlss_upscaling", 1);
    g_cfg.outFmt11 = gi(L"output_r11g11b10", 1); g_cfg.skipNativePass2 = gi(L"skip_native_pass2", 1);
    g_cfg.lodBias = gi(L"lod_bias", 1); g_cfg.lodOffset = gf(L"lod_offset_upscaling", 0.0f); g_cfg.lodOffsetDlaa = gf(L"lod_offset_native", -0.15f);
    g_cfg.scopeFix = gi(L"scope_fix", 1); g_cfg.reticleGain = gf(L"reticle_gain", 2.0f); g_cfg.perfLog = gi(L"perf_log", 0); g_cfg.logLevel = gi(L"log_level", 1);
}

// ------------------------------------------------------------------ XInput forwarding
static HMODULE g_real;
static DWORD (WINAPI *r_get)(DWORD, XINPUT_STATE*);
static DWORD (WINAPI *r_set)(DWORD, XINPUT_VIBRATION*);
static DWORD (WINAPI *r_caps)(DWORD, DWORD, XINPUT_CAPABILITIES*);
static DWORD (WINAPI *r_guid)(DWORD, GUID*, GUID*);
extern "C" {
DWORD WINAPI Proxy_XInputGetState(DWORD i, XINPUT_STATE* s) { return r_get ? r_get(i, s) : ERROR_DEVICE_NOT_CONNECTED; }
DWORD WINAPI Proxy_XInputSetState(DWORD i, XINPUT_VIBRATION* v) { return r_set ? r_set(i, v) : ERROR_DEVICE_NOT_CONNECTED; }
DWORD WINAPI Proxy_XInputGetCapabilities(DWORD i, DWORD f, XINPUT_CAPABILITIES* c) { return r_caps ? r_caps(i, f, c) : ERROR_DEVICE_NOT_CONNECTED; }
DWORD WINAPI Proxy_XInputGetDSoundAudioDeviceGuids(DWORD i, GUID* a, GUID* b) { return r_guid ? r_guid(i, a, b) : ERROR_DEVICE_NOT_CONNECTED; }
}

// ------------------------------------------------------------------ tiny COM holder
template <class T> struct Ref {
    T* p = nullptr;
    Ref() {} ~Ref() { if (p) p->Release(); }
    Ref(const Ref&) = delete; Ref& operator=(const Ref&) = delete;
    T** put() { if (p) { p->Release(); p = nullptr; } return &p; }
    T* operator->() const { return p; } T* get() const { return p; } explicit operator bool() const { return p != nullptr; }
};

// ------------------------------------------------------------------ camera / jitter (from the 704-byte block)
static volatile LONG  g_camSeen = 0;
static volatile float g_jxNdc = 0.0f, g_jyNdc = 0.0f;
static void ProcessCamera(const float* m) {
    if (!(fabsf(m[15]) > 1.0f)) return;
    const float jx = m[0] * m[3] + m[4] * m[7] + m[8] * m[11];
    const float jy = m[1] * m[3] + m[5] * m[7] + m[9] * m[11];
    // a legal jitter is sub-pixel at 3840x2160 (<= 1.5 px): anything else is not the main camera
    if (!(fabsf(jx) * 1920.0f < 1.5f && fabsf(jy) * 1080.0f < 1.5f)) return;
    g_jxNdc = jx; g_jyNdc = jy;
    LONG n = InterlockedIncrement(&g_camSeen);
    (void)n;
}

// ------------------------------------------------------------------ inline hooks: Draw / Map / Unmap
typedef void    (STDMETHODCALLTYPE *PFN_Draw)(ID3D11DeviceContext*, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_Map)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
typedef void    (STDMETHODCALLTYPE *PFN_Unmap)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
static PFN_Draw o_draw; static PFN_Map o_map; static PFN_Unmap o_unmap;
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexed)(ID3D11DeviceContext*, UINT, UINT, INT); static PFN_DrawIndexed o_drawidx;
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexedInstanced)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT); static PFN_DrawIndexedInstanced o_drawidxi;
typedef void(STDMETHODCALLTYPE* PFN_PSSetSamplers)(ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState* const*); static PFN_PSSetSamplers o_pssamp;

static SRWLOCK g_cbLock = SRWLOCK_INIT; static std::unordered_map<void*, bool> g_is704;
static bool Is704(ID3D11Resource* r) {
    AcquireSRWLockShared(&g_cbLock);
    auto it = g_is704.find(r); bool known = it != g_is704.end(); bool v = known && it->second;
    ReleaseSRWLockShared(&g_cbLock);
    if (known) return v;
    bool is = false;
    D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) { D3D11_BUFFER_DESC bd; ((ID3D11Buffer*)r)->GetDesc(&bd); is = (bd.ByteWidth == 704); }
    AcquireSRWLockExclusive(&g_cbLock);
    if (g_is704.size() > 20000) g_is704.clear();
    g_is704[r] = is;
    ReleaseSRWLockExclusive(&g_cbLock);
    return is;
}
static thread_local ID3D11Resource* t_mapRes = nullptr; static thread_local void* t_mapPtr = nullptr;
static HRESULT STDMETHODCALLTYPE H_Map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP t, UINT fl, D3D11_MAPPED_SUBRESOURCE* pm) {
    HRESULT hr = o_map(c, r, sub, t, fl, pm);
    if (SUCCEEDED(hr) && pm && pm->pData && r && (t == D3D11_MAP_WRITE_DISCARD || t == D3D11_MAP_WRITE_NO_OVERWRITE || t == D3D11_MAP_WRITE) && Is704(r)) { t_mapRes = r; t_mapPtr = pm->pData; }
    return hr;
}
static void STDMETHODCALLTYPE H_Unmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
    if (r && r == t_mapRes && t_mapPtr) {
        float* mp = (float*)t_mapPtr; float m[16]; memcpy(m, mp, sizeof m); t_mapRes = nullptr; t_mapPtr = nullptr;
        ProcessCamera(m);
    }
    o_unmap(c, r, sub);
}

// ------------------------------------------------------------------ DLSS state
static bool g_failed = false, g_ngxInit = false;
static ID3D11Device* g_dev = nullptr;
static NVSDK_NGX_Parameter* g_caps = nullptr, *g_params = nullptr; static NVSDK_NGX_Handle* g_feature = nullptr;
static ID3D11Texture2D* g_outTex = nullptr; static ID3D11UnorderedAccessView* g_outUav = nullptr; static ID3D11ShaderResourceView* g_outSrv = nullptr; static ID3D11RenderTargetView* g_outRtv = nullptr;
static ID3D11PixelShader* g_copyPS = nullptr;
static ID3D11Texture2D* g_mvTex = nullptr; static ID3D11UnorderedAccessView* g_mvUav = nullptr; static ID3D11ShaderResourceView* g_mvSrv = nullptr;
static ID3D11ComputeShader* g_dilateCS = nullptr;
static UINT g_w = 0, g_h = 0, g_ow = 0, g_oh = 0;
static UINT g_rw = 0, g_rh = 0, g_dispW = 0, g_dispH = 0; static bool g_upActive = false; static const char* g_modeStr = "DLAA";
static UINT g_scW = 0, g_scH = 0;
static UINT g_frameId = 0, g_scopeFrame = (UINT)-1, g_scClearedId = (UINT)-1; static long g_scopeDraws = 0;
static ID3D11Resource* g_taaRes = nullptr; static volatile bool g_upLast = false; static bool g_lodIsUp = false; static volatile float g_lodBiasVal = 0.0f;
struct LdrTex; static ID3D11Resource* g_curLdrRes = nullptr; static LdrTex* g_curLdr = nullptr;
static const int kExpOffset = 720;   // byte offset of the engine exposure in the global constant buffer (GlobalConstants c45.x)
static float g_expo = 1.0f;
static ULONGLONG g_lastEval = 0; static long g_evals = 0, g_evalFails = 0;
static const unsigned long long kAppId = 0x434F5444ull;

static const char* NgxName(NVSDK_NGX_Result r) {
    switch (r) {
    case NVSDK_NGX_Result_Success: return "Success"; case NVSDK_NGX_Result_FAIL_FeatureNotSupported: return "FeatureNotSupported";
    case NVSDK_NGX_Result_FAIL_PlatformError: return "PlatformError"; case NVSDK_NGX_Result_FAIL_InvalidParameter: return "InvalidParameter";
    case NVSDK_NGX_Result_FAIL_NotInitialized: return "NotInitialized"; case NVSDK_NGX_Result_FAIL_UnsupportedInputFormat: return "UnsupportedInputFormat";
    case NVSDK_NGX_Result_FAIL_RWFlagMissing: return "RWFlagMissing"; case NVSDK_NGX_Result_FAIL_MissingInput: return "MissingInput";
    case NVSDK_NGX_Result_FAIL_UnableToInitializeFeature: return "UnableToInitializeFeature"; case NVSDK_NGX_Result_FAIL_OutOfDate: return "OutOfDate";
    case NVSDK_NGX_Result_FAIL_OutOfGPUMemory: return "OutOfGPUMemory"; case NVSDK_NGX_Result_FAIL_UnsupportedFormat: return "UnsupportedFormat";
    case NVSDK_NGX_Result_FAIL_UnableToWriteToAppDataPath: return "UnableToWriteToAppDataPath"; case NVSDK_NGX_Result_FAIL_Denied: return "Denied"; case NVSDK_NGX_Result_FAIL_UnsupportedParameter: return "UnsupportedParameter"; case NVSDK_NGX_Result_FAIL_NotImplemented: return "NotImplemented"; case NVSDK_NGX_Result_FAIL_FeatureAlreadyExists: return "FeatureAlreadyExists";
    default: return "other"; }
}
static void Fail(const char* why) { g_failed = true; L("DISABLED (engine TAA runs untouched from now on): %s", why); }

static bool EnsureCopyShader(ID3D11Device* dev) {
    if (g_copyPS) return true;
    static const char src[] = "Texture2D<float4> t0 : register(t0);\nfloat4 main(float4 p : SV_Position) : SV_Target { return t0.Load(int3(int2(p.xy), 0)); }\n";
    ID3DBlob* blob = nullptr; ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(src, sizeof src - 1, "copy", nullptr, nullptr, "main", "ps_5_0", 0, 0, &blob, &err);
    if (FAILED(hr) || !blob) { L("copy shader compile failed 0x%08x %s", (unsigned)hr, err ? (const char*)err->GetBufferPointer() : ""); if (err) err->Release(); return false; }
    hr = dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_copyPS);
    blob->Release(); if (err) err->Release();
    if (FAILED(hr)) { L("CreatePixelShader failed 0x%08x", (unsigned)hr); return false; }
    return true;
}
static void ReleaseFeature() {
    if (g_feature) { NVSDK_NGX_D3D11_ReleaseFeature(g_feature); g_feature = nullptr; }
    if (g_params) { NVSDK_NGX_D3D11_DestroyParameters(g_params); g_params = nullptr; }
    if (g_outSrv) { g_outSrv->Release(); g_outSrv = nullptr; }
    if (g_outRtv) { g_outRtv->Release(); g_outRtv = nullptr; }
    if (g_outUav) { g_outUav->Release(); g_outUav = nullptr; }
    if (g_outTex) { g_outTex->Release(); g_outTex = nullptr; }
    if (g_mvSrv) { g_mvSrv->Release(); g_mvSrv = nullptr; }
    if (g_mvUav) { g_mvUav->Release(); g_mvUav = nullptr; }
    if (g_mvTex) { g_mvTex->Release(); g_mvTex = nullptr; }
}
static NVSDK_NGX_PerfQuality_Value QualityFor(float sc, const char** nm) {
    if (sc >= 0.95f) { *nm = "DLAA"; return NVSDK_NGX_PerfQuality_Value_DLAA; }
    if (sc >= 0.72f) { *nm = "UltraQuality"; return NVSDK_NGX_PerfQuality_Value_UltraQuality; }
    if (sc >= 0.62f) { *nm = "Quality"; return NVSDK_NGX_PerfQuality_Value_MaxQuality; }
    if (sc >= 0.54f) { *nm = "Balanced"; return NVSDK_NGX_PerfQuality_Value_Balanced; }
    if (sc >= 0.40f) { *nm = "Performance"; return NVSDK_NGX_PerfQuality_Value_MaxPerf; }
    *nm = "UltraPerformance"; return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
}
static bool EnsureDlss(ID3D11DeviceContext* ctx, ID3D11Device* dev, UINT w, UINT h, UINT ow, UINT oh) {
    if (g_feature && g_w == w && g_h == h && g_ow == ow && g_oh == oh) return true;
    static ULONGLONG nextTry = 0; if (GetTickCount64() < nextTry) return false;
    if (g_feature) { L("resolution changed %ux%u(->%ux%u) -> %ux%u(->%ux%u): recreating DLSS feature", g_w, g_h, g_ow, g_oh, w, h, ow, oh); ReleaseFeature(); }
    if (!g_ngxInit) {
        g_ngxInit = true;
        std::wstring dir;
        if (g_cfg.logLevel > 0) { dir = g_dir + L"cotw_dlss\\ngx"; CreateDirectoryW((g_dir + L"cotw_dlss").c_str(), nullptr); }
        else { wchar_t tp[MAX_PATH]; GetTempPathW(MAX_PATH, tp); dir = std::wstring(tp) + L"cotw_dlss_ngx"; }
        CreateDirectoryW(dir.c_str(), nullptr);
        NVSDK_NGX_Result r = NVSDK_NGX_D3D11_Init(kAppId, dir.c_str(), dev);
        if (NVSDK_NGX_FAILED(r)) { char b[160]; snprintf(b, sizeof b, "NGX init failed: %s (0x%08X) - is nvngx_dlss.dll beside theHunterCotW_F.exe?", NgxName(r), (unsigned)r); Fail(b); return false; }
        L("NGX initialised");
        g_dev = dev; dev->AddRef();
        r = NVSDK_NGX_D3D11_GetCapabilityParameters(&g_caps);
        int avail = 0; if (NVSDK_NGX_SUCCEED(r) && g_caps) g_caps->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &avail);
        if (!avail) { Fail("DLSS not available on this GPU/driver"); return false; }
        L("DLSS is available");
    }
    NVSDK_NGX_Result r = NVSDK_NGX_D3D11_AllocateParameters(&g_params);
    if (NVSDK_NGX_FAILED(r) || !g_params) { Fail("AllocateParameters failed"); return false; }
    if (g_cfg.preset) {
        NVSDK_NGX_Parameter_SetUI(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, (unsigned)g_cfg.preset);
        NVSDK_NGX_Parameter_SetUI(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, (unsigned)g_cfg.preset);
        NVSDK_NGX_Parameter_SetUI(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, (unsigned)g_cfg.preset);
        NVSDK_NGX_Parameter_SetUI(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, (unsigned)g_cfg.preset);
        NVSDK_NGX_Parameter_SetUI(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, (unsigned)g_cfg.preset);
        NVSDK_NGX_Parameter_SetUI(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, (unsigned)g_cfg.preset);
    }
    NVSDK_NGX_DLSS_Create_Params cp{};
    const char* qn = "DLAA";
    cp.Feature.InWidth = w; cp.Feature.InHeight = h; cp.Feature.InTargetWidth = ow; cp.Feature.InTargetHeight = oh;
    cp.Feature.InPerfQualityValue = QualityFor((float)w / (float)ow, &qn);
    cp.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted
        | (!g_cfg.engineExposure ? NVSDK_NGX_DLSS_Feature_Flags_AutoExposure : 0)
        | ((w < ow || h < oh) ? NVSDK_NGX_DLSS_Feature_Flags_MVLowRes : 0);   // MVs/depth are render-size when upscaling
    {   // the quality value is only a hint (dimensions are explicit); if a value is refused, try the neighbours
        const NVSDK_NGX_PerfQuality_Value order[5] = { cp.Feature.InPerfQualityValue, NVSDK_NGX_PerfQuality_Value_MaxQuality, NVSDK_NGX_PerfQuality_Value_Balanced, NVSDK_NGX_PerfQuality_Value_MaxPerf, NVSDK_NGX_PerfQuality_Value_DLAA };
        NVSDK_NGX_Result cr = NVSDK_NGX_Result_FAIL_InvalidParameter; g_feature = nullptr;
        for (int k = 0; k < 5 && (!g_feature || NVSDK_NGX_FAILED(cr)); k++) {
            if (k > 0 && order[k] == order[0]) continue;
            cp.Feature.InPerfQualityValue = order[k];
            cr = NGX_D3D11_CREATE_DLSS_EXT(ctx, &g_feature, g_params, &cp);
            if (NVSDK_NGX_FAILED(cr)) { L("CreateFeature with quality value %d failed: %s (0x%08X)", (int)order[k], NgxName(cr), (unsigned)cr); g_feature = nullptr; }
            else { if (k > 0) L("CreateFeature succeeded with fallback quality value %d", (int)order[k]); break; }
        }
        if (!g_feature) {
            L("CreateFeature failed for render %ux%u -> %ux%u with every quality value; engine TAA/FSR runs, retrying in 3 s", w, h, ow, oh);
            NVSDK_NGX_D3D11_DestroyParameters(g_params); g_params = nullptr; nextTry = GetTickCount64() + 3000; return false;
        }
    }
    D3D11_TEXTURE2D_DESC td{}; td.Width = ow; td.Height = oh; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (g_cfg.outFmt11) td.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &g_outTex)) || FAILED(dev->CreateRenderTargetView(g_outTex, nullptr, &g_outRtv)) || FAILED(dev->CreateUnorderedAccessView(g_outTex, nullptr, &g_outUav)) || FAILED(dev->CreateShaderResourceView(g_outTex, nullptr, &g_outSrv))) {
        Fail("could not create the DLSS output texture"); return false; }
    {   // dilated velocity (nearest depth in the 3x3 neighbourhood, like the engine's own TAA does)
        D3D11_TEXTURE2D_DESC md = td; md.Width = w; md.Height = h; md.Format = DXGI_FORMAT_R16G16_FLOAT;
        if (FAILED(dev->CreateTexture2D(&md, nullptr, &g_mvTex)) || FAILED(dev->CreateUnorderedAccessView(g_mvTex, nullptr, &g_mvUav)) || FAILED(dev->CreateShaderResourceView(g_mvTex, nullptr, &g_mvSrv))) {
            Fail("could not create the dilated velocity texture"); return false; }
        if (!g_dilateCS) {
            static const char cs[] =
                "Texture2D<float> D : register(t0);\nTexture2D<float2> V : register(t1);\nTexture2D<float4> MA : register(t2);\nTexture2D<float4> MB : register(t3);\nRWTexture2D<float2> O : register(u0);\n"
                "[numthreads(8,8,1)] void main(uint3 id : SV_DispatchThreadID) {\n"
                " uint w, h; D.GetDimensions(w, h); if (id.x >= w || id.y >= h) return;\n"
                " int2 best = int2(id.xy); float bd = D.Load(int3(best, 0));\n"
                " for (int y = -1; y <= 1; y++) for (int x = -1; x <= 1; x++) {\n"
                "  int2 p = clamp(int2(id.xy) + int2(x, y), int2(0, 0), int2(w - 1, h - 1)); float d = D.Load(int3(p, 0));\n"
                "  if (d > bd) { bd = d; best = p; } }\n"
                " float2 v = V.Load(int3(best, 0));\n"
                " uint rw, rh; MA.GetDimensions(rw, rh);\n"
                " if (rw > 1) { float2 sc = float2(rw, rh) / float2(w, h); int2 o0 = int2(floor(float2(id.xy) * sc)); int2 o1 = min(int2(floor((float2(id.xy) + 1.0) * sc - 0.001)), int2(rw - 1, rh - 1));\n"
                "  float al = max(max(MA.Load(int3(o0, 0)).w, MA.Load(int3(o1.x, o0.y, 0)).w), max(MA.Load(int3(o0.x, o1.y, 0)).w, MA.Load(int3(o1, 0)).w)); if (al > 0.3) v = float2(0, 0); }\n"
                "  O[id.xy] = v; }\n";
            ID3DBlob* blob = nullptr; ID3DBlob* err = nullptr;
            HRESULT hr = D3DCompile(cs, sizeof cs - 1, "dilate", nullptr, nullptr, "main", "cs_5_0", 0, 0, &blob, &err);
            if (FAILED(hr) || !blob) { L("dilate shader compile failed 0x%08x %s", (unsigned)hr, err ? (const char*)err->GetBufferPointer() : ""); if (err) err->Release(); Fail("dilate shader"); return false; }
            hr = dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_dilateCS); blob->Release(); if (err) err->Release();
            if (FAILED(hr)) { Fail("CreateComputeShader (dilate)"); return false; }
        }
    }
    g_w = w; g_h = h; g_ow = ow; g_oh = oh;
    L("DLSS feature created: render %ux%u -> output %ux%u, quality %s (flags: HDR|DepthInverted%s, preset %d)", w, h, ow, oh, qn, g_cfg.engineExposure ? "|EngineExposure" : "|AutoExposure", g_cfg.preset);
    return true;
}

// the NGX D3D11 path is compute: save/restore the compute stage so the engine's later dispatches see what they expect
struct CsState {
    ID3D11ComputeShader* cs = nullptr; ID3D11Buffer* cb[4] = {}; ID3D11ShaderResourceView* srv[8] = {}; ID3D11UnorderedAccessView* uav[4] = {}; ID3D11SamplerState* smp[4] = {};
    void Save(ID3D11DeviceContext* c) { c->CSGetShader(&cs, nullptr, nullptr); c->CSGetConstantBuffers(0, 4, cb); c->CSGetShaderResources(0, 8, srv); c->CSGetUnorderedAccessViews(0, 4, uav); c->CSGetSamplers(0, 4, smp); }
    void Restore(ID3D11DeviceContext* c) {
        UINT keep[4] = { (UINT)-1, (UINT)-1, (UINT)-1, (UINT)-1 };
        c->CSSetShader(cs, nullptr, 0); c->CSSetConstantBuffers(0, 4, cb); c->CSSetShaderResources(0, 8, srv); c->CSSetUnorderedAccessViews(0, 4, uav, keep); c->CSSetSamplers(0, 4, smp);
        if (cs) cs->Release(); for (auto p : cb) if (p) p->Release(); for (auto p : srv) if (p) p->Release(); for (auto p : uav) if (p) p->Release(); for (auto p : smp) if (p) p->Release();
    }
};

static bool TexDesc(ID3D11ShaderResourceView* v, Ref<ID3D11Resource>& res, D3D11_TEXTURE2D_DESC& d) {
    if (!v) return false; v->GetResource(res.put()); if (!res) return false;
    Ref<ID3D11Texture2D> t; if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)t.put())) || !t) return false;
    t->GetDesc(&d); return true;
}

// Returns true when it drew the resolve itself (caller must NOT draw the original).
static bool g_layerOk = false;
static void PollHotkeys() {   // F9 = DLSS on/off, F8 = cycle render preset (J, E, F, K, L, M)
    static ULONGLONG lastPoll = 0; const ULONGLONG now = GetTickCount64();
    if (now - lastPoll < 30) return; lastPoll = now;
    HWND fg = GetForegroundWindow(); DWORD pid = 0; if (fg) GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId()) return;
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000)) return;   // Ctrl+Alt+Fx belong to the DLSS dev DLL
    static bool d9 = false, d8 = false;
    const bool k9 = (GetAsyncKeyState(VK_F9) & 0x8000) != 0, k8 = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    if (k9 && !d9) { g_cfg.enabled = !g_cfg.enabled; L("F9: DLSS %s", g_cfg.enabled ? "ON" : "OFF (engine TAA)"); }
    if (k8 && !d8) { { static const int cyc[] = { 10, 5, 6, 11, 12, 13 }; int n = 0; for (int i = 0; i < 6; i++) if (cyc[i] == g_cfg.preset) n = i + 1; g_cfg.preset = cyc[n % 6]; } ReleaseFeature(); L("F8: preset -> %d (5=E 6=F 10=J 11=K 12=L 13=M)", g_cfg.preset); }
    d9 = k9; d8 = k8;
}
// ------------------------------------------------------------------ GPU timing (perf_log=1): 0 = DLSS (dilation + evaluate), 1 = composite replay at display size, 2 = next pass replay
struct PerfSlot { ID3D11Query* dj[3] = {}; ID3D11Query* t0[3] = {}; ID3D11Query* t1[3] = {}; bool used[3] = {}; };
static PerfSlot g_perf[6]; static bool g_perfInit = false; static unsigned g_perfF = 0; static int g_sideIdx = 0; static double g_perfSum[3] = {}; static long g_perfN[3] = {}; static ULONGLONG g_perfLast = 0;
static void PerfFrame(ID3D11DeviceContext* c) {
    if (!g_cfg.perfLog) return;
    ID3D11Device* dev = nullptr; c->GetDevice(&dev); if (!dev) return;
    if (!g_perfInit) {
        g_perfInit = true; D3D11_QUERY_DESC qd{};
        for (auto& p : g_perf) for (int k = 0; k < 3; k++) { qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT; dev->CreateQuery(&qd, &p.dj[k]); qd.Query = D3D11_QUERY_TIMESTAMP; dev->CreateQuery(&qd, &p.t0[k]); dev->CreateQuery(&qd, &p.t1[k]); }
    }
    dev->Release();
    ++g_perfF; g_sideIdx = 0;
    PerfSlot& p = g_perf[g_perfF % 6];   // results of this slot's previous use (6 frames ago)
    for (int k = 0; k < 3; k++) if (p.used[k]) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj; UINT64 a = 0, b = 0;
        if (c->GetData(p.dj[k], &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && c->GetData(p.t0[k], &a, 8, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && c->GetData(p.t1[k], &b, 8, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && !dj.Disjoint && dj.Frequency) {
            g_perfSum[k] += 1000.0 * (double)(b - a) / (double)dj.Frequency; ++g_perfN[k];
        }
        p.used[k] = false;
    }
    const ULONGLONG now = GetTickCount64();
    if (now - g_perfLast > 5000) {
        if (g_perfLast && g_perfN[0] > 0) L("GPU ms (avg of %ld frames): DLSS dilation+evaluate %.3f | composite replay at display size %.3f | next-pass replay %.3f | total %.3f", g_perfN[0], g_perfSum[0] / g_perfN[0], g_perfN[1] ? g_perfSum[1] / g_perfN[1] : 0.0, g_perfN[2] ? g_perfSum[2] / g_perfN[2] : 0.0, g_perfSum[0] / g_perfN[0] + (g_perfN[1] ? g_perfSum[1] / g_perfN[1] : 0.0) + (g_perfN[2] ? g_perfSum[2] / g_perfN[2] : 0.0));
        for (int k = 0; k < 3; k++) { g_perfSum[k] = 0; g_perfN[k] = 0; } g_perfLast = now;
    }
}
static void PerfBegin(ID3D11DeviceContext* c, int k) { if (!g_cfg.perfLog || !g_perfInit) return; PerfSlot& p = g_perf[g_perfF % 6]; if (!p.dj[k] || p.used[k]) return; c->Begin(p.dj[k]); c->End(p.t0[k]); }
static void PerfEnd(ID3D11DeviceContext* c, int k) { if (!g_cfg.perfLog || !g_perfInit) return; PerfSlot& p = g_perf[g_perfF % 6]; if (!p.dj[k] || p.used[k]) return; c->End(p.t1[k]); c->End(p.dj[k]); p.used[k] = true; }

// ------------------------------------------------------------------ engine exposure
// The tonemap pass multiplies the scene colour by cbConsts.Consts[2].x; the same number sits in the global constant buffer (GlobalConstants c45.x, the buffer the
// TAA resolve has at PS cb0). We copy that float to a CPU-readable staging buffer (read one frame later, no stall) and give DLSS a 1x1 exposure texture.
static ID3D11Buffer* g_expStage[3] = {}; static unsigned g_expFrame = 0; static ID3D11Texture2D* g_expTex = nullptr; static bool g_expValid = false;
static void ReadEngineExposure(ID3D11DeviceContext* c, ID3D11Device* dev) {
    if (!g_expStage[0]) {
        D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_STAGING; bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (int i = 0; i < 3; i++) if (FAILED(dev->CreateBuffer(&bd, nullptr, &g_expStage[i]))) return;
    }
    const unsigned f = g_expFrame++;
    ID3D11Buffer* rd = g_expStage[(f + 1) % 3];   // written two frames ago
    D3D11_MAPPED_SUBRESOURCE m;
    if (f >= 3 && SUCCEEDED(c->Map(rd, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
        float v = *(const float*)m.pData; c->Unmap(rd, 0);
        if (v > 1e-6f && v < 1000.0f) {
            static int logged = 0; if (!g_expValid || (fabsf(v - g_expo) > 0.2f * g_expo && logged < 40)) { ++logged; LV("engine exposure value %.6g", v); }
            g_expo = v; g_expValid = true;
        } else g_expValid = false;
    }
    ID3D11Buffer* cb = nullptr; c->PSGetConstantBuffers(0, 1, &cb);
    if (cb) {
        D3D11_BUFFER_DESC d; cb->GetDesc(&d);
        if ((int)d.ByteWidth >= kExpOffset + 16) { D3D11_BOX b{}; b.left = (UINT)kExpOffset; b.right = b.left + 16; b.bottom = 1; b.back = 1; c->CopySubresourceRegion(g_expStage[f % 3], 0, 0, 0, 0, cb, 0, &b); }
        cb->Release();
    }
}
static ID3D11Resource* ExposureTexture(ID3D11DeviceContext* c, ID3D11Device* dev) {
    if (!g_cfg.engineExposure || !g_expValid) return nullptr;
    if (!g_expTex) {
        D3D11_TEXTURE2D_DESC td{}; td.Width = 1; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R32_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &g_expTex))) return nullptr;
    }
    c->UpdateSubresource(g_expTex, 0, nullptr, &g_expo, 4, 4);
    return g_expTex;
}
// ------------------------------------------------------------------ scope / reticle at full size
// The scope material (lens refraction + painted cross-hair) reads the scene colour, writes no depth and no velocity, so its screen-fixed cross-hair inherits
// the camera motion of the world behind it and DLSS smears it (and fades its thin lines). We replay those draws at OUTPUT size twice into scratch targets
// (scene colour forced black = a, white = b). Where the scope layer is opaque (cross-hair, body) a == b, where it is clear glass b - a is the transmission T.
// The cross-hair alpha is 1 - (b-a)/Tmax with Tmax the largest (b-a) nearby; its colour follows from a. That layer (g_retTex) is used to (1) zero the motion
// vectors of those pixels and (2) be blended crisply over the DLSS output.
struct ScopeRT { ID3D11Texture2D* tex[3] = {}; ID3D11RenderTargetView* rtv[3] = {}; ID3D11ShaderResourceView* srv[3] = {}; UINT w = 0, h = 0; };   // 0 = a, 1 = b, 2 = layer (rgb + alpha)
static unsigned g_scopeSkip = 0; static ScopeRT g_sc; static ID3D11ShaderResourceView* g_blackSrv = nullptr;
static ID3D11PixelShader* g_retPS = nullptr; static ID3D11PixelShader* g_retPS2 = nullptr; static ID3D11BlendState* g_retBlend = nullptr;
static std::mutex g_psMu; struct NegEnt { int n = 0; ULONGLONG t = 0; }; static std::unordered_map<ID3D11PixelShader*, NegEnt> g_psNeg;
static void FreeScopeRT() { for (int k = 0; k < 3; k++) { if (g_sc.srv[k]) g_sc.srv[k]->Release(); if (g_sc.rtv[k]) g_sc.rtv[k]->Release(); if (g_sc.tex[k]) g_sc.tex[k]->Release(); } g_sc = ScopeRT(); }
static ID3D11PixelShader* CompilePS(ID3D11Device* dev, const char* src, size_t n, const char* name) {
    ID3DBlob* blob = nullptr; ID3DBlob* err = nullptr; ID3D11PixelShader* ps = nullptr;
    HRESULT hr = D3DCompile(src, n, name, nullptr, nullptr, "main", "ps_5_0", 0, 0, &blob, &err);
    if (FAILED(hr) || !blob) { L("%s shader compile failed %s", name, err ? (const char*)err->GetBufferPointer() : ""); if (err) err->Release(); return nullptr; }
    hr = dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &ps); blob->Release(); if (err) err->Release();
    return SUCCEEDED(hr) ? ps : nullptr;
}
static ID3D11ShaderResourceView* g_whiteSrv = nullptr;
static bool EnsureScopeRT(ID3D11Device* dev) {
    if (!g_scW || !g_scH) return false;
    if (!g_whiteSrv) {
        D3D11_TEXTURE2D_DESC td{}; td.Width = 1; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const unsigned px = 0xFFFFFFFFu; D3D11_SUBRESOURCE_DATA sd{ &px, 4, 4 }; ID3D11Texture2D* t = nullptr;
        if (SUCCEEDED(dev->CreateTexture2D(&td, &sd, &t))) { dev->CreateShaderResourceView(t, nullptr, &g_whiteSrv); t->Release(); }
    }
    if (!g_blackSrv) {
        D3D11_TEXTURE2D_DESC td{}; td.Width = 1; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const unsigned px = 0; D3D11_SUBRESOURCE_DATA sd{ &px, 4, 4 };
        ID3D11Texture2D* t = nullptr; if (FAILED(dev->CreateTexture2D(&td, &sd, &t))) return false;
        HRESULT hr = dev->CreateShaderResourceView(t, nullptr, &g_blackSrv); t->Release(); if (FAILED(hr)) return false;
    }
    if (!g_retPS) {
        static const char src[] =
            "Texture2D<float4> A : register(t0); Texture2D<float4> B : register(t1);\n"
            "bool outside(float3 a, float3 b) { return max(a.r, max(a.g, a.b)) < 1e-6 && abs(dot(b, float3(1, 1, 1) / 3.0) - 0.4) < 0.003; }\n"
            "float4 main(float4 p : SV_Position) : SV_Target {\n"
            " uint w, h; A.GetDimensions(w, h); int2 q = int2(p.xy); float3 a = A.Load(int3(q, 0)).rgb, b = B.Load(int3(q, 0)).rgb;\n"
            " if (outside(a, b)) return float4(0, 0, 0, 0);\n"
            " float t0 = dot(b - a, float3(1, 1, 1) / 3.0); float Tm = t0; float3 an = a;\n"
            " [unroll] for (int dy = -6; dy <= 6; dy += 2) [unroll] for (int dx = -6; dx <= 6; dx += 2) {\n"
            "  int2 pp = clamp(q + int2(dx, dy), int2(0, 0), int2(w - 1, h - 1)); float3 an2 = A.Load(int3(pp, 0)).rgb, bn2 = B.Load(int3(pp, 0)).rgb;\n"
            "  if (outside(an2, bn2)) continue; float tn = dot(bn2 - an2, float3(1, 1, 1) / 3.0); if (tn > Tm) { Tm = tn; an = an2; } }\n"
            " if (Tm < 0.02) return float4(0, 0, 0, 0);\n"
            " float al = saturate(1.0 - t0 / Tm); if (al < 0.02) return float4(0, 0, 0, 0);\n"
            " return float4(max((a - (1.0 - al) * an) / al, 0.0), al); }\n";
        g_retPS = CompilePS(dev, src, sizeof src - 1, "reticle-build"); if (!g_retPS) return false;
        char src2[400]; snprintf(src2, sizeof src2, "Texture2D<float4> R : register(t0);\nfloat4 main(float4 p : SV_Position) : SV_Target { float4 v = R.Load(int3(int2(p.xy), 0)); v.a = saturate((v.a - 0.1) * %.3f); return v; }\n", g_cfg.reticleGain);
        g_retPS2 = CompilePS(dev, src2, strlen(src2), "reticle-blend"); if (!g_retPS2) return false;
        D3D11_BLEND_DESC bd{}; bd.RenderTarget[0].BlendEnable = TRUE; bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA; bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD; bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO; bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE; bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(dev->CreateBlendState(&bd, &g_retBlend))) return false;
    }
    if (g_sc.tex[0] && (g_sc.w != g_scW || g_sc.h != g_scH)) FreeScopeRT();
    if (!g_sc.tex[0]) {
        D3D11_TEXTURE2D_DESC td{}; td.Width = g_scW; td.Height = g_scH; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        for (int k = 0; k < 3; k++) {
            
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &g_sc.tex[k])) || FAILED(dev->CreateRenderTargetView(g_sc.tex[k], nullptr, &g_sc.rtv[k])) || FAILED(dev->CreateShaderResourceView(g_sc.tex[k], nullptr, &g_sc.srv[k]))) { FreeScopeRT(); return false; }
        }
        g_sc.w = g_scW; g_sc.h = g_scH;
    }
    return true;
}
// returns true if it recognised a scope draw and has already issued the real draw
template <class F> static bool ScopeReplay(ID3D11DeviceContext* c, F issue) {
    if (!g_cfg.scopeFix || !g_upLast || !g_rw || !g_scW || g_failed || c->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return false;
    Ref<ID3D11PixelShader> ps; c->PSGetShader(ps.put(), nullptr, nullptr); if (!ps) return false;
    // negative cache: a shader that does not look like the scope material is skipped for 2 s after 3 misses (then re-checked), so one odd draw can never disable the fix for good
    { std::lock_guard<std::mutex> lk(g_psMu); auto it = g_psNeg.find(ps.get()); if (it != g_psNeg.end() && it->second.n >= 3) { if (GetTickCount64() - it->second.t < 2000) return false; it->second.n = 0; } }
    auto neg = [&](int line) { std::lock_guard<std::mutex> lk(g_psMu); auto& e = g_psNeg[ps.get()]; e.n++; e.t = GetTickCount64(); static int logged = 0; if (g_scopeDraws > 0 && logged < 20) { ++logged; LV("scope fix: draw rejected (check at line %d)", line); } return false; };
    ID3D11RenderTargetView* rt[2] = {}; Ref<ID3D11DepthStencilView> dsv; c->OMGetRenderTargets(2, rt, dsv.put());
    struct Rel { ID3D11RenderTargetView** r; ~Rel() { for (int i = 0; i < 2; i++) if (r[i]) r[i]->Release(); } } rel{ rt };
    if (!rt[0] || !rt[1] || !dsv) return neg(__LINE__);
    Ref<ID3D11Resource> r0, r1; rt[0]->GetResource(r0.put()); rt[1]->GetResource(r1.put());
    Ref<ID3D11Texture2D> t0, t1; if (!r0 || !r1 || FAILED(r0->QueryInterface(__uuidof(ID3D11Texture2D), (void**)t0.put())) || FAILED(r1->QueryInterface(__uuidof(ID3D11Texture2D), (void**)t1.put()))) return neg(__LINE__);
    D3D11_TEXTURE2D_DESC d0, d1; t0->GetDesc(&d0); t1->GetDesc(&d1);
    if (d0.Format != DXGI_FORMAT_R11G11B10_FLOAT || (d1.Format != DXGI_FORMAT_R16G16_TYPELESS && d1.Format != DXGI_FORMAT_R16G16_FLOAT)) return neg(__LINE__);
    if (d0.Width != g_rw || d1.Width != g_rw) return false;   // render scale just changed (FSR switch): not a structural mismatch, never blacklist
    ID3D11ShaderResourceView* sv[6] = {}; c->PSGetShaderResources(0, 6, sv);
    struct RelS { ID3D11ShaderResourceView** s; ~RelS() { for (int i = 0; i < 6; i++) if (s[i]) s[i]->Release(); } } relS{ sv };
    Ref<ID3D11Resource> a; D3D11_TEXTURE2D_DESC da{}, d4{}; Ref<ID3D11Resource> b;
    if (!TexDesc(sv[1], a, da) || da.Format != DXGI_FORMAT_R11G11B10_FLOAT || a.get() == r0.get()) return neg(__LINE__);
    if (da.Width != g_rw) return false;   // reads a copy of the scene colour
    if (!TexDesc(sv[4], b, d4) || (d4.Format != DXGI_FORMAT_BC3_UNORM && d4.Format != DXGI_FORMAT_BC3_UNORM_SRGB)) return neg(__LINE__);       // reticle texture slot
    Ref<ID3D11Device> dev; c->GetDevice(dev.put()); if (!dev || !EnsureScopeRT(dev.get())) return false;
    if (g_scClearedId != g_frameId) { const float lo[4] = { 0, 0, 0, 0 }, hi[4] = { 0.4f, 0.4f, 0.4f, 0 }; c->ClearRenderTargetView(g_sc.rtv[0], lo); c->ClearRenderTargetView(g_sc.rtv[1], hi); g_scClearedId = g_frameId; }
    { std::lock_guard<std::mutex> lk(g_psMu); g_psNeg[ps.get()].n = 0; }
    g_scopeFrame = g_frameId; if (++g_scopeDraws == 1) { Ref<ID3D11Resource> r5; D3D11_TEXTURE2D_DESC d5{}; const bool has5 = sv[5] && TexDesc(sv[5], r5, d5); L("scope fix: scope draw recognised (replayed at %ux%u). scene copy %ux%u, slot4 fmt %u %ux%u, slot5 %s fmt %u %ux%u", g_scW, g_scH, da.Width, da.Height, (unsigned)d4.Format, d4.Width, d4.Height, has5 ? "present" : "empty", (unsigned)d5.Format, d5.Width, d5.Height); }
    ID3D11ShaderResourceView* old1 = sv[1];
    UINT nvp = 1; D3D11_VIEWPORT ovp{}; c->RSGetViewports(&nvp, &ovp); UINT nsc = 1; D3D11_RECT osc{}; c->RSGetScissorRects(&nsc, &osc);
    // the engine draws the scope with the TAA jitter; the crisp layer is blended over an un-jittered DLSS output, so undo the jitter here (else the cross-hair shakes, more at low render scales)
    const float jdx = -g_jxNdc * 0.5f * (float)g_scW, jdy = g_jyNdc * 0.5f * (float)g_scH;
    D3D11_VIEWPORT vp{ jdx, jdy, (float)g_scW, (float)g_scH, 0.0f, 1.0f }; D3D11_RECT full{ 0, 0, (LONG)g_scW, (LONG)g_scH };
    c->RSSetViewports(1, &vp); c->RSSetScissorRects(1, &full);
    for (int pass = 0; pass < 2; pass++) {
        ID3D11ShaderResourceView* bg = pass ? g_whiteSrv : g_blackSrv;
        c->PSSetShaderResources(1, 1, &bg); c->OMSetRenderTargets(1, &g_sc.rtv[pass], nullptr);
        issue();
    }
    if (nvp) c->RSSetViewports(nvp, &ovp); if (nsc) c->RSSetScissorRects(nsc, &osc);
    c->OMSetRenderTargets(2, rt, dsv.get()); c->PSSetShaderResources(1, 1, &old1);
    // The second scope draw (runtime 2048 R8G8B8A8 map in slot 5 = IDMap) paints the cross-hair. For the DLSS input that map is replaced by black so the
    // lens refraction / chromatic aberration / distortion stay exactly as the engine draws them, but the cross-hair is not in the input (no smear).
    // The A/B layer replayed above (with the real map) is blended crisp over the DLSS output instead.
    bool swap = false;
    { Ref<ID3D11Resource> r5; D3D11_TEXTURE2D_DESC d5{}; if (sv[5] && TexDesc(sv[5], r5, d5) && d5.Format == DXGI_FORMAT_R8G8B8A8_UNORM && d5.Width >= 1024) swap = true; }
    if (swap) {
        static int n = 0; if (++n == 1) LV("scope fix: cross-hair map replaced by black in the DLSS input");
        g_scopeSkip = g_frameId; c->PSSetShaderResources(5, 1, &g_blackSrv); issue(); c->PSSetShaderResources(5, 1, &sv[5]);
    } else issue();
    return true;
}
static void STDMETHODCALLTYPE H_DrawIndexed(ID3D11DeviceContext* c, UINT n, UINT st, INT bv) {
    if (!ScopeReplay(c, [&]() { o_drawidx(c, n, st, bv); })) o_drawidx(c, n, st, bv);
}
static void STDMETHODCALLTYPE H_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT n, UINT inst, UINT st, INT bv, UINT si) {
    if (!ScopeReplay(c, [&]() { o_drawidxi(c, n, inst, st, bv, si); })) o_drawidxi(c, n, inst, st, bv, si);
}
// fullscreen helper for the TAA stage (engine fullscreen VS is bound): draw `ps` reading in[0..n) into `rtvOut` at output size, optionally blended
static void LayerPass(ID3D11DeviceContext* c, ID3D11ShaderResourceView* const* restoreSrv, int nRestore, ID3D11PixelShader* ps, ID3D11ShaderResourceView* const* in, int nIn, ID3D11RenderTargetView* rtvOut, bool blend, UINT vcount, UINT start) {
    Ref<ID3D11PixelShader> old; c->PSGetShader(old.put(), nullptr, nullptr);
    ID3D11RenderTargetView* oldRtv = nullptr; c->OMGetRenderTargets(1, &oldRtv, nullptr);
    ID3D11BlendState* oldBs = nullptr; float bf[4]; UINT mask = 0; c->OMGetBlendState(&oldBs, bf, &mask);
    UINT nvp = 1; D3D11_VIEWPORT ovp{}; c->RSGetViewports(&nvp, &ovp); UINT nsc = 1; D3D11_RECT osc{}; c->RSGetScissorRects(&nsc, &osc);
    D3D11_VIEWPORT vp{ 0.0f, 0.0f, (float)g_scW, (float)g_scH, 0.0f, 1.0f }; D3D11_RECT full{ 0, 0, (LONG)g_scW, (LONG)g_scH }; const float nf[4] = { 1, 1, 1, 1 };
    c->PSSetShader(ps, nullptr, 0); c->PSSetShaderResources(0, nIn, in); c->OMSetRenderTargets(1, &rtvOut, nullptr); c->OMSetBlendState(blend ? g_retBlend : nullptr, nf, 0xFFFFFFFF);
    c->RSSetViewports(1, &vp); c->RSSetScissorRects(1, &full);
    o_draw(c, vcount, start);
    c->OMSetBlendState(oldBs, bf, mask); c->OMSetRenderTargets(1, &oldRtv, nullptr); if (nvp) c->RSSetViewports(nvp, &ovp); if (nsc) c->RSSetScissorRects(nsc, &osc);
    c->PSSetShaderResources(0, nRestore, restoreSrv); c->PSSetShader(old.get(), nullptr, 0);
    if (oldBs) oldBs->Release(); if (oldRtv) oldRtv->Release();
}
static void BuildReticleLayer(ID3D11DeviceContext* c, ID3D11ShaderResourceView* const* s4, UINT vcount, UINT start) {
    if (!g_retPS || !g_sc.srv[0] || !g_sc.srv[1] || !g_sc.rtv[2]) return;
    ID3D11ShaderResourceView* in[2] = { g_sc.srv[0], g_sc.srv[1] };
    LayerPass(c, s4, 4, g_retPS, in, 2, g_sc.rtv[2], false, vcount, start);
}
static void ApplyReticle(ID3D11DeviceContext* c, ID3D11ShaderResourceView* const* s4, UINT vcount, UINT start) {
    if (!g_outRtv || !g_retPS2 || !g_retBlend || !g_sc.srv[2]) return;
    ID3D11ShaderResourceView* in[1] = { g_sc.srv[2] };
    LayerPass(c, s4, 4, g_retPS2, in, 1, g_outRtv, true, vcount, start);
}
static bool TryReplace(ID3D11DeviceContext* c, UINT vcount, UINT start) {
    Ref<ID3D11RenderTargetView> rtv; Ref<ID3D11DepthStencilView> dsv;
    c->OMGetRenderTargets(1, rtv.put(), dsv.put());
    if (!rtv || dsv) return false;
    Ref<ID3D11Resource> rr; rtv->GetResource(rr.put()); if (!rr) return false;
    Ref<ID3D11Texture2D> rt; if (FAILED(rr->QueryInterface(__uuidof(ID3D11Texture2D), (void**)rt.put())) || !rt) return false;
    D3D11_TEXTURE2D_DESC rd; rt->GetDesc(&rd);
    if (rd.Format != DXGI_FORMAT_R11G11B10_FLOAT || rd.Width < 1280) return false;
    ID3D11ShaderResourceView* s[4] = {}; c->PSGetShaderResources(0, 4, s);
    struct Rel { ID3D11ShaderResourceView** s; ~Rel() { for (int i = 0; i < 4; i++) if (s[i]) s[i]->Release(); } } rel{ s };
    Ref<ID3D11Resource> r[4]; D3D11_TEXTURE2D_DESC d[4]{};
    for (int i = 0; i < 4; i++) if (!TexDesc(s[i], r[i], d[i])) return false;
    for (int i = 0; i < 4; i++) if (d[i].Width != rd.Width || d[i].Height != rd.Height) return false;
    if (d[0].Format != DXGI_FORMAT_R11G11B10_FLOAT || d[1].Format != DXGI_FORMAT_R11G11B10_FLOAT || d[2].Format != DXGI_FORMAT_R16G16_FLOAT) return false;
    if (r[0].get() == rr.get() || r[1].get() == rr.get()) return false;
    // ---- it is the resolve ----
    static bool announced = false;
    if (!announced) { announced = true; L("TAA resolve recognised: %ux%u, colour %p history %p mv %p depth %p (depth fmt %u), RTV res %p", rd.Width, rd.Height, (void*)r[0].get(), (void*)r[1].get(), (void*)r[2].get(), (void*)r[3].get(), (unsigned)d[3].Format, (void*)rr.get()); }
    PollHotkeys(); PerfFrame(c);
    Ref<ID3D11Device> dev; c->GetDevice(dev.put());
    g_upActive = false; g_curLdrRes = nullptr; g_curLdr = nullptr; g_rw = rd.Width; g_rh = rd.Height;
    if (!g_cfg.enabled) { g_upLast = false; g_modeStr = "off"; o_draw(c, vcount, start); return true; }
    const bool up = !g_cfg.upMode && g_dispW > 0 && (float)rd.Width < 0.97f * (float)g_dispW;
    const bool scopeValid = (g_scopeFrame == g_frameId) && g_sc.srv[0] && g_sc.srv[1] && g_sc.srv[2] && g_blackSrv; ++g_frameId;
    g_scW = up ? g_dispW : rd.Width; g_scH = up ? g_dispH : rd.Height;
    g_upLast = true; g_lodBiasVal = up ? log2f((float)rd.Width / (float)g_dispW) + g_cfg.lodOffset : g_cfg.lodOffsetDlaa; g_lodIsUp = up;
    g_modeStr = up ? "DLSS upscale" : "DLAA";
    if (!dev || !EnsureCopyShader(dev.get())) { Fail("copy shader"); return false; }
    ID3D11ShaderResourceView* src = s[0];
    {
        if (!EnsureDlss(c, dev.get(), rd.Width, rd.Height, up ? g_dispW : rd.Width, up ? g_dispH : rd.Height)) return false;
        if (g_cfg.scopeFix) EnsureScopeRT(dev.get());   // pre-build the scope shaders and full-size scratch targets now (loading time) so the first scope view does not hitch
        const ULONGLONG now = GetTickCount64();
        const bool reset = (g_evals == 0) || (now - g_lastEval > 500);
        g_lastEval = now;
        NVSDK_NGX_D3D11_DLSS_Eval_Params ep{};
        ep.Feature.pInColor = r[0].get(); ep.Feature.pInOutput = g_outTex;
        ep.pInDepth = r[3].get(); ep.pInMotionVectors = r[2].get();
        const bool useLayer = scopeValid && g_cfg.scopeFix;
        if (useLayer) BuildReticleLayer(c, s, vcount, start);
        PerfBegin(c, 0);
        CsState cs; cs.Save(c);
        if (g_dilateCS && g_mvTex) {
            ID3D11ShaderResourceView* in2[4] = { s[3], s[2], useLayer ? g_sc.srv[2] : g_blackSrv, g_blackSrv }; c->CSSetShader(g_dilateCS, nullptr, 0); c->CSSetShaderResources(0, 4, in2);
            UINT keep1 = (UINT)-1; c->CSSetUnorderedAccessViews(0, 1, &g_mvUav, &keep1); c->Dispatch((rd.Width + 7) / 8, (rd.Height + 7) / 8, 1);
            ID3D11UnorderedAccessView* nu = nullptr; c->CSSetUnorderedAccessViews(0, 1, &nu, &keep1);
            ID3D11ShaderResourceView* ns[4] = {}; c->CSSetShaderResources(0, 4, ns);
            ep.pInMotionVectors = g_mvTex;
        }
        auto q = [](float x) { return floorf(x * 1024.0f + 0.5f) / 1024.0f; };   // remove float noise so the phase set stays clean
        ep.InJitterOffsetX = q(g_jxNdc * 0.5f * (float)rd.Width);
        ep.InJitterOffsetY = q(-g_jyNdc * 0.5f * (float)rd.Height);
        ep.InMVScaleX = -(float)rd.Width; ep.InMVScaleY = -(float)rd.Height;   // engine velocity is in UV units with prev = uv - mv
        ep.InRenderSubrectDimensions.Width = rd.Width; ep.InRenderSubrectDimensions.Height = rd.Height;
        ep.InReset = reset ? 1 : 0;
        if (g_cfg.engineExposure) { ReadEngineExposure(c, dev.get()); ep.pInExposureTexture = ExposureTexture(c, dev.get()); }
        NVSDK_NGX_Result res = NGX_D3D11_EVALUATE_DLSS_EXT(c, g_feature, g_params, &ep);
        ID3D11UnorderedAccessView* nulls[4] = {}; UINT keep[4] = { (UINT)-1, (UINT)-1, (UINT)-1, (UINT)-1 };
        c->CSSetUnorderedAccessViews(0, 4, nulls, keep);
        cs.Restore(c); PerfEnd(c, 0);
        if (NVSDK_NGX_FAILED(res)) {
            if (++g_evalFails <= 3) L("Evaluate FAILED: %s (0x%08X) - engine TAA runs this frame", NgxName(res), (unsigned)res);
            if (g_evalFails >= 30) Fail("Evaluate keeps failing");
            return false;
        }
        g_layerOk = useLayer && up;   // upscale: the cross is blended after tonemapping (end of the chain), so bloom/DoF cannot wash it out
        if (useLayer && !up) ApplyReticle(c, s, vcount, start);
        ++g_evals;
        if (g_evals <= 3 || g_evals % 600 == 0) LV("DLSS frame #%ld  jitter px (%.4f, %.4f)  camera updates seen %ld%s", g_evals, ep.InJitterOffsetX, ep.InJitterOffsetY, (long)g_camSeen, reset ? "  [reset]" : "");
        if (up) { o_draw(c, vcount, start); g_upActive = true; g_taaRes = rr.get(); return true; }   // engine TAA still runs (its output feeds the engine's own passes); DLSS output is used by the sidecar chain
        src = g_outSrv;
    }
    // draw the fullscreen triangle ourselves with the original VS/state but OUR pixel shader reading `src` at slot 0
    Ref<ID3D11PixelShader> origPS; c->PSGetShader(origPS.put(), nullptr, nullptr);
    c->PSSetShader(g_copyPS, nullptr, 0);
    c->PSSetShaderResources(0, 1, &src);
    o_draw(c, vcount, start);
    c->PSSetShaderResources(0, 1, &s[0]);
    c->PSSetShader(origPS.get(), nullptr, 0);
    return true;
}
// ------------------------------------------------------------------ upscale "sidecar" chain
// Engine passes keep running at render size (they feed exposure etc.). In parallel we replay the composite (DoF/bloom/tonemap) and the
// following full-screen pass at DISPLAY size, starting from the DLSS output, and hand the result to the FSR upscale draw's target.
struct LdrTex { ID3D11Texture2D* tex = nullptr; ID3D11RenderTargetView* rtv = nullptr; ID3D11ShaderResourceView* srv = nullptr; DXGI_FORMAT rf = DXGI_FORMAT_UNKNOWN, sf = DXGI_FORMAT_UNKNOWN; UINT w = 0, h = 0; };
static LdrTex g_cmp, g_mb;
static void FreeLdr(LdrTex& t) { if (t.srv) t.srv->Release(); if (t.rtv) t.rtv->Release(); if (t.tex) t.tex->Release(); t = LdrTex(); }
static bool EnsureLdr(ID3D11Device* dev, LdrTex& t, DXGI_FORMAT rf, DXGI_FORMAT sf) {
    if (t.tex && (t.w != g_dispW || t.h != g_dispH)) FreeLdr(t);
    if (!t.tex) {
        D3D11_TEXTURE2D_DESC td{}; td.Width = g_dispW; td.Height = g_dispH; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &t.tex))) return false; t.w = g_dispW; t.h = g_dispH;
    }
    if (!t.rtv || t.rf != rf) {
        if (t.rtv) { t.rtv->Release(); t.rtv = nullptr; }
        D3D11_RENDER_TARGET_VIEW_DESC d{}; d.Format = rf; d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(dev->CreateRenderTargetView(t.tex, &d, &t.rtv))) return false; t.rf = rf;
    }
    if (!t.srv || t.sf != sf) {
        if (t.srv) { t.srv->Release(); t.srv = nullptr; }
        D3D11_SHADER_RESOURCE_VIEW_DESC d{}; d.Format = sf; d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; d.Texture2D.MipLevels = 1;
        if (FAILED(dev->CreateShaderResourceView(t.tex, &d, &t.srv))) return false; t.sf = sf;
    }
    return true;
}
// replay the current fullscreen draw with slot-0 input and render target swapped and a display-size viewport
static void SideDraw(ID3D11DeviceContext* c, ID3D11ShaderResourceView* in0, ID3D11RenderTargetView* out, UINT v, UINT start) {
    ID3D11ShaderResourceView* old0 = nullptr; c->PSGetShaderResources(0, 1, &old0);
    ID3D11RenderTargetView* oldRtv = nullptr; c->OMGetRenderTargets(1, &oldRtv, nullptr);
    UINT nvp = 1; D3D11_VIEWPORT ovp{}; c->RSGetViewports(&nvp, &ovp);
    UINT nsc = 1; D3D11_RECT osc{}; c->RSGetScissorRects(&nsc, &osc);
    D3D11_VIEWPORT vp{ 0.0f, 0.0f, (float)g_dispW, (float)g_dispH, 0.0f, 1.0f }; D3D11_RECT full{ 0, 0, (LONG)g_dispW, (LONG)g_dispH };
    const int pk = 1 + (g_sideIdx++ > 0 ? 1 : 0); PerfBegin(c, pk);
    c->PSSetShaderResources(0, 1, &in0); c->OMSetRenderTargets(1, &out, nullptr); c->RSSetViewports(1, &vp); c->RSSetScissorRects(1, &full);
    o_draw(c, v, start);
    PerfEnd(c, pk);
    c->OMSetRenderTargets(1, &oldRtv, nullptr); if (nvp) c->RSSetViewports(nvp, &ovp); if (nsc) c->RSSetScissorRects(nsc, &osc);
    c->PSSetShaderResources(0, 1, &old0);
    if (old0) old0->Release(); if (oldRtv) oldRtv->Release();
}
static bool UpscaleChain(ID3D11DeviceContext* c, UINT v, UINT start) {
    if (!g_upActive) return false;
    Ref<ID3D11RenderTargetView> rtv; Ref<ID3D11DepthStencilView> dsv; c->OMGetRenderTargets(1, rtv.put(), dsv.put());
    if (!rtv || dsv) return false;
    ID3D11ShaderResourceView* s0 = nullptr; c->PSGetShaderResources(0, 1, &s0); if (!s0) return false;
    Ref<ID3D11ShaderResourceView> s0r; *s0r.put() = s0;
    Ref<ID3D11Resource> sr; s0->GetResource(sr.put()); Ref<ID3D11Resource> rr; rtv->GetResource(rr.put());
    if (!sr || !rr) return false;
    const bool isTaaOut = (sr.get() == g_taaRes), isLdr = (g_curLdrRes && sr.get() == g_curLdrRes);
    if (!isTaaOut && !isLdr) return false;
    Ref<ID3D11Texture2D> rt; if (FAILED(rr->QueryInterface(__uuidof(ID3D11Texture2D), (void**)rt.put())) || !rt) return false;
    D3D11_TEXTURE2D_DESC rd; rt->GetDesc(&rd);
    D3D11_RENDER_TARGET_VIEW_DESC rvd{}; rtv->GetDesc(&rvd); D3D11_SHADER_RESOURCE_VIEW_DESC svd{}; s0->GetDesc(&svd);
    Ref<ID3D11Device> dev; c->GetDevice(dev.put()); if (!dev) return false;
    const DXGI_FORMAT rf = rvd.Format == DXGI_FORMAT_UNKNOWN ? DXGI_FORMAT_R8G8B8A8_UNORM : rvd.Format;
    if (isTaaOut) {
        if (g_curLdrRes || rd.Width != g_rw || rd.Height != g_rh || (rd.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS && rd.Format != DXGI_FORMAT_R8G8B8A8_UNORM)) return false;
        if (!EnsureLdr(dev.get(), g_cmp, rf, rf)) { g_upActive = false; return false; }
        o_draw(c, v, start);
        SideDraw(c, g_outSrv, g_cmp.rtv, v, start);
        g_curLdrRes = rr.get(); g_curLdr = &g_cmp;
        static bool once = false; if (!once) { once = true; LV("upscale chain: composite replayed at %ux%u (rtv fmt %u)", g_dispW, g_dispH, (unsigned)rf); }
        return true;
    }
    if (rd.Width == g_rw && rd.Height == g_rh && g_curLdr == &g_cmp) {   // the next render-size pass that reads the composite (motion blur)
        if (!EnsureLdr(dev.get(), g_cmp, g_cmp.rf, svd.Format == DXGI_FORMAT_UNKNOWN ? g_cmp.rf : svd.Format) || !EnsureLdr(dev.get(), g_mb, rf, rf)) { g_upActive = false; return false; }
        if (!g_cfg.skipNativePass2) o_draw(c, v, start);
        SideDraw(c, g_cmp.srv, g_mb.rtv, v, start);
        g_curLdrRes = rr.get(); g_curLdr = &g_mb;
        static bool once = false; if (!once) { once = true; LV("upscale chain: second pass replayed at %ux%u", g_dispW, g_dispH); }
        return true;
    }
    if (rd.Width == g_dispW && rd.Height == g_dispH && g_curLdr) {   // the FSR upscale: replace it with our display-size image
        if (!EnsureLdr(dev.get(), *g_curLdr, g_curLdr->rf, svd.Format == DXGI_FORMAT_UNKNOWN ? g_curLdr->rf : svd.Format) || !EnsureCopyShader(dev.get())) { g_upActive = false; return false; }
        Ref<ID3D11PixelShader> origPS; c->PSGetShader(origPS.put(), nullptr, nullptr);
        ID3D11ShaderResourceView* old0 = s0; ID3D11ShaderResourceView* mine = g_curLdr->srv;
        c->PSSetShader(g_copyPS, nullptr, 0); c->PSSetShaderResources(0, 1, &mine);
        o_draw(c, v, start);
        c->PSSetShaderResources(0, 1, &old0); c->PSSetShader(origPS.get(), nullptr, 0);
        if (g_layerOk && g_sc.srv[2] && g_retPS2 && g_retBlend && g_sc.w == g_dispW) {
            ID3D11RenderTargetView* cur = nullptr; c->OMGetRenderTargets(1, &cur, nullptr);
            if (cur) { ID3D11ShaderResourceView* in1[1] = { g_sc.srv[2] }; ID3D11ShaderResourceView* rs[1] = { old0 }; LayerPass(c, rs, 1, g_retPS2, in1, 1, cur, true, v, start); cur->Release(); }
        }
        g_upActive = false; g_curLdrRes = nullptr; g_curLdr = nullptr;
        static bool once = false; if (!once) { once = true; LV("upscale chain: FSR upscale replaced by DLSS output (%ux%u)", g_dispW, g_dispH); }
        return true;
    }
    return false;
}
// ------------------------------------------------------------------ texture LOD bias while upscaling
// Only samplers bound while the viewport is render-sized (the scene passes) are replaced; UI/post passes are untouched.
struct BiasEnt { float bias; ID3D11SamplerState* clone; };
static std::mutex g_sampMu; static std::unordered_map<ID3D11SamplerState*, BiasEnt> g_sampMap;
static ID3D11SamplerState* BiasedSampler(ID3D11SamplerState* s, float bias) {
    std::lock_guard<std::mutex> lk(g_sampMu);
    auto it = g_sampMap.find(s);
    if (it != g_sampMap.end() && it->second.bias == bias) return it->second.clone;
    D3D11_SAMPLER_DESC d; s->GetDesc(&d);
    ID3D11SamplerState* clone = nullptr;
    const bool pointOnly = (d.Filter == D3D11_FILTER_MIN_MAG_MIP_POINT), cmp = (d.Filter & 0x80) != 0;
    if (!pointOnly && !cmp && d.MaxLOD >= 1.0f && d.MipLODBias == 0.0f) {
        d.MipLODBias = bias < -15.0f ? -15.0f : bias;
        Ref<ID3D11Device> dev; s->GetDevice(dev.put());
        if (dev) dev->CreateSamplerState(&d, &clone);
    }
    if (it == g_sampMap.end()) { s->AddRef(); g_sampMap[s] = BiasEnt{ bias, clone }; }   // keeps the key pointer unique
    else { if (it->second.clone) it->second.clone->Release(); it->second = BiasEnt{ bias, clone }; }
    return clone;   // nullptr = leave the sampler alone
}
static void STDMETHODCALLTYPE H_PSSetSamplers(ID3D11DeviceContext* c, UINT start, UINT num, ID3D11SamplerState* const* pp) {
    if (g_cfg.lodBias && g_upLast && g_rw && pp && num > 0 && num <= 16) {
        UINT nvp = 1; D3D11_VIEWPORT vp{}; c->RSGetViewports(&nvp, &vp);
        if (nvp && (UINT)vp.Width == g_rw) {
            ID3D11SamplerState* arr[16]; bool any = false;
            for (UINT i = 0; i < num; i++) { arr[i] = pp[i]; if (pp[i]) { ID3D11SamplerState* b = BiasedSampler(pp[i], g_lodBiasVal); if (b) { arr[i] = b; any = true; } } }
            if (any) { o_pssamp(c, start, num, arr); return; }
        }
    }
    o_pssamp(c, start, num, pp);
}
static thread_local bool t_busy = false;
static void STDMETHODCALLTYPE H_Draw(ID3D11DeviceContext* c, UINT v, UINT start) {
    if (v == 3 && !g_failed && !t_busy && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        t_busy = true; bool done = UpscaleChain(c, v, start) || TryReplace(c, v, start); t_busy = false;
        if (done) return;
    }
    o_draw(c, v, start);
}

// ------------------------------------------------------------------ installation
static DWORD WINAPI InstallThread(LPVOID) {
    HMODULE d3d11 = nullptr;
    for (int i = 0; i < 6000 && !(d3d11 = GetModuleHandleW(L"d3d11.dll")); i++) Sleep(10);
    if (!d3d11) { L("d3d11.dll never loaded"); return 0; }
    Sleep(4000);   // let the game create its device and swap chain first
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; D3D_FEATURE_LEVEL fl;
    const D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, want, 1, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr) || !ctx) { L("dummy device failed 0x%08x", (unsigned)hr); return 0; }
    void** vt = *(void***)ctx;
    void* aDraw = vt[13]; void* aMap = vt[14]; void* aUnmap = vt[15]; void* aSamp = vt[10]; void* aDrawIdx = vt[12]; void* aDrawIdxI = vt[20];
    auto modOf = [](void* p) { HMODULE m = nullptr; char b[MAX_PATH] = "?"; if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)p, &m) && m) GetModuleFileNameA(m, b, MAX_PATH); return std::string(b); };
    L("method bodies: Draw %p [%s]  Map %p  Unmap %p", aDraw, modOf(aDraw).c_str(), aMap, aUnmap);
    if (modOf(aDraw).find("d3d11.dll") == std::string::npos) { L("Draw body is not in d3d11.dll - refusing to hook"); return 0; }
    if (MH_Initialize() != MH_OK) { L("MH_Initialize failed"); return 0; }
    int ok = 0;
    if (MH_CreateHook(aMap, (void*)H_Map, (void**)&o_map) == MH_OK) ok++;
    if (MH_CreateHook(aUnmap, (void*)H_Unmap, (void**)&o_unmap) == MH_OK) ok++;
    if (MH_CreateHook(aDraw, (void*)H_Draw, (void**)&o_draw) == MH_OK) ok++;
    if (MH_CreateHook(aSamp, (void*)H_PSSetSamplers, (void**)&o_pssamp) == MH_OK) ok++;
    if (MH_CreateHook(aDrawIdx, (void*)H_DrawIndexed, (void**)&o_drawidx) == MH_OK) ok++;
    if (MH_CreateHook(aDrawIdxI, (void*)H_DrawIndexedInstanced, (void**)&o_drawidxi) == MH_OK) ok++;
    if (ok == 6 && MH_EnableHook(MH_ALL_HOOKS) == MH_OK) L("hooks enabled (Draw, Map, Unmap, PSSetSamplers, DrawIndexed, DrawIndexedInstanced)");
    else L("hook install FAILED (%d/6 created)", ok);
    return 0;  // dummy device/context intentionally leaked
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID) {
    if (why == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        { wchar_t p[MAX_PATH]; GetModuleFileNameW(h, p, MAX_PATH); g_dir = p; g_dir = g_dir.substr(0, g_dir.find_last_of(L"\\/") + 1); }
        LoadConfig();
        if (g_cfg.logLevel > 0) { CreateDirectoryW((g_dir + L"cotw_dlss").c_str(), nullptr); g_log = _wfopen((g_dir + L"cotw_dlss\\cotw_dlss.log").c_str(), L"w"); }
        { DEVMODEW dm{}; dm.dmSize = sizeof dm;
          if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) { g_dispW = dm.dmPelsWidth; g_dispH = dm.dmPelsHeight; } }
        L("cotw_dlss loaded, display %ux%u", g_dispW, g_dispH);
        wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
        std::wstring pth = std::wstring(sys) + L"\\XINPUT9_1_0.dll";
        g_real = LoadLibraryW(pth.c_str());
        if (g_real) {
            r_get = (decltype(r_get))GetProcAddress(g_real, "XInputGetState"); r_set = (decltype(r_set))GetProcAddress(g_real, "XInputSetState");
            r_caps = (decltype(r_caps))GetProcAddress(g_real, "XInputGetCapabilities"); r_guid = (decltype(r_guid))GetProcAddress(g_real, "XInputGetDSoundAudioDeviceGuids");
        }
        CreateThread(nullptr, 0, InstallThread, nullptr, 0, nullptr);
    }
    return TRUE;
}
