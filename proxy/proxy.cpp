// meshemu d3d12.dll proxy: emulates mesh shader pipelines on GPUs without mesh shader support.
// ABI v7: the mesh shader runs as the vertex shader, the compute pass writes only indices (see docs/DESIGN.md).
#include <windows.h>
#include <d3d12.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <vector>

#include "nullvs.h"
#include "emptycs.h"

// ---------------------------------------------------------------------------------------------
// Export forwarding
// ---------------------------------------------------------------------------------------------

extern "C" void* p_tbl[18];
extern "C" unsigned char X_DRED[256] = {};  // D3D12DeviceRemovedExtendedData is a data export

static const char* const kExports[18] = {
    MAKEINTRESOURCEA(99),
    "SetAppCompatStringPointer",
    "D3D12GetDebugInterface",
    "D3D12CoreCreateLayeredDevice",
    "D3D12CoreGetLayeredDeviceSize",
    "D3D12CoreRegisterLayers",
    "D3D12CreateRootSignatureDeserializer",
    "D3D12CreateVersionedRootSignatureDeserializer",
    "D3D12DeviceRemovedExtendedData",
    "D3D12EnableExperimentalFeatures",
    "D3D12GetInterface",
    "D3D12PIXEventsReplaceBlock",
    "D3D12PIXGetThreadInfo",
    "D3D12PIXNotifyWakeFromFenceSignal",
    "D3D12PIXReportCounter",
    "D3D12SerializeRootSignature",
    "D3D12SerializeVersionedRootSignature",
    "GetBehaviorValue",
};

static HMODULE g_real;
static PFN_D3D12_CREATE_DEVICE g_realCreateDevice;
static PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER g_realCreateRsDeserializer;
static PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE g_realSerializeRs;

// ---------------------------------------------------------------------------------------------
// Logging / paths
// ---------------------------------------------------------------------------------------------

static std::wstring g_dir;  // <dll dir>\meshemu\  .
static FILE* g_log;
static std::mutex g_logMu;
static ULONGLONG g_lastFlushTick = 0;
static int g_logLines = 0;

static void Log(const char* fmt, ...) {
    if (!g_log) return;
    std::lock_guard<std::mutex> lk(g_logMu);
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d [%5lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId());
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    fputs(msg, g_log);
    fputc('\n', g_log);
    ULONGLONG now = GetTickCount64();
    bool urgent = (++g_logLines <= 120) || (now - g_lastFlushTick >= 5000) ||
                  strstr(msg, "failed") || strstr(msg, "FAILED") || strstr(msg, "WARNING") || strstr(msg, "timed out");
    if (urgent) {
        fflush(g_log);
        g_lastFlushTick = now;
    }
}

// Log the first `limit` occurrences of a message keyed by a static counter.
#define LOG_N(limit, ...)                                  \
    do {                                                   \
        static std::atomic<int> _n{0};                     \
        if (_n.fetch_add(1) < (limit)) Log(__VA_ARGS__);   \
    } while (0)

static bool ReadFileBytes(const std::wstring& path, std::vector<char>& out) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize(n);
    size_t got = fread(out.data(), 1, n, f);
    fclose(f);
    return got == (size_t)n;
}

// Writes the file unless it already exists; returns true if it was created.
static bool WriteFileBytes(const std::wstring& path, const void* data, size_t n) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    fwrite(data, 1, n, f);
    fclose(f);
    return true;
}

static std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

// DXIL containers carry a 16-byte digest at offset 4; use it as the shader's identity.
static std::string ShaderId(const D3D12_SHADER_BYTECODE& bc) {
    static const char* hex = "0123456789abcdef";
    std::string s;
    const unsigned char* p = (const unsigned char*)bc.pShaderBytecode;
    if (!p || bc.BytecodeLength < 20) return "none";
    for (int i = 4; i < 20; i++) {
        s += hex[p[i] >> 4];
        s += hex[p[i] & 15];
    }
    return s;
}

// ---------------------------------------------------------------------------------------------
// Vtable hooking. A slot can be hooked on several distinct vtables (e.g. debug-layer wrappers),
// so originals are looked up by the object's vtable.
// ---------------------------------------------------------------------------------------------

struct SlotTab {
    void** vt[8] = {};
    void* fn[8] = {};
    std::atomic<int> n{0};
};

static std::mutex g_hookMu;

static void* OrigFor(SlotTab& t, void* self) {
    void** vt = *(void***)self;
    int n = t.n.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++)
        if (t.vt[i] == vt) return t.fn[i];
    return t.fn[0];
}

static void HookSlot(SlotTab& t, void* obj, int slot, void* hook) {
    void** vt = *(void***)obj;
    std::lock_guard<std::mutex> lk(g_hookMu);
    int n = t.n.load();
    for (int i = 0; i < n; i++)
        if (t.vt[i] == vt) return;
    if (n == 8 || vt[slot] == hook) return;
    DWORD old;
    VirtualProtect(&vt[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    t.vt[n] = vt;
    t.fn[n] = vt[slot];
    vt[slot] = hook;
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
    t.n.store(n + 1, std::memory_order_release);
}

#define ORIG(tab, self, Type) ((Type)OrigFor(tab, self))

// Slot indices (from the SDK headers, see vtidx.c).
enum DevSlot {
    kDevCreateCommandAllocator = 9,
    kDevCreateGraphicsPipelineState = 10,
    kDevCreateComputePipelineState = 11,
    kDevCreateCommandList = 12,
    kDevCheckFeatureSupport = 13,
    kDevCreateRootSignature = 16,
    kDevCreateCommandSignature = 41,
    kDevCreatePipelineLibrary = 44,
    kDevCreatePipelineState = 47,
    kDevCreateCommandList1 = 51,
};
enum ClSlot {
    kClClose = 9,
    kClReset = 10,
    kClClearState = 11,
    kClDrawInstanced = 12,
    kClDrawIndexedInstanced = 13,
    kClDispatch = 14,
    kClCopyBufferRegion = 15,
    kClIASetPrimitiveTopology = 20,
    kClSetPipelineState = 25,
    kClResourceBarrier = 26,
    kClExecuteBundle = 27,
    kClSetDescriptorHeaps = 28,
    kClSetComputeRootSignature = 29,
    kClSetGraphicsRootSignature = 30,
    kClSetComputeRootDescriptorTable = 31,
    kClSetGraphicsRootDescriptorTable = 32,
    kClSetComputeRoot32BitConstant = 33,
    kClSetGraphicsRoot32BitConstant = 34,
    kClSetComputeRoot32BitConstants = 35,
    kClSetGraphicsRoot32BitConstants = 36,
    kClSetComputeRootCbv = 37,
    kClSetGraphicsRootCbv = 38,
    kClSetComputeRootSrv = 39,
    kClSetGraphicsRootSrv = 40,
    kClSetComputeRootUav = 41,
    kClSetGraphicsRootUav = 42,
    kClIASetIndexBuffer = 43,
    kClEndQuery = 53,
    kClResolveQueryData = 54,
    kClExecuteIndirect = 59,
    kClSetProtectedResourceSession = 67,
    kClInitializeMetaCommand = 70,
    kClExecuteMetaCommand = 71,
    kClDispatchRays = 76,
    kClRSSetShadingRate = 77,
    kClRSSetShadingRateImage = 78,
    kClDispatchMesh = 79,
};
enum { kAllocReset = 8 };
enum {
    kLibStorePipeline = 8,
    kLibLoadGraphicsPipeline = 9,
    kLibLoadComputePipeline = 10,
    kLibLoadPipeline = 13,
};

static SlotTab t_devCreateGraphicsPipelineState, t_devCreateComputePipelineState;
static SlotTab t_devCreateCommandAllocator, t_devCreateCommandList, t_devCheckFeatureSupport,
    t_devCreateRootSignature, t_devCreateCommandSignature, t_devCreatePipelineLibrary, t_devCreatePipelineState,
    t_devCreateCommandList1;
static SlotTab t_clClose, t_clReset, t_clClearState, t_clDrawInstanced, t_clDrawIndexedInstanced, t_clDispatch,
    t_clSetPipelineState, t_clExecuteBundle, t_clSetDescriptorHeaps, t_clSetComputeRootSignature,
    t_clSetGraphicsRootSignature, t_clSetRoot[12], t_clExecuteIndirect, t_clSetProtectedResourceSession,
    t_clInitializeMetaCommand, t_clExecuteMetaCommand, t_clDispatchRays, t_clRSSetShadingRate,
    t_clRSSetShadingRateImage, t_clDispatchMesh, t_clIASetPrimitiveTopology, t_clIASetIndexBuffer;
static SlotTab t_allocReset, t_libStorePipeline, t_libLoadGraphicsPipeline, t_libLoadComputePipeline, t_libLoadPipeline;

// ---------------------------------------------------------------------------------------------
// Root signatures
// ---------------------------------------------------------------------------------------------

constexpr UINT kEmuSpace = 999;
constexpr UINT kEmuOffDwords = 3;

struct RsInfo {
    UINT numParams = 0;   // as seen by the app
    int emuUav = -1;      // index of appended root UAV (u0, space 999)
    int emuArgs = -1;     // index of appended root SRV (t1, space 999): dispatch size {x, y, z} for the CS
    int emuSrv = -1;      // index of appended root SRV (t0, space 999): scratch as read by the VS
    int emuOff = -1;      // index of appended root constants (b0, space 999): group offset {ox, oy, oz} (ABI v10)
    // Same parameter layout with mesh/ALL params visible to compute and other stage-only params turned into
    // placeholders, so graphics root arguments can be replayed by index for the mesh-as-compute dispatch.
    ID3D12RootSignature* compute = nullptr;
    std::vector<char> gfxBytes;      // serialized graphics root signature (for pointer-free PSO cache keys)
    std::vector<char> computeBytes;  // serialized compute root signature (for pointer-free PSO cache keys)
};

static std::shared_mutex g_rsMu;
static std::unordered_map<ID3D12RootSignature*, RsInfo> g_rs;

static RsInfo* FindRs(ID3D12RootSignature* rs) {
    std::shared_lock<std::shared_mutex> lk(g_rsMu);
    auto it = g_rs.find(rs);
    return it == g_rs.end() ? nullptr : &it->second;
}

static UINT RootCost(const D3D12_ROOT_PARAMETER1& p) {
    switch (p.ParameterType) {
    case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: return 1;
    case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: return p.Constants.Num32BitValues;
    default: return 2;
    }
}

static D3D12_SHADER_VISIBILITY RemapVis(D3D12_SHADER_VISIBILITY v, bool& changed) {
    if (v == D3D12_SHADER_VISIBILITY_MESH) { changed = true; return D3D12_SHADER_VISIBILITY_VERTEX; }
    if (v == D3D12_SHADER_VISIBILITY_AMPLIFICATION) { changed = true; return D3D12_SHADER_VISIBILITY_HULL; }
    return v;
}

constexpr UINT kPlaceholderSpace = 10000;

static ID3DBlob* Serialize(const D3D12_ROOT_SIGNATURE_DESC1& d) {
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC nd = {};
    nd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    nd.Desc_1_1 = d;
    ID3DBlob* out = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = g_realSerializeRs(&nd, &out, &err);
    if (FAILED(hr)) {
        Log("root signature serialize failed %08x: %s", hr, err ? (const char*)err->GetBufferPointer() : "");
        if (err) err->Release();
        return nullptr;
    }
    return out;
}

// Returns rewritten serialized graphics and compute root signatures, or nullptr to use the original.
static ID3DBlob* RewriteRootSignature(const void* blob, SIZE_T len, RsInfo& info, ID3DBlob** computeBlob) {
    *computeBlob = nullptr;
    ID3D12VersionedRootSignatureDeserializer* des = nullptr;
    if (FAILED(g_realCreateRsDeserializer(blob, len, IID_PPV_ARGS(&des)))) return nullptr;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vd = nullptr;
    if (FAILED(des->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &vd))) {
        des->Release();
        return nullptr;
    }
    const D3D12_ROOT_SIGNATURE_DESC1& d = vd->Desc_1_1;
    info.numParams = d.NumParameters;
    if (d.Flags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE) {
        des->Release();
        return nullptr;
    }

    bool mesh = false;
    std::vector<D3D12_ROOT_PARAMETER1> params(d.pParameters, d.pParameters + d.NumParameters);
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers(d.pStaticSamplers, d.pStaticSamplers + d.NumStaticSamplers);

    // Compute variant (built from the original visibilities).
    std::vector<D3D12_ROOT_PARAMETER1> cparams(params);
    std::vector<D3D12_DESCRIPTOR_RANGE1> placeholderRanges(params.size());
    std::vector<D3D12_STATIC_SAMPLER_DESC> csamplers;
    for (UINT i = 0; i < cparams.size(); i++) {
        auto& p = cparams[i];
        if (p.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL || p.ShaderVisibility == D3D12_SHADER_VISIBILITY_MESH) {
            p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            continue;
        }
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        switch (p.ParameterType) {
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
            auto& r = placeholderRanges[i];
            r = p.DescriptorTable.NumDescriptorRanges ? p.DescriptorTable.pDescriptorRanges[0] : D3D12_DESCRIPTOR_RANGE1{};
            r.NumDescriptors = 1;
            r.BaseShaderRegister = 0;
            r.RegisterSpace = kPlaceholderSpace + i;
            r.OffsetInDescriptorsFromTableStart = 0;
            p.DescriptorTable = {1, &r};
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
            p.Constants.ShaderRegister = 0;
            p.Constants.RegisterSpace = kPlaceholderSpace + i;
            break;
        default:
            p.Descriptor.ShaderRegister = 0;
            p.Descriptor.RegisterSpace = kPlaceholderSpace + i;
        }
    }
    for (auto& s : samplers)
        if (s.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL || s.ShaderVisibility == D3D12_SHADER_VISIBILITY_MESH) {
            csamplers.push_back(s);
            csamplers.back().ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }

    UINT cost = 0;
    for (auto& p : params) {
        p.ShaderVisibility = RemapVis(p.ShaderVisibility, mesh);
        cost += RootCost(p);
    }
    for (auto& s : samplers) s.ShaderVisibility = RemapVis(s.ShaderVisibility, mesh);
    if (!mesh) {
        des->Release();
        return nullptr;
    }

    D3D12_ROOT_SIGNATURE_FLAGS flags = d.Flags & ~(D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
                                                   D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS);
    if (cost + 3 * 2 + kEmuOffDwords <= 64) {
        D3D12_ROOT_PARAMETER1 uav = {};
        uav.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        uav.Descriptor = {0, kEmuSpace, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        uav.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        info.emuUav = (int)params.size();
        params.push_back(uav);
        cparams.push_back(uav);
        D3D12_ROOT_PARAMETER1 srv = uav;
        srv.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        info.emuSrv = (int)params.size();
        params.push_back(srv);
        cparams.push_back(srv);
        D3D12_ROOT_PARAMETER1 argsSrv = srv;
        argsSrv.Descriptor.ShaderRegister = 1;
        info.emuArgs = (int)params.size();
        params.push_back(argsSrv);
        cparams.push_back(argsSrv);
        D3D12_ROOT_PARAMETER1 off = {};
        off.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        off.Constants = {0, kEmuSpace, kEmuOffDwords};
        off.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        info.emuOff = (int)params.size();
        params.push_back(off);
        cparams.push_back(off);
        D3D12_ROOT_SIGNATURE_FLAGS cflags = d.Flags & (D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                                                        D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED);
        *computeBlob = Serialize({(UINT)cparams.size(), cparams.data(), (UINT)csamplers.size(), csamplers.data(), cflags});
    } else {
        Log("root signature too large for emulation params (%u dwords)", cost);
    }

    ID3DBlob* out = Serialize({(UINT)params.size(), params.data(), (UINT)samplers.size(), samplers.data(), flags});
    des->Release();
    return out;
}

static HRESULT STDMETHODCALLTYPE Hk_CreateRootSignature(ID3D12Device* self, UINT nodeMask, const void* blob,
                                                        SIZE_T len, REFIID riid, void** out) {
    auto orig = ORIG(t_devCreateRootSignature, self, decltype(&Hk_CreateRootSignature));
    RsInfo info;
    ID3DBlob* cb = nullptr;
    ID3DBlob* nb = RewriteRootSignature(blob, len, info, &cb);
    if (nb) {
        const char* p = (const char*)nb->GetBufferPointer();
        info.gfxBytes.assign(p, p + nb->GetBufferSize());
    } else if (blob && len) {
        info.gfxBytes.assign((const char*)blob, (const char*)blob + len);
    }
    HRESULT hr = nb ? orig(self, nodeMask, nb->GetBufferPointer(), nb->GetBufferSize(), riid, out)
                    : orig(self, nodeMask, blob, len, riid, out);
    if (cb) {
        const char* cp = (const char*)cb->GetBufferPointer();
        info.computeBytes.assign(cp, cp + cb->GetBufferSize());
        HRESULT chr = orig(self, nodeMask, cb->GetBufferPointer(), cb->GetBufferSize(), IID_PPV_ARGS(&info.compute));
        if (FAILED(chr)) {
            Log("compute variant root signature failed %08x", chr);
            info.compute = nullptr;
        }
        cb->Release();
    }
    if (nb) {
        LOG_N(50, "rewrote mesh root signature (%u params, emu uav %d srv %d args %d off %d, compute %p) -> %08x",
              info.numParams, info.emuUav, info.emuSrv, info.emuArgs, info.emuOff, info.compute, hr);
        nb->Release();
    }
    if (SUCCEEDED(hr) && out && *out) {
        ID3D12RootSignature* rs = nullptr;
        if (SUCCEEDED(((IUnknown*)*out)->QueryInterface(IID_PPV_ARGS(&rs)))) {
            std::unique_lock<std::shared_mutex> lk(g_rsMu);
            g_rs[rs] = info;
            rs->Release();
        }
    }
    return hr;
}

// ---------------------------------------------------------------------------------------------
// Pipeline state streams
// ---------------------------------------------------------------------------------------------

template <typename T>
struct alignas(void*) SubObj {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
    T inner;
};

static size_t SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t) {
    switch (t) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: return sizeof(SubObj<ID3D12RootSignature*>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: return sizeof(SubObj<D3D12_SHADER_BYTECODE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: return sizeof(SubObj<D3D12_STREAM_OUTPUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: return sizeof(SubObj<D3D12_BLEND_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: return sizeof(SubObj<UINT>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: return sizeof(SubObj<D3D12_RASTERIZER_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: return sizeof(SubObj<D3D12_DEPTH_STENCIL_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: return sizeof(SubObj<D3D12_INPUT_LAYOUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: return sizeof(SubObj<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: return sizeof(SubObj<D3D12_PRIMITIVE_TOPOLOGY_TYPE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return sizeof(SubObj<D3D12_RT_FORMAT_ARRAY>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: return sizeof(SubObj<DXGI_FORMAT>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: return sizeof(SubObj<DXGI_SAMPLE_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: return sizeof(SubObj<UINT>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: return sizeof(SubObj<D3D12_CACHED_PIPELINE_STATE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: return sizeof(SubObj<D3D12_PIPELINE_STATE_FLAGS>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: return sizeof(SubObj<D3D12_DEPTH_STENCIL_DESC1>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: return sizeof(SubObj<D3D12_VIEW_INSTANCING_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2: return sizeof(SubObj<D3D12_DEPTH_STENCIL_DESC2>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1: return sizeof(SubObj<D3D12_RASTERIZER_DESC1>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2: return sizeof(SubObj<D3D12_RASTERIZER_DESC2>);
    default: return 0;
    }
}

struct StreamView {
    struct Item {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
        const char* ptr;
        size_t size;
    };
    std::vector<Item> items;
    bool ok = true;

    explicit StreamView(const D3D12_PIPELINE_STATE_STREAM_DESC* d) {
        const char* p = (const char*)d->pPipelineStateSubobjectStream;
        size_t off = 0;
        while (off < d->SizeInBytes) {
            auto t = *(const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*)(p + off);
            size_t sz = SubObjSize(t);
            if (!sz) {
                ok = false;
                return;
            }
            items.push_back({t, p + off, sz});
            off += sz;
        }
    }
    const Item* find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t) const {
        for (auto& i : items)
            if (i.type == t) return &i;
        return nullptr;
    }
    const D3D12_SHADER_BYTECODE* shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t) const {
        auto i = find(t);
        if (!i) return nullptr;
        auto bc = &((const SubObj<D3D12_SHADER_BYTECODE>*)i->ptr)->inner;
        return bc->pShaderBytecode && bc->BytecodeLength ? bc : nullptr;
    }
};

struct StreamBuilder {
    std::vector<char> buf;
    void raw(const char* p, size_t n) { buf.insert(buf.end(), p, p + n); }
    template <typename T>
    void add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t, const T& v) {
        SubObj<T> s = {};
        s.type = t;
        s.inner = v;
        raw((const char*)&s, sizeof(s));
    }
    D3D12_PIPELINE_STATE_STREAM_DESC desc() { return {buf.size(), buf.data()}; }
};

// ---------------------------------------------------------------------------------------------
// Emulated mesh pipelines
// ---------------------------------------------------------------------------------------------

static ID3D12Device* g_emu_dev();

// The app always gets a null pipeline (placeholder VS, no PS) for a mesh PSO; the emulation uses its own
// cs/gfx pipelines, built as soon as converted shaders exist in the cache (possibly long after creation).
struct EmuPso {
    std::atomic<bool> ready{false};     // cs + gfx built
    std::atomic<bool> building{false};
    std::atomic<ULONGLONG> nextTry{0};
    std::atomic<bool> noPrecache{false};  // the precached conversion failed here: wait for the per-pair one
    bool amplification = false;
    ID3D12PipelineState* cs = nullptr;  // converted mesh shader
    ID3D12PipelineState* gfx = nullptr; // generated VS + original PS
    ID3D12RootSignature* rs = nullptr;
    ID3D12RootSignature* computeRs = nullptr;  // compute variant of rs (see RsInfo)
    UINT maxPrims = 0;
    UINT maxGroups = 0;                 // groups that fit in scratch (see converter, ABI v2)
    UINT idxRegion = 0;                 // bytes of the index region at the start of scratch
    int emuUav = -1, emuSrv = -1, emuArgs = -1, emuOff = -1;  // root parameter indices in rs
    std::string ms, ps;
    std::vector<char> baseStream;       // app subobjects minus MS/AS/PS/VS/CACHED_PSO/topology
    std::vector<char> psBytes;
};

static std::shared_mutex g_psoMu;
static std::unordered_map<ID3D12PipelineState*, EmuPso*> g_emuPso;
static std::atomic<uint32_t> g_emuPsoGen{1};

static EmuPso* FindEmu(ID3D12PipelineState* pso) {
    if (!pso) return nullptr;
    std::shared_lock<std::shared_mutex> lk(g_psoMu);
    auto it = g_emuPso.find(pso);
    return it == g_emuPso.end() ? nullptr : it->second;
}

// Per-thread lock-free MRU lookup for SetPipelineState / Reset (invalidated whenever g_emuPsoGen bumps).
static EmuPso* LookupEmuFast(ID3D12PipelineState* pso) {
    if (!pso) return nullptr;
    struct TlsSlot { ID3D12PipelineState* pso; EmuPso* emu; uint32_t gen; };
    thread_local TlsSlot tls[16] = {};
    uint32_t gen = g_emuPsoGen.load(std::memory_order_acquire);
    size_t idx = ((uintptr_t)pso >> 4) & 15;
    if (tls[idx].pso == pso && tls[idx].gen == gen) return tls[idx].emu;
    EmuPso* e = FindEmu(pso);
    tls[idx] = {pso, e, gen};
    return e;
}

// ---------------------------------------------------------------------------------------------
// Persistent internal ID3D12PipelineLibrary1 (meshemu\pso_cache.bin), CS PSO deduplication,
// and in-RAM precached mesh shader blobs.
// ---------------------------------------------------------------------------------------------

struct Hash128 {
    uint64_t a = 14695981039346656037ull;
    uint64_t b = 10995116282119911793ull;
    void feed(const void* data, size_t len) {
        const unsigned char* p = (const unsigned char*)data;
        for (size_t i = 0; i < len; i++) {
            a = (a ^ p[i]) * 1099511628211ull;
            b = (b ^ (uint64_t)(p[i] + 0x9e)) * 14695981039346656039ull;
        }
    }
    template <typename T>
    void feedVal(const T& v) { feed(&v, sizeof(T)); }
    std::wstring key(const wchar_t* prefix) const {
        wchar_t buf[64];
        swprintf(buf, 64, L"%ls%016llx%016llx", prefix, (unsigned long long)a, (unsigned long long)b);
        return buf;
    }
};

// Feed baseStream subobjects without ASLR pointer values (substituting serialized root signature bytes).
static void FeedBaseStreamKey(Hash128& h, const std::vector<char>& baseStream, const RsInfo* ri) {
    D3D12_PIPELINE_STATE_STREAM_DESC sd = {baseStream.size(), (void*)baseStream.data()};
    StreamView sv(&sd);
    for (auto& it : sv.items) {
        uint32_t t = (uint32_t)it.type;
        h.feedVal(t);
        if (it.type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
            if (ri) h.feed(ri->gfxBytes.data(), ri->gfxBytes.size());
        } else if (it.type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) {
            auto& il = ((const SubObj<D3D12_INPUT_LAYOUT_DESC>*)it.ptr)->inner;
            h.feedVal(il.NumElements);
            for (UINT i = 0; i < il.NumElements && il.pInputElementDescs; i++) {
                const auto& e = il.pInputElementDescs[i];
                if (e.SemanticName) h.feed(e.SemanticName, strlen(e.SemanticName));
                h.feedVal(e.SemanticIndex);
                h.feedVal(e.Format);
                h.feedVal(e.InputSlot);
                h.feedVal(e.AlignedByteOffset);
                h.feedVal(e.InputSlotClass);
                h.feedVal(e.InstanceDataStepRate);
            }
        } else if (it.type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING) {
            auto& vi = ((const SubObj<D3D12_VIEW_INSTANCING_DESC>*)it.ptr)->inner;
            h.feedVal(vi.ViewInstanceCount);
            h.feedVal(vi.Flags);
            if (vi.pViewInstanceLocations && vi.ViewInstanceCount)
                h.feed(vi.pViewInstanceLocations, vi.ViewInstanceCount * sizeof(D3D12_VIEW_INSTANCE_LOCATION));
        } else {
            h.feed(it.ptr, it.size);
        }
    }
}

static std::mutex g_psoLibMu;
static ID3D12Device* g_psoLibDev = nullptr;
static ID3D12PipelineLibrary1* g_psoLib = nullptr;
static std::atomic<void*> g_internalPsoLib{nullptr};
static std::vector<char> g_psoLibInitBlob;  // must outlive g_psoLib per D3D12 CreatePipelineLibrary contract
static bool g_psoLibDirty = false;
static bool g_psoLibSaverStarted = false;
static ULONGLONG g_psoLibLastStoreTick = 0;
static UINT g_psoLibUnsaved = 0, g_psoLibHits = 0, g_psoLibStores = 0;

static void FlushInternalPsoLibLocked(std::vector<char>& snap, UINT& hits, UINT& stores) {
    snap.clear();
    if (!g_psoLib || !g_psoLibDirty) return;
    SIZE_T sz = g_psoLib->GetSerializedSize();
    if (!sz) return;
    snap.resize(sz);
    if (SUCCEEDED(g_psoLib->Serialize(snap.data(), sz))) {
        g_psoLibDirty = false;
        g_psoLibUnsaved = 0;
        hits = g_psoLibHits;
        stores = g_psoLibStores;
    } else {
        snap.clear();
    }
}

static void WritePsoCacheSnap(const std::vector<char>& snap, UINT hits, UINT stores) {
    if (snap.empty()) return;
    std::wstring tmp = g_dir + L"pso_cache.bin.tmp";
    std::wstring dst = g_dir + L"pso_cache.bin";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return;
    size_t wr = fwrite(snap.data(), 1, snap.size(), f);
    fclose(f);
    if (wr == snap.size() && MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        Log("saved pso_cache.bin (%zu KB, %u warm hits, %u stored)", snap.size() >> 10, hits, stores);
    } else {
        DeleteFileW(tmp.c_str());
    }
}

static void StartPsoLibSaverOnce() {
    if (g_psoLibSaverStarted) return;
    g_psoLibSaverStarted = true;
    std::thread([] {
        for (;;) {
            Sleep(2000);
            std::vector<char> snap;
            UINT hits = 0, stores = 0;
            {
                std::lock_guard<std::mutex> lk(g_psoLibMu);
                if (g_psoLibDirty &&
                    (g_psoLibUnsaved >= 24 || GetTickCount64() - g_psoLibLastStoreTick >= 3000)) {
                    FlushInternalPsoLibLocked(snap, hits, stores);
                }
            }
            if (!snap.empty()) WritePsoCacheSnap(snap, hits, stores);
        }
    }).detach();
}

static ID3D12PipelineLibrary1* EnsureInternalPsoLibLocked(ID3D12Device* dev) {
    if (!dev) return nullptr;
    if (g_psoLibDev == dev && g_psoLib) return g_psoLib;
    if (g_psoLib) {
        std::vector<char> snap;
        UINT hits = 0, stores = 0;
        FlushInternalPsoLibLocked(snap, hits, stores);
        if (!snap.empty()) WritePsoCacheSnap(snap, hits, stores);
        g_internalPsoLib.store(nullptr, std::memory_order_release);
        g_psoLib->Release();
        g_psoLib = nullptr;
        g_psoLibInitBlob.clear();
    }
    g_psoLibDev = dev;
    ID3D12Device1* d1 = nullptr;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&d1)))) return nullptr;
    auto createLib = ORIG(t_devCreatePipelineLibrary, d1,
                          HRESULT(STDMETHODCALLTYPE*)(ID3D12Device1*, const void*, SIZE_T, REFIID, void**));
    std::wstring path = g_dir + L"pso_cache.bin";
    if (ReadFileBytes(path, g_psoLibInitBlob) && !g_psoLibInitBlob.empty()) {
        HRESULT hr = createLib(d1, g_psoLibInitBlob.data(), g_psoLibInitBlob.size(), IID_PPV_ARGS(&g_psoLib));
        if (SUCCEEDED(hr) && g_psoLib) {
            Log("loaded pso_cache.bin (%zu KB)", g_psoLibInitBlob.size() >> 10);
        } else {
            Log("pso_cache.bin invalidated (%08x); starting fresh PSO cache", hr);
            g_psoLib = nullptr;
            g_psoLibInitBlob.clear();
        }
    }
    if (!g_psoLib) {
        g_psoLibInitBlob.clear();
        createLib(d1, nullptr, 0, IID_PPV_ARGS(&g_psoLib));
    }
    d1->Release();
    if (g_psoLib) {
        g_internalPsoLib.store((ID3D12PipelineLibrary*)g_psoLib, std::memory_order_release);
        StartPsoLibSaverOnce();
    }
    return g_psoLib;
}

static bool PsoLibLoadCompute(ID3D12Device* dev, const std::wstring& key, const D3D12_COMPUTE_PIPELINE_STATE_DESC& cd,
                              ID3D12PipelineState** out) {
    std::lock_guard<std::mutex> lk(g_psoLibMu);
    auto lib = EnsureInternalPsoLibLocked(dev);
    if (!lib) return false;
    if (SUCCEEDED(lib->LoadComputePipeline(key.c_str(), &cd, IID_PPV_ARGS(out))) && *out) {
        g_psoLibHits++;
        return true;
    }
    return false;
}

static bool PsoLibLoadStream(ID3D12Device* dev, const std::wstring& key, const D3D12_PIPELINE_STATE_STREAM_DESC& sd,
                             REFIID riid, void** out) {
    std::lock_guard<std::mutex> lk(g_psoLibMu);
    auto lib = EnsureInternalPsoLibLocked(dev);
    if (!lib) return false;
    if (SUCCEEDED(lib->LoadPipeline(key.c_str(), &sd, riid, out)) && *out) {
        g_psoLibHits++;
        return true;
    }
    return false;
}

static void PsoLibStore(ID3D12Device* dev, const std::wstring& key, ID3D12PipelineState* pso) {
    if (!pso) return;
    std::lock_guard<std::mutex> lk(g_psoLibMu);
    auto lib = EnsureInternalPsoLibLocked(dev);
    if (!lib) return;
    if (SUCCEEDED(lib->StorePipeline(key.c_str(), pso))) {
        g_psoLibDirty = true;
        g_psoLibUnsaved++;
        g_psoLibStores++;
        g_psoLibLastStoreTick = GetTickCount64();
    }
}

// In-session deduplication of emulated compute PSOs sharing (computeRs, csKey) and in-RAM precache blobs.
static std::mutex g_csDedupMu;
static std::unordered_map<std::string, ID3D12PipelineState*> g_csPsoDedup;

struct CachedPrecacheMs {
    std::vector<char> cs, vs;
    unsigned mv = 0, mp = 0, rowBytes = 0, maxGroups = 0, idxRegion = 0;
};
static std::shared_mutex g_precacheBlobMu;
static std::unordered_map<std::string, std::shared_ptr<const CachedPrecacheMs>> g_precacheBlobs;

// ---------------------------------------------------------------------------------------------
// Background shader conversion: meshemu\tools\meshemu-conv.exe (or convert.py) dump -> cache whenever a new
// pipeline is dumped, after a once-per-session precache of the game's pak (precache\).
// ---------------------------------------------------------------------------------------------

static std::mutex g_convMu;
static bool g_convRunning = false, g_convPending = false;

static bool HaveConvExe() {
    return GetFileAttributesW((g_dir + L"tools\\meshemu-conv.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Runs an external tool with output appended to convert.log. Returns exit code (~0u if it could not run or timed out).
static DWORD RunTool(std::wstring cmd, DWORD priority, DWORD timeoutMs = INFINITE) {
    std::wstring tools = g_dir + L"tools\\";
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE logf = CreateFileW((g_dir + L"convert.log").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si = {sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = logf;
    PROCESS_INFORMATION pi = {};
    DWORD code = ~0u;
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | priority, nullptr, tools.c_str(),
                       &si, &pi)) {
        if (WaitForSingleObject(pi.hProcess, timeoutMs) == WAIT_TIMEOUT) {
            Log("tool timed out after %lu ms: %ls", timeoutMs, cmd.c_str());
            TerminateProcess(pi.hProcess, ~0u);
        }
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        Log("could not start a tool (%lu): %ls", GetLastError(), cmd.c_str());
    }
    if (logf != INVALID_HANDLE_VALUE) CloseHandle(logf);
    return code;
}

// Runs the converter with output appended to convert.log: tools\meshemu-conv.exe <args>, or without it
// `python -I tools\convert.py <args>` (same arguments). Returns the exit code (~0u if it could not run).
static DWORD RunConvertTool(const std::wstring& args, DWORD priority) {
    std::wstring tools = g_dir + L"tools\\";
    std::wstring cmd;
    if (HaveConvExe()) {
        cmd = L"\"" + tools + L"meshemu-conv.exe\" " + args;
    } else {
        std::wstring script = tools + L"convert.py";
        if (GetFileAttributesW(script.c_str()) == INVALID_FILE_ATTRIBUTES) {
            LOG_N(1, "no tools\\meshemu-conv.exe or tools\\convert.py next to the proxy; automatic conversion disabled");
            return ~0u;
        }
        cmd = L"python -I \"" + script + L"\" " + args;
    }
    return RunTool(std::move(cmd), priority);
}

static void RunConverter() {
    ULONGLONG t0 = GetTickCount64();
    DWORD code = RunConvertTool(L"\"" + g_dir + L"dump\" \"" + g_dir + L"cache\"", BELOW_NORMAL_PRIORITY_CLASS);
    if (code != ~0u)
        Log("converter finished (exit %lu, %llu ms)", code, (unsigned long long)(GetTickCount64() - t0));
}

// --- In-memory replacement cache & capability flags --------------------------------------------
// Preloads repaired shaders (precache\lower16, cache\lower16, precache\wave64, cache\wave64) and
// negative (.blocked) markers into RAM so PSO creation and ID3D12PipelineLibrary loads swap bytecode
// proactively without driver rejection or runtime disk I/O (adapted from FF7RebirthLegacyGPUCompat, MIT).

static UINT64 ShaderFeatureFlags(const D3D12_SHADER_BYTECODE& bc);
static UINT32 ShaderDeclaredMinWave(const D3D12_SHADER_BYTECODE& bc);

constexpr UINT64 kNeedsNative16 = 0x40000;  // D3D_SHADER_REQUIRES_NATIVE_16BIT_OPS
static std::atomic<int> g_native16{-1};       // device support (-1 unknown)
static std::atomic<UINT> g_waveMin{0};        // device minimum wave lane count (64 on Polaris/GCN)
static std::atomic<int> g_vrsTier{-1};        // device VariableShadingRateTier (0 on Polaris/GCN)

using ShaderBlobPtr = std::shared_ptr<const std::vector<char>>;
static std::shared_mutex g_shaderCacheMu;
static std::unordered_map<std::string, ShaderBlobPtr> g_repl;
static std::unordered_set<std::string> g_replBlocked;
static std::unordered_set<std::string> g_precachedMs;

static std::string NarrowAscii(const wchar_t* ws) {
    std::string s;
    for (; *ws; ++ws) s += (*ws < 128) ? (char)*ws : '?';
    return s;
}

static void LoadShaderCaches() {
    std::unordered_map<std::string, ShaderBlobPtr> newRepl;
    std::unordered_set<std::string> newBlocked;
    std::unordered_set<std::string> newPrecachedMs;

    auto scanReplDir = [&](const std::wstring& dir) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::string fn = NarrowAscii(fd.cFileName);
            if (fn.size() == 32 + 5 && fn.compare(32, 5, ".dxil") == 0) {
                std::string id = fn.substr(0, 32);
                if (newRepl.count(id)) continue;
                std::vector<char> bytes;
                if (ReadFileBytes(dir + L"\\" + fd.cFileName, bytes) && !bytes.empty())
                    newRepl.emplace(std::move(id), std::make_shared<const std::vector<char>>(std::move(bytes)));
            } else if (fn.size() == 32 + 8 && fn.compare(32, 8, ".blocked") == 0) {
                newBlocked.insert(fn.substr(0, 32));
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    };

    scanReplDir(g_dir + L"cache\\lower16");
    scanReplDir(g_dir + L"precache\\lower16");
    scanReplDir(g_dir + L"cache\\wave64");
    scanReplDir(g_dir + L"precache\\wave64");

    {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((g_dir + L"precache\\*.vs10.dxil").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                std::string fn = NarrowAscii(fd.cFileName);
                if (fn.size() == 32 + 10 && fn.compare(32, 10, ".vs10.dxil") == 0)
                    newPrecachedMs.insert(fn.substr(0, 32));
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }

    size_t totalRepl = 0, totalBlocked = 0, totalMs = 0;
    {
        std::unique_lock<std::shared_mutex> lk(g_shaderCacheMu);
        for (auto& kv : newRepl) g_repl.emplace(kv.first, std::move(kv.second));
        for (auto& id : newBlocked)
            if (!g_repl.count(id)) g_replBlocked.insert(id);
        for (auto& ms : newPrecachedMs) g_precachedMs.insert(ms);
        totalRepl = g_repl.size();
        totalBlocked = g_replBlocked.size();
        totalMs = g_precachedMs.size();
    }
    Log("shader RAM cache indexed: %zu repaired shaders, %zu blocked markers, %zu precached mesh shaders",
        totalRepl, totalBlocked, totalMs);
}

static ShaderBlobPtr FindReplacement(const D3D12_SHADER_BYTECODE* bc) {
    if (!bc || !bc->pShaderBytecode || bc->BytecodeLength < 20) return nullptr;
    std::string id = ShaderId(*bc);
    std::shared_lock<std::shared_mutex> lk(g_shaderCacheMu);
    auto it = g_repl.find(id);
    return it == g_repl.end() ? nullptr : it->second;
}

static bool IsBlockedReplacement(const std::string& id) {
    std::shared_lock<std::shared_mutex> lk(g_shaderCacheMu);
    return g_replBlocked.count(id) != 0;
}

static void StoreReplacement(const std::string& id, const std::vector<char>& bytes) {
    auto ptr = std::make_shared<const std::vector<char>>(bytes);
    std::unique_lock<std::shared_mutex> lk(g_shaderCacheMu);
    g_replBlocked.erase(id);
    g_repl.emplace(id, std::move(ptr));
}

static void MarkBlockedReplacement(const std::string& id) {
    std::unique_lock<std::shared_mutex> lk(g_shaderCacheMu);
    if (!g_repl.count(id)) g_replBlocked.insert(id);
}

static bool IsPrecachedMs(const std::string& ms) {
    std::shared_lock<std::shared_mutex> lk(g_shaderCacheMu);
    return g_precachedMs.count(ms) != 0;
}

// --- Native 16-bit lowering for the game's own shaders -------------------------------------------
static std::mutex g_lower16Mu;

static bool Needs16(const D3D12_SHADER_BYTECODE* bc) {
    return bc && bc->pShaderBytecode && bc->BytecodeLength && (ShaderFeatureFlags(*bc) & kNeedsNative16);
}

static bool Lower16(const D3D12_SHADER_BYTECODE& bc, std::vector<char>& out) {
    if (auto cached = FindReplacement(&bc)) {
        out = *cached;
        return true;
    }
    std::string id = ShaderId(bc);
    if (IsBlockedReplacement(id)) return false;

    std::lock_guard<std::mutex> lk(g_lower16Mu);
    if (auto cached = FindReplacement(&bc)) {
        out = *cached;
        return true;
    }
    if (IsBlockedReplacement(id)) return false;
    if (ReadFileBytes(g_dir + L"precache\\lower16\\" + Widen(id) + L".dxil", out)) {
        StoreReplacement(id, out);
        return true;
    }
    std::wstring dst = g_dir + L"cache\\lower16\\" + Widen(id) + L".dxil";
    if (ReadFileBytes(dst, out)) {
        StoreReplacement(id, out);
        return true;
    }
    if (GetFileAttributesW((g_dir + L"precache\\lower16\\" + Widen(id) + L".blocked").c_str()) != INVALID_FILE_ATTRIBUTES) {
        MarkBlockedReplacement(id);
        return false;
    }
    CreateDirectoryW((g_dir + L"cache\\lower16").c_str(), nullptr);
    CreateDirectoryW((g_dir + L"dump\\lower16").c_str(), nullptr);
    std::wstring src = g_dir + L"dump\\lower16\\" + Widen(id) + L".dxil";
    WriteFileBytes(src, bc.pShaderBytecode, bc.BytecodeLength);
    ULONGLONG t0 = GetTickCount64();
    bool ok = RunConvertTool(L"--lower16 \"" + src + L"\" \"" + dst + L"\"", NORMAL_PRIORITY_CLASS) == 0 &&
              ReadFileBytes(dst, out);
    if (ok) StoreReplacement(id, out);
    else MarkBlockedReplacement(id);
    Log("lowered native 16-bit shader %s: %s (%llu ms)", id.c_str(), ok ? "ok" : "FAILED, see convert.log",
        (unsigned long long)(GetTickCount64() - t0));
    return ok;
}

// --- Wave-size repair for fixed-Wave64 GPUs (e.g. AMD Polaris / GCN, RX 580) ---------------------
static std::mutex g_wave64Mu;

static bool NeedsWaveRepair(const D3D12_SHADER_BYTECODE* bc) {
    UINT wmin = g_waveMin.load(std::memory_order_relaxed);
    if (wmin <= 32 || !bc || !bc->pShaderBytecode || !bc->BytecodeLength) return false;
    UINT32 decl = ShaderDeclaredMinWave(*bc);
    return decl > 0 && decl < wmin;
}

static bool RepairWave64(const D3D12_SHADER_BYTECODE& bc, std::vector<char>& out) {
    if (!NeedsWaveRepair(&bc)) return false;
    if (auto cached = FindReplacement(&bc)) {
        out = *cached;
        return true;
    }
    std::string id = ShaderId(bc);
    if (IsBlockedReplacement(id)) return false;

    std::lock_guard<std::mutex> lk(g_wave64Mu);
    if (auto cached = FindReplacement(&bc)) {
        out = *cached;
        return true;
    }
    if (IsBlockedReplacement(id)) return false;
    if (ReadFileBytes(g_dir + L"precache\\wave64\\" + Widen(id) + L".dxil", out)) {
        StoreReplacement(id, out);
        return true;
    }
    std::wstring dst = g_dir + L"cache\\wave64\\" + Widen(id) + L".dxil";
    if (ReadFileBytes(dst, out)) {
        StoreReplacement(id, out);
        return true;
    }
    if (GetFileAttributesW((g_dir + L"precache\\wave64\\" + Widen(id) + L".blocked").c_str()) != INVALID_FILE_ATTRIBUTES) {
        MarkBlockedReplacement(id);
        return false;
    }
    CreateDirectoryW((g_dir + L"cache\\wave64").c_str(), nullptr);
    CreateDirectoryW((g_dir + L"dump\\wave64").c_str(), nullptr);
    std::wstring src = g_dir + L"dump\\wave64\\" + Widen(id) + L".dxil";
    WriteFileBytes(src, bc.pShaderBytecode, bc.BytecodeLength);
    ULONGLONG t0 = GetTickCount64();
    bool ok = false;
    UINT wmin = g_waveMin.load(std::memory_order_relaxed);
    if (wmin == 64 && HaveConvExe()) {
        ok = RunConvertTool(L"--wave64 \"" + src + L"\" \"" + dst + L"\"", NORMAL_PRIORITY_CLASS) == 0 &&
             ReadFileBytes(dst, out);
    } else {
        std::wstring tool = g_dir + L"tools\\wavefix.exe";
        if (GetFileAttributesW(tool.c_str()) == INVALID_FILE_ATTRIBUTES) {
            LOG_N(1, "no tools\\wavefix.exe next to the proxy; wave-size repair disabled");
            return false;
        }
        std::wstring wArg = std::to_wstring(wmin >= 32 ? wmin : 64);
        std::wstring cmd = L"\"" + tool + L"\" fix \"" + src + L"\" \"" + dst + L"\" " + wArg;
        ok = RunTool(std::move(cmd), NORMAL_PRIORITY_CLASS, 30000) == 0 && ReadFileBytes(dst, out);
    }
    if (ok) StoreReplacement(id, out);
    else MarkBlockedReplacement(id);
    Log("wave-size repair %s: %s (%llu ms)", id.c_str(), ok ? "ok" : "not applicable or failed, see convert.log",
        (unsigned long long)(GetTickCount64() - t0));
    return ok;
}

// Precache (meshemu-conv.exe only): every mesh shader in the game's pak that runs in VS mode is converted
// ahead of time into precache\<ms>.cs10.dxil/.vs10.dxil/.meta10, which do not depend on the pixel shader, so
// BuildEmu finds pipelines the game has never created before. --lower16 on GPUs without native 16-bit ops
// also fills precache\lower16\, and --wave64 on fixed-Wave64 GPUs fills precache\wave64\.
static void RunPrecache() {
    if (!HaveConvExe()) return;
    ULONGLONG t0 = GetTickCount64();
    std::wstring meshemu = g_dir.substr(0, g_dir.size() - 1);  // no trailing '\' before the quote; the exe walks up
    std::wstring flags;
    if (g_native16.load() == 0) flags += L" --lower16";
    if (g_waveMin.load() >= 64) flags += L" --wave64";
    DWORD code = RunConvertTool(L"precache \"" + meshemu + L"\" \"" + g_dir + L"precache\"" + flags,
                                BELOW_NORMAL_PRIORITY_CLASS);
    if (code != ~0u) {
        Log("precache finished (exit %lu, %llu ms)", code, (unsigned long long)(GetTickCount64() - t0));
        {
            std::unique_lock<std::shared_mutex> lk(g_precacheBlobMu);
            g_precacheBlobs.clear();
        }
        LoadShaderCaches();
    }
}

static void RequestConvert() {
    std::lock_guard<std::mutex> lk(g_convMu);
    if (g_convRunning) {
        g_convPending = true;
        return;
    }
    g_convRunning = true;
    std::thread([] {
        static std::once_flag precache;
        std::call_once(precache, RunPrecache);
        for (;;) {
            RunConverter();
            std::lock_guard<std::mutex> lk(g_convMu);
            if (!g_convPending) {
                g_convRunning = false;
                return;
            }
            g_convPending = false;
        }
    }).detach();
}

static void DumpMeshPipeline(const StreamView& sv, const std::string& ms, const std::string& ps, const std::string& as,
                             bool force = false) {
    // Skip disk writes completely when the mesh shader is already indexed in precache\ (unless BuildEmu fell back).
    if (!force && as == "none" && IsPrecachedMs(ms)) return;
    std::wstring dump = g_dir + L"dump\\";
    auto save = [&](D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t, const std::string& id, const wchar_t* ext) {
        if (auto bc = sv.shader(t)) WriteFileBytes(dump + Widen(id) + ext, bc->pShaderBytecode, bc->BytecodeLength);
    };
    save(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, ms, L".ms.dxil");
    save(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, ps, L".ps.dxil");
    save(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, as, L".as.dxil");
    if (!force && as == "none" &&
        GetFileAttributesW((g_dir + L"precache\\" + Widen(ms) + L".vs10.dxil").c_str()) != INVALID_FILE_ATTRIBUTES)
        return;
    std::string pair = ms + "_" + ps + (as != "none" ? "_" + as : "") + ".pair";
    if (WriteFileBytes(dump + Widen(pair), "", 0)) RequestConvert();
}

static std::shared_ptr<const CachedPrecacheMs> LoadPrecachedMsBlob(const std::string& ms) {
    {
        std::shared_lock<std::shared_mutex> lk(g_precacheBlobMu);
        auto it = g_precacheBlobs.find(ms);
        if (it != g_precacheBlobs.end()) return it->second;
    }
    std::wstring pre = g_dir + L"precache\\" + Widen(ms);
    auto item = std::make_shared<CachedPrecacheMs>();
    std::vector<char> metaBytes;
    if (!ReadFileBytes(pre + L".vs10.dxil", item->vs) || !ReadFileBytes(pre + L".cs10.dxil", item->cs) ||
        !ReadFileBytes(pre + L".meta10", metaBytes)) {
        return nullptr;
    }
    metaBytes.push_back(0);
    if (sscanf(metaBytes.data(), "%u %u %u %u %u", &item->mv, &item->mp, &item->rowBytes, &item->maxGroups,
               &item->idxRegion) != 5 || !item->maxGroups) {
        return nullptr;
    }
    std::unique_lock<std::shared_mutex> lk(g_precacheBlobMu);
    auto& slot = g_precacheBlobs[ms];
    if (!slot) slot = item;
    return slot;
}

// Build the emulation pipelines for e from the cache. Returns false (with reason) if not possible yet.
static bool BuildEmu(EmuPso* e, ID3D12Device2* dev, const char** why) {
    if (e->amplification) { *why = "amplification shader"; return false; }
    RsInfo* ri = e->rs ? FindRs(e->rs) : nullptr;
    if (!ri || ri->emuUav < 0 || !ri->compute) { *why = "root signature has no emulation params"; return false; }

    std::shared_ptr<const CachedPrecacheMs> preBlob;
    std::vector<char> csBytes, vsBytes, metaBytes;
    const char *csData = nullptr, *vsData = nullptr;
    size_t csSize = 0, vsSize = 0;
    unsigned mv = 0, mp = 0, rowBytes = 0, maxGroups = 0, idxRegion = 0;
    bool precached = false;

    if (!e->noPrecache && IsPrecachedMs(e->ms)) {
        preBlob = LoadPrecachedMsBlob(e->ms);
    }
    if (!preBlob) {
        std::wstring pair = g_dir + L"cache\\" + Widen(e->ms + "_" + e->ps);
        if (ReadFileBytes(pair + L".cs10.dxil", csBytes) && ReadFileBytes(pair + L".vs10.dxil", vsBytes) &&
            ReadFileBytes(pair + L".meta10", metaBytes)) {
            metaBytes.push_back(0);
            if (sscanf(metaBytes.data(), "%u %u %u %u %u", &mv, &mp, &rowBytes, &maxGroups, &idxRegion) != 5 || !maxGroups) {
                *why = "bad meta";
                return false;
            }
            csData = csBytes.data(); csSize = csBytes.size();
            vsData = vsBytes.data(); vsSize = vsBytes.size();
        } else if (!e->noPrecache && (preBlob = LoadPrecachedMsBlob(e->ms))) {
            precached = true;
        } else {
            *why = "not converted";
            return false;
        }
    } else {
        precached = true;
    }

    if (preBlob) {
        csData = preBlob->cs.data(); csSize = preBlob->cs.size();
        vsData = preBlob->vs.data(); vsSize = preBlob->vs.size();
        mv = preBlob->mv; mp = preBlob->mp; rowBytes = preBlob->rowBytes;
        maxGroups = preBlob->maxGroups; idxRegion = preBlob->idxRegion;
    }

    // A precached conversion skips convert.py's VS/PS linkage check; if its pipeline fails, convert the pair.
    auto precacheFailed = [&] {
        if (!precached) return;
        e->noPrecache = true;
        if (WriteFileBytes(g_dir + L"dump\\" + Widen(e->ms + "_" + e->ps) + L".pair", "", 0)) RequestConvert();
    };

    // Deduplicate compute PSOs across materials sharing (ri->compute, ms / ms_ps) and persist in pso_cache.bin.
    char dedupPrefix[32];
    snprintf(dedupPrefix, sizeof(dedupPrefix), "%p:", (void*)ri->compute);
    std::string csDedupKey = std::string(dedupPrefix) + (precached ? e->ms : (e->ms + "_" + e->ps));

    ID3D12PipelineState *cs = nullptr, *gfx = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_csDedupMu);
        auto it = g_csPsoDedup.find(csDedupKey);
        if (it != g_csPsoDedup.end()) {
            cs = it->second;
            cs->AddRef();
        }
    }
    if (!cs) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
        cd.pRootSignature = ri->compute;
        cd.CS = {csData, csSize};
        Hash128 ch;
        ch.feed(ri->computeBytes.data(), ri->computeBytes.size());
        ch.feed(csData, csSize);
        std::wstring csLibKey = ch.key(L"cs_");
        if (!PsoLibLoadCompute(dev, csLibKey, cd, &cs)) {
            HRESULT hr = dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&cs));
            if (FAILED(hr)) {
                Log("CreateComputePipelineState for ms=%s%s failed %08x", e->ms.c_str(), precached ? " (precached)" : "", hr);
                precacheFailed();
                *why = "compute PSO failed";
                return false;
            }
            PsoLibStore(dev, csLibKey, cs);
        }
        std::lock_guard<std::mutex> lk(g_csDedupMu);
        auto& slot = g_csPsoDedup[csDedupKey];
        if (!slot) {
            slot = cs;
            cs->AddRef();
        }
    }

    StreamBuilder b;
    b.raw(e->baseStream.data(), e->baseStream.size());
    if (!e->psBytes.empty())
        b.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE{e->psBytes.data(), e->psBytes.size()});
    b.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE{vsData, vsSize});
    b.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    auto nd = b.desc();

    Hash128 gh;
    FeedBaseStreamKey(gh, e->baseStream, ri);
    gh.feedVal((uint64_t)e->psBytes.size());
    if (!e->psBytes.empty()) gh.feed(e->psBytes.data(), e->psBytes.size());
    gh.feedVal((uint64_t)vsSize);
    gh.feed(vsData, vsSize);
    std::wstring gfxLibKey = gh.key(L"gfx_");

    if (!PsoLibLoadStream(dev, gfxLibKey, nd, IID_PPV_ARGS(&gfx))) {
        HRESULT hr = ORIG(t_devCreatePipelineState, dev,
                          HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*,
                                                      REFIID, void**))(dev, &nd, IID_PPV_ARGS(&gfx));
        if (FAILED(hr)) {
            Log("emulated graphics PSO for ms=%s ps=%s%s failed %08x", e->ms.c_str(), e->ps.c_str(),
                precached ? " (precached)" : "", hr);
            cs->Release();
            precacheFailed();
            *why = "graphics PSO failed";
            return false;
        }
        PsoLibStore(dev, gfxLibKey, gfx);
    }
    if (precached) LOG_N(50, "ms=%s ps=%s: precached conversion", e->ms.c_str(), e->ps.c_str());
    e->maxPrims = mp;
    e->maxGroups = maxGroups;
    e->idxRegion = idxRegion;
    e->emuSrv = ri->emuSrv;
    e->emuUav = ri->emuUav;
    e->emuArgs = ri->emuArgs;
    e->emuOff = ri->emuOff;
    e->computeRs = ri->compute;
    e->cs = cs;
    e->gfx = gfx;
    e->ready.store(true, std::memory_order_release);
    return true;
}

// Called at draw time for pipelines that are not ready: retry every few seconds (the background converter
// may have produced the shaders since).
static bool TryLateBuild(EmuPso* e) {
    ULONGLONG now = GetTickCount64();
    if (now < e->nextTry.load()) return false;
    bool expected = false;
    if (!e->building.compare_exchange_strong(expected, true)) return false;
    e->nextTry = now + 3000;
    bool ok = false;
    ID3D12Device2* d2 = nullptr;
    if (g_emu_dev() && SUCCEEDED(g_emu_dev()->QueryInterface(IID_PPV_ARGS(&d2)))) {
        const char* why = "";
        ok = BuildEmu(e, d2, &why);
        if (ok) Log("late-built emulation for ms=%s ps=%s", e->ms.c_str(), e->ps.c_str());
        d2->Release();
    }
    e->building = false;
    return ok;
}

// ---------------------------------------------------------------------------------------------
// Diagnostics: pipelines the game creates that the driver rejects (e.g. shaders needing a GPU feature the
// card lacks). Logged with each shader's required-feature flags; the shaders are saved to dump\failed\.
// ---------------------------------------------------------------------------------------------

// D3D_SHADER_REQUIRES_* flags from the container's SFI0 part (0 if absent).
static UINT64 ShaderFeatureFlags(const D3D12_SHADER_BYTECODE& bc) {
    const unsigned char* p = (const unsigned char*)bc.pShaderBytecode;
    if (!p || bc.BytecodeLength < 32 || memcmp(p, "DXBC", 4) != 0) return 0;
    UINT32 parts = *(const UINT32*)(p + 28);
    for (UINT32 i = 0; i < parts && 32 + 4 * (i + 1) <= bc.BytecodeLength; i++) {
        UINT32 off = *(const UINT32*)(p + 32 + 4 * i);
        if (off + 16 > bc.BytecodeLength) continue;
        if (memcmp(p + off, "SFI0", 4) == 0) return *(const UINT64*)(p + off + 8);
    }
    return 0;
}

// MinimumExpectedWaveLaneCount from the container's PSV0 runtime info (0 if undeclared).
static UINT32 ShaderDeclaredMinWave(const D3D12_SHADER_BYTECODE& bc) {
    const unsigned char* p = (const unsigned char*)bc.pShaderBytecode;
    if (!p || bc.BytecodeLength < 32 || memcmp(p, "DXBC", 4) != 0) return 0;
    UINT32 parts = *(const UINT32*)(p + 28);
    for (UINT32 i = 0; i < parts && 32 + 4 * (i + 1) <= bc.BytecodeLength; i++) {
        UINT32 off = *(const UINT32*)(p + 32 + 4 * i);
        if (off + 36 > bc.BytecodeLength) continue;
        if (memcmp(p + off, "PSV0", 4) == 0) {
            UINT32 psvSz = *(const UINT32*)(p + off + 4);
            UINT32 infoSz = *(const UINT32*)(p + off + 8);
            if (psvSz >= 28 && infoSz >= 24 && infoSz != ~0u)
                return *(const UINT32*)(p + off + 28);
        }
    }
    return 0;
}

// --- Skip-token PSO for unconvertible / unsupported shaders (adapted from FF7RebirthLegacyGPUCompat, MIT) ---
// Prevents fatal crashes when a non-essential PSO (such as the 7 ReflectionEnvironmentCS shaders that use
// true native 16-bit half arithmetic) is rejected by hardware; draws/dispatches recorded while bound are dropped.
static std::atomic<void*> g_skipTokens[16] = {};
static std::atomic<int> g_skipTokenCount{0};
static std::mutex g_skipTokenMu;
static std::unordered_map<ID3D12Device*, ID3D12PipelineState*> g_devSkipTokens;

static bool IsSkipTokenPso(void* p) {
    if (!p || g_skipTokenCount.load(std::memory_order_relaxed) == 0) return false;
    int n = g_skipTokenCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++)
        if (g_skipTokens[i].load(std::memory_order_relaxed) == p) return true;
    return false;
}

static HRESULT ReturnSkipTokenPso(ID3D12Device* dev, REFIID riid, void** out) {
    if (!dev || !out) return E_FAIL;
    ID3D12PipelineState* tok = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_skipTokenMu);
        auto it = g_devSkipTokens.find(dev);
        if (it != g_devSkipTokens.end()) {
            tok = it->second;
        } else {
            D3D12_ROOT_SIGNATURE_DESC1 emptyDesc = {};
            ID3DBlob* blob = Serialize(emptyDesc);
            ID3D12RootSignature* rs = nullptr;
            if (blob) {
                ORIG(t_devCreateRootSignature, dev, decltype(&Hk_CreateRootSignature))(
                    dev, 0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs));
                blob->Release();
            }
            if (rs) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
                cd.pRootSignature = rs;
                cd.CS = {kEmptyCs, sizeof(kEmptyCs)};
                using CreateCompFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*,
                                                                 REFIID, void**);
                ORIG(t_devCreateComputePipelineState, dev, CreateCompFn)(dev, &cd, IID_PPV_ARGS(&tok));
                rs->Release();
            }
            if (tok) {
                int idx = g_skipTokenCount.load(std::memory_order_relaxed);
                if (idx < 16) {
                    g_skipTokens[idx].store(tok, std::memory_order_relaxed);
                    g_skipTokenCount.store(idx + 1, std::memory_order_release);
                }
                g_devSkipTokens[dev] = tok;
                Log("created skip-token PSO %p for unsupported pipelines on device %p", tok, dev);
            }
        }
    }
    if (!tok) return E_FAIL;
    LOG_N(50, "substituting skip-token PSO %p for rejected pipeline", tok);
    return tok->QueryInterface(riid, out);
}

static void ReportFailedShader(std::string& line, const char* stage, const D3D12_SHADER_BYTECODE* bc) {
    if (!bc || !bc->pShaderBytecode || !bc->BytecodeLength) return;
    std::string id = ShaderId(*bc);
    char buf[160];
    snprintf(buf, sizeof(buf), " %s=%s(flags %llx)", stage, id.c_str(), (unsigned long long)ShaderFeatureFlags(*bc));
    line += buf;
    std::wstring dir = g_dir + L"dump\\failed\\";
    CreateDirectoryW(dir.c_str(), nullptr);
    WriteFileBytes(dir + Widen(id) + L"." + Widen(stage) + L".dxil", bc->pShaderBytecode, bc->BytecodeLength);
}

static void ReportFailedStream(const StreamView& sv, HRESULT hr) {
    static const struct { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t; const char* name; } stages[] = {
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, "vs"}, {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS, "hs"},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS, "ds"}, {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS, "gs"},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, "ps"}, {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS, "cs"}};
    std::string line;
    for (auto& s : stages) ReportFailedShader(line, s.name, sv.shader(s.t));
    LOG_N(300, "game pipeline creation failed %08x (stream):%s", hr, line.c_str());
}

// Copies the stream with every shader that needs native 16-bit ops replaced by its lowered version (kept alive
// in `keep`). Returns false if there was nothing to lower.
static bool LowerStream16(const StreamView& sv, StreamBuilder& b, std::vector<std::vector<char>>& keep) {
    bool any = false;
    keep.reserve(16);
    for (auto& it : sv.items) {
        switch (it.type) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: {
            auto bc = &((const SubObj<D3D12_SHADER_BYTECODE>*)it.ptr)->inner;
            if (Needs16(bc)) {
                keep.emplace_back();
                if (Lower16(*bc, keep.back())) {
                    b.add(it.type, D3D12_SHADER_BYTECODE{keep.back().data(), keep.back().size()});
                    any = true;
                    continue;
                }
            }
            break;
        }
        default: break;
        }
        b.raw(it.ptr, it.size);
    }
    return any;
}

// Proactive in-memory stream replacement before calling the driver or ID3D12PipelineLibrary.
static bool ReplaceStreamCached(const StreamView& sv, StreamBuilder& b, std::vector<ShaderBlobPtr>& keep) {
    bool any = false;
    keep.reserve(8);
    for (auto& it : sv.items) {
        switch (it.type) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: {
            auto bc = &((const SubObj<D3D12_SHADER_BYTECODE>*)it.ptr)->inner;
            if (auto repl = FindReplacement(bc)) {
                keep.push_back(repl);
                b.add(it.type, D3D12_SHADER_BYTECODE{repl->data(), repl->size()});
                any = true;
                continue;
            }
            break;
        }
        default: break;
        }
        b.raw(it.ptr, it.size);
    }
    return any;
}

// Rebuilds a pipeline state stream with any WaveSize(32) shaders safely rewritten for the GPU's wave width.
static bool RepairStreamWave64(const StreamView& sv, StreamBuilder& b, std::vector<std::vector<char>>& keep) {
    bool any = false;
    keep.reserve(16);
    for (auto& it : sv.items) {
        switch (it.type) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: {
            auto bc = &((const SubObj<D3D12_SHADER_BYTECODE>*)it.ptr)->inner;
            if (NeedsWaveRepair(bc)) {
                keep.emplace_back();
                if (RepairWave64(*bc, keep.back())) {
                    b.add(it.type, D3D12_SHADER_BYTECODE{keep.back().data(), keep.back().size()});
                    any = true;
                    continue;
                }
                keep.pop_back();
            }
            break;
        }
        default: break;
        }
        b.raw(it.ptr, it.size);
    }
    return any;
}

static HRESULT STDMETHODCALLTYPE Hk_CreateGraphicsPipelineState(ID3D12Device* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d,
                                                                REFIID riid, void** out) {
    auto orig = ORIG(t_devCreateGraphicsPipelineState, self, decltype(&Hk_CreateGraphicsPipelineState));
    if (!d) return orig(self, d, riid, out);

    D3D12_GRAPHICS_PIPELINE_STATE_DESC cd = *d;
    ShaderBlobPtr cached[5];
    D3D12_SHADER_BYTECODE* cbcs[5] = {&cd.VS, &cd.HS, &cd.DS, &cd.GS, &cd.PS};
    bool preReplaced = false;
    for (int i = 0; i < 5; i++) {
        if ((cached[i] = FindReplacement(cbcs[i]))) {
            *cbcs[i] = {cached[i]->data(), cached[i]->size()};
            preReplaced = true;
        }
    }
    HRESULT hr = orig(self, preReplaced ? &cd : d, riid, out);
    if (FAILED(hr)) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC nd = preReplaced ? cd : *d;
        std::vector<char> low[5];
        D3D12_SHADER_BYTECODE* bcs[5] = {&nd.VS, &nd.HS, &nd.DS, &nd.GS, &nd.PS};
        bool any = false;
        for (int i = 0; i < 5; i++)
            if (!cached[i] && Needs16(bcs[i]) && Lower16(*bcs[i], low[i])) {
                *bcs[i] = {low[i].data(), low[i].size()};
                any = true;
            }
        if (any) {
            hr = orig(self, &nd, riid, out);
            LOG_N(300, "game graphics pipeline retried with 16-bit-lowered shaders -> %08x", hr);
            if (SUCCEEDED(hr)) return hr;
        }
        std::vector<char> wave[5];
        bool anyWave = false;
        for (int i = 0; i < 5; i++)
            if (!cached[i] && NeedsWaveRepair(bcs[i]) && RepairWave64(*bcs[i], wave[i])) {
                *bcs[i] = {wave[i].data(), wave[i].size()};
                anyWave = true;
            }
        if (anyWave) {
            hr = orig(self, &nd, riid, out);
            LOG_N(300, "game graphics pipeline retried with wave-size-repaired shaders -> %08x", hr);
            if (SUCCEEDED(hr)) return hr;
        }
        std::string line;
        ReportFailedShader(line, "vs", &d->VS);
        ReportFailedShader(line, "hs", &d->HS);
        ReportFailedShader(line, "ds", &d->DS);
        ReportFailedShader(line, "gs", &d->GS);
        ReportFailedShader(line, "ps", &d->PS);
        LOG_N(300, "game pipeline creation failed %08x (graphics):%s", hr, line.c_str());
        if (out) hr = ReturnSkipTokenPso(self, riid, out);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hk_CreateComputePipelineState(ID3D12Device* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d,
                                                               REFIID riid, void** out) {
    auto orig = ORIG(t_devCreateComputePipelineState, self, decltype(&Hk_CreateComputePipelineState));
    if (!d) return orig(self, d, riid, out);

    D3D12_COMPUTE_PIPELINE_STATE_DESC cd = *d;
    ShaderBlobPtr cached = FindReplacement(&cd.CS);
    if (cached) cd.CS = {cached->data(), cached->size()};

    HRESULT hr = orig(self, cached ? &cd : d, riid, out);
    if (FAILED(hr)) {
        if (!cached) {
            std::vector<char> low;
            if (Needs16(&d->CS) && Lower16(d->CS, low)) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC nd = *d;
                nd.CS = {low.data(), low.size()};
                hr = orig(self, &nd, riid, out);
                LOG_N(300, "compute pipeline retried with a 16-bit-lowered shader -> %08x", hr);
                if (SUCCEEDED(hr)) return hr;
            }
            std::vector<char> wave;
            if (NeedsWaveRepair(&d->CS) && RepairWave64(d->CS, wave)) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC nd = *d;
                nd.CS = {wave.data(), wave.size()};
                hr = orig(self, &nd, riid, out);
                LOG_N(300, "compute pipeline retried with a wave-size-repaired shader -> %08x", hr);
                if (SUCCEEDED(hr)) return hr;
            }
        }
        std::string line;
        ReportFailedShader(line, "cs", &d->CS);
        LOG_N(300, "compute pipeline creation failed %08x:%s", hr, line.c_str());
        if (out) hr = ReturnSkipTokenPso(self, riid, out);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hk_CreatePipelineState(ID3D12Device2* self, const D3D12_PIPELINE_STATE_STREAM_DESC* desc,
                                                        REFIID riid, void** out) {
    auto orig = ORIG(t_devCreatePipelineState, self, decltype(&Hk_CreatePipelineState));
    StreamView sv(desc);
    if (!sv.ok) {
        LOG_N(20, "CreatePipelineState: unknown subobject type, passing through");
        return orig(self, desc, riid, out);
    }
    auto msBc = sv.shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS);
    if (!msBc) {
        StreamBuilder preB;
        std::vector<ShaderBlobPtr> preKeep;
        bool preReplaced = ReplaceStreamCached(sv, preB, preKeep);
        auto preDesc = preB.desc();
        HRESULT hr = orig(self, preReplaced ? &preDesc : desc, riid, out);
        if (FAILED(hr)) {
            StreamView curSv(preReplaced ? &preDesc : desc);
            StreamBuilder b;
            std::vector<std::vector<char>> keep;
            if (LowerStream16(curSv, b, keep)) {
                auto nd = b.desc();
                HRESULT hr2 = orig(self, &nd, riid, out);
                LOG_N(300, "game pipeline retried with 16-bit-lowered shaders -> %08x", hr2);
                if (SUCCEEDED(hr2)) return hr2;
            }
            StreamBuilder wb;
            std::vector<std::vector<char>> wkeep;
            if (RepairStreamWave64(curSv, wb, wkeep)) {
                auto nd = wb.desc();
                HRESULT hr2 = orig(self, &nd, riid, out);
                LOG_N(300, "game pipeline retried with wave-size-repaired shaders -> %08x", hr2);
                if (SUCCEEDED(hr2)) return hr2;
            }
            ReportFailedStream(sv, hr);
            if (out) hr = ReturnSkipTokenPso(self, riid, out);
        }
        return hr;
    }

    auto psBc = sv.shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS);
    auto asBc = sv.shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS);
    auto e = new EmuPso;
    e->ms = ShaderId(*msBc);
    e->ps = psBc ? ShaderId(*psBc) : "none";
    e->amplification = asBc != nullptr;
    std::string as = asBc ? ShaderId(*asBc) : "none";
    DumpMeshPipeline(sv, e->ms, e->ps, as);
    if (auto rsItem = sv.find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE)) {
        e->rs = ((const SubObj<ID3D12RootSignature*>*)rsItem->ptr)->inner;
        if (e->rs) e->rs->AddRef();  // kept for late builds
    }
    if (psBc) {
        if (auto repl = FindReplacement(psBc)) {
            e->psBytes = *repl;
        } else {
            e->psBytes.assign((const char*)psBc->pShaderBytecode, (const char*)psBc->pShaderBytecode + psBc->BytecodeLength);
            if (g_native16.load() == 0 && Needs16(psBc)) {
                std::vector<char> low;
                if (Lower16(*psBc, low)) e->psBytes = std::move(low);  // the emulated pipeline pairs it with our VS
            }
        }
    }

    // Null pipeline for the app; base stream kept for building the emulated one.
    StreamBuilder base;
    for (auto& it : sv.items) {
        switch (it.type) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
            break;
        default:
            base.raw(it.ptr, it.size);
        }
    }
    e->baseStream = base.buf;
    StreamBuilder b;
    b.raw(base.buf.data(), base.buf.size());
    b.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE{kNullVs, sizeof(kNullVs)});
    b.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    auto nd = b.desc();

    RsInfo* nullRi = e->rs ? FindRs(e->rs) : nullptr;
    Hash128 nh;
    FeedBaseStreamKey(nh, e->baseStream, nullRi);
    // Include ms+ps identity in the null key so distinct mesh PSOs never alias in pso_cache.bin.
    nh.feed(e->ms.data(), e->ms.size());
    nh.feed(e->ps.data(), e->ps.size());
    std::wstring nullLibKey = nh.key(L"null_");

    HRESULT hr = S_OK;
    if (!out || !PsoLibLoadStream(self, nullLibKey, nd, riid, out)) {
        hr = orig(self, &nd, riid, out);
        if (SUCCEEDED(hr) && out && *out) {
            ID3D12PipelineState* np = nullptr;
            if (SUCCEEDED(((IUnknown*)*out)->QueryInterface(IID_PPV_ARGS(&np)))) {
                PsoLibStore(self, nullLibKey, np);
                np->Release();
            }
        }
    }

    const char* why = "";
    bool have = SUCCEEDED(hr) && BuildEmu(e, self, &why);
    if (!have && e->noPrecache) DumpMeshPipeline(sv, e->ms, e->ps, as, true);
    LOG_N(400, "mesh PSO ms=%s ps=%s as=%s -> %s%s %08x", e->ms.c_str(), e->ps.c_str(), as.c_str(),
          have ? "emulated" : "null: ", why, hr);
    if (SUCCEEDED(hr) && out && *out) {
        ID3D12PipelineState* pso = nullptr;
        if (SUCCEEDED(((IUnknown*)*out)->QueryInterface(IID_PPV_ARGS(&pso)))) {
            {
                std::unique_lock<std::shared_mutex> lk(g_psoMu);
                g_emuPso[pso] = e;
            }
            g_emuPsoGen.fetch_add(1, std::memory_order_release);
            pso->Release();
        }
    } else {
        delete e;
    }
    return hr;
}

// ---------------------------------------------------------------------------------------------
// Pipeline libraries: never serve or store emulated mesh pipelines or skip-tokens, and swap
// repaired (lower16 / wave64) bytecode proactively so UE4's PSO library caches fixed pipelines.
// ---------------------------------------------------------------------------------------------

static HRESULT STDMETHODCALLTYPE Hk_LibLoadGraphicsPipeline(ID3D12PipelineLibrary* self, LPCWSTR name,
                                                            const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d,
                                                            REFIID riid, void** out) {
    auto orig = ORIG(t_libLoadGraphicsPipeline, self, decltype(&Hk_LibLoadGraphicsPipeline));
    if (!d) return orig(self, name, d, riid, out);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC cd = *d;
    ShaderBlobPtr cached[5];
    D3D12_SHADER_BYTECODE* bcs[5] = {&cd.VS, &cd.HS, &cd.DS, &cd.GS, &cd.PS};
    bool any = false;
    for (int i = 0; i < 5; i++)
        if ((cached[i] = FindReplacement(bcs[i]))) {
            *bcs[i] = {cached[i]->data(), cached[i]->size()};
            any = true;
        }
    return orig(self, name, any ? &cd : d, riid, out);
}

static HRESULT STDMETHODCALLTYPE Hk_LibLoadComputePipeline(ID3D12PipelineLibrary* self, LPCWSTR name,
                                                           const D3D12_COMPUTE_PIPELINE_STATE_DESC* d,
                                                           REFIID riid, void** out) {
    auto orig = ORIG(t_libLoadComputePipeline, self, decltype(&Hk_LibLoadComputePipeline));
    if (!d) return orig(self, name, d, riid, out);
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd = *d;
    ShaderBlobPtr cached = FindReplacement(&cd.CS);
    if (cached) cd.CS = {cached->data(), cached->size()};
    return orig(self, name, cached ? &cd : d, riid, out);
}

static HRESULT STDMETHODCALLTYPE Hk_LibLoadPipeline(ID3D12PipelineLibrary1* self, LPCWSTR name,
                                                    const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out) {
    auto orig = ORIG(t_libLoadPipeline, self, decltype(&Hk_LibLoadPipeline));
    StreamView sv(desc);
    if (sv.ok) {
        if (sv.shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) || sv.shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS))
            return E_INVALIDARG;  // forced cache miss
        StreamBuilder b;
        std::vector<ShaderBlobPtr> keep;
        if (ReplaceStreamCached(sv, b, keep)) {
            auto nd = b.desc();
            return orig(self, name, &nd, riid, out);
        }
    }
    return orig(self, name, desc, riid, out);
}

static HRESULT STDMETHODCALLTYPE Hk_LibStorePipeline(ID3D12PipelineLibrary* self, LPCWSTR name, ID3D12PipelineState* pso) {
    if ((void*)self != g_internalPsoLib.load(std::memory_order_relaxed) && (IsSkipTokenPso(pso) || FindEmu(pso)))
        return S_OK;
    return ORIG(t_libStorePipeline, self, decltype(&Hk_LibStorePipeline))(self, name, pso);
}

static HRESULT STDMETHODCALLTYPE Hk_CreatePipelineLibrary(ID3D12Device1* self, const void* blob, SIZE_T len, REFIID riid,
                                                          void** out) {
    HRESULT hr = ORIG(t_devCreatePipelineLibrary, self, decltype(&Hk_CreatePipelineLibrary))(self, blob, len, riid, out);
    if (SUCCEEDED(hr) && out && *out) {
        ID3D12PipelineLibrary* lib0 = nullptr;
        if (SUCCEEDED(((IUnknown*)*out)->QueryInterface(IID_PPV_ARGS(&lib0)))) {
            HookSlot(t_libStorePipeline, lib0, kLibStorePipeline, (void*)&Hk_LibStorePipeline);
            HookSlot(t_libLoadGraphicsPipeline, lib0, kLibLoadGraphicsPipeline, (void*)&Hk_LibLoadGraphicsPipeline);
            HookSlot(t_libLoadComputePipeline, lib0, kLibLoadComputePipeline, (void*)&Hk_LibLoadComputePipeline);
            lib0->Release();
        }
        ID3D12PipelineLibrary1* lib1 = nullptr;
        if (SUCCEEDED(((IUnknown*)*out)->QueryInterface(IID_PPV_ARGS(&lib1)))) {
            HookSlot(t_libLoadPipeline, lib1, kLibLoadPipeline, (void*)&Hk_LibLoadPipeline);
            lib1->Release();
        }
    }
    return hr;
}

// ---------------------------------------------------------------------------------------------
// Command signatures (lock-free fast table for the hot ExecuteIndirect path)
// ---------------------------------------------------------------------------------------------

struct FastMeshSig {
    std::atomic<ID3D12CommandSignature*> sig{nullptr};
    std::atomic<UINT> stride{0};
};
static FastMeshSig g_fastMeshSigs[16];
static std::atomic<int> g_fastMeshSigCount{0};
static std::shared_mutex g_sigMu;
// Fallback map if more than 16 distinct mesh command signatures are ever created.
static std::unordered_map<ID3D12CommandSignature*, UINT> g_meshSigs;

static inline bool LookupMeshSig(ID3D12CommandSignature* sig, UINT& stride) {
    int n = g_fastMeshSigCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++) {
        if (g_fastMeshSigs[i].sig.load(std::memory_order_relaxed) == sig) {
            stride = g_fastMeshSigs[i].stride.load(std::memory_order_relaxed);
            return true;
        }
    }
    if (n < 16) return false;
    std::shared_lock<std::shared_mutex> lk(g_sigMu);
    auto it = g_meshSigs.find(sig);
    if (it == g_meshSigs.end()) return false;
    stride = it->second;
    return true;
}

static HRESULT STDMETHODCALLTYPE Hk_CreateCommandSignature(ID3D12Device* self, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                                           ID3D12RootSignature* rs, REFIID riid, void** out) {
    auto orig = ORIG(t_devCreateCommandSignature, self, decltype(&Hk_CreateCommandSignature));
    HRESULT hr = orig(self, desc, rs, riid, out);
    bool mesh = false;
    for (UINT i = 0; i < desc->NumArgumentDescs; i++)
        mesh |= desc->pArgumentDescs[i].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
    if (mesh && FAILED(hr)) {
        // Runtimes or drivers without mesh shader support may reject DISPATCH_MESH. The signature is only a
        // key for Hk_ClExecuteIndirect and never executed, so stand in a DISPATCH one with the same layout.
        std::vector<D3D12_INDIRECT_ARGUMENT_DESC> args(desc->pArgumentDescs, desc->pArgumentDescs + desc->NumArgumentDescs);
        for (auto& a : args)
            if (a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH) a.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC d2 = *desc;
        d2.pArgumentDescs = args.data();
        HRESULT hr2 = orig(self, &d2, rs, riid, out);
        LOG_N(5, "mesh command signature rejected (%08x); DISPATCH stand-in -> %08x", hr, hr2);
        hr = hr2;
    }
    if (mesh) {
        LOG_N(50, "mesh command signature: %u args, stride %u -> %08x", desc->NumArgumentDescs, desc->ByteStride, hr);
        if (SUCCEEDED(hr) && out && *out) {
            ID3D12CommandSignature* sig = nullptr;
            if (SUCCEEDED(((IUnknown*)*out)->QueryInterface(IID_PPV_ARGS(&sig)))) {
                UINT st = (desc->NumArgumentDescs == 1) ? desc->ByteStride : 0;
                std::unique_lock<std::shared_mutex> lk(g_sigMu);
                bool updated = false;
                int n = g_fastMeshSigCount.load(std::memory_order_relaxed);
                for (int i = 0; i < n; i++) {
                    if (g_fastMeshSigs[i].sig.load(std::memory_order_relaxed) == sig) {
                        g_fastMeshSigs[i].stride.store(st, std::memory_order_relaxed);
                        updated = true;
                        break;
                    }
                }
                if (!updated && n < 16) {
                    g_fastMeshSigs[n].sig.store(sig, std::memory_order_relaxed);
                    g_fastMeshSigs[n].stride.store(st, std::memory_order_relaxed);
                    g_fastMeshSigCount.store(n + 1, std::memory_order_release);
                    updated = true;
                }
                if (!updated) g_meshSigs[sig] = st;
                sig->Release();
            }
        }
    }
    return hr;
}

// ---------------------------------------------------------------------------------------------
// Command lists (zero-heap-allocation root binding state & lazy graphics/compute restoration)
// ---------------------------------------------------------------------------------------------

constexpr UINT kMaxRootSlots = 64;

struct RootArg {
    enum Kind : uint8_t { None, Table, Consts, Cbv, Srv, Uav } kind = None;
    uint8_t numConsts = 0;
    UINT64 value = 0;                // GPU handle / GPU VA
    UINT consts[kMaxRootSlots] = {}; // D3D12 root signature budget is at most 64 DWORDs total
};

struct BindState {
    ID3D12RootSignature* rs = nullptr;
    UINT count = 0;
    RootArg args[kMaxRootSlots];
    void reset(ID3D12RootSignature* r) {
        rs = r;
        for (UINT i = 0; i < count; i++) {
            args[i].kind = RootArg::None;
            args[i].numConsts = 0;
        }
        count = 0;
    }
    RootArg& at(UINT i) {
        if (i >= kMaxRootSlots) i = kMaxRootSlots - 1;
        if (count <= i) count = i + 1;
        return args[i];
    }
};

struct ClState {
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12PipelineState* pso = nullptr;
    EmuPso* emu = nullptr;
    ID3D12PipelineState* hwPso = nullptr;  // PSO currently bound on the underlying D3D12 command list
    bool skipping = false;
    D3D12_PRIMITIVE_TOPOLOGY topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    D3D12_PRIMITIVE_TOPOLOGY hwTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    bool hasIb = false;
    D3D12_INDEX_BUFFER_VIEW ib = {};
    bool hwEmuIb = false;
    UINT hwEmuIbRegion = 0;
    bool emuGfxDirty = false;
    ID3D12RootSignature* emuGfxSrvRs = nullptr;
    ID3D12RootSignature* emuGfxOffRs = nullptr;
    UINT emuGfxOff[kEmuOffDwords] = {};
    BindState gfx, cmp;
    ID3D12RootSignature* retainedComputeRs = nullptr;
    bool emuCmpUavBound = false;
    bool emuCmpOffValid = false;
    UINT emuCmpOff[kEmuOffDwords] = {};
    uint64_t gfxDirty = ~0ull;
    bool opaqueState = false;
    ID3D12DescriptorHeap* heaps[2] = {};
    ID3D12Resource* lastArgsRes = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS lastArgsVA = 0;
    // States of the emulation buffers in this command list (returned to COMMON at Close).
    D3D12_RESOURCE_STATES scratchState = D3D12_RESOURCE_STATE_COMMON;
    void clearBindings(ID3D12PipelineState* p, bool skip, EmuPso* e) {
        pso = p;
        emu = e;
        hwPso = (p && !skip && !e) ? p : nullptr;
        skipping = skip;
        topo = hwTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        hasIb = false;
        hwEmuIb = false;
        hwEmuIbRegion = 0;
        emuGfxDirty = false;
        emuGfxSrvRs = nullptr;
        emuGfxOffRs = nullptr;
        gfx.reset(nullptr);
        cmp.reset(nullptr);
        retainedComputeRs = nullptr;
        emuCmpUavBound = false;
        emuCmpOffValid = false;
        gfxDirty = ~0ull;
        opaqueState = false;
        heaps[0] = heaps[1] = nullptr;
        lastArgsRes = nullptr;
        lastArgsVA = 0;
    }
    void reset(ID3D12PipelineState* p, bool skip, EmuPso* e) {
        clearBindings(p, skip, e);
        scratchState = D3D12_RESOURCE_STATE_COMMON;
    }
};

static std::shared_mutex g_clMu;
static std::unordered_map<void*, ClState*> g_cl;

static ClState* Cl(void* list) {
    thread_local void* lastList = nullptr;
    thread_local ClState* lastState = nullptr;
    if (list == lastList) return lastState;
    ClState* s;
    {
        std::shared_lock<std::shared_mutex> lk(g_clMu);
        auto it = g_cl.find(list);
        s = it == g_cl.end() ? nullptr : it->second;
    }
    if (!s) {
        std::unique_lock<std::shared_mutex> lk(g_clMu);
        auto& slot = g_cl[list];
        if (!slot) slot = new ClState;
        s = slot;
    }
    lastList = list;
    lastState = s;
    return s;
}

using List = ID3D12GraphicsCommandList6;
static void RestoreComputeState(List* self, ClState* s);
static void RestoreGfxAfterEmu(List* self, ClState* s);
static void ReturnScratchToCommonOnClose(List* self, ClState* s);

static HRESULT STDMETHODCALLTYPE Hk_ClClose(List* self) {
    ClState* s = Cl(self);
    if (s->retainedComputeRs) RestoreComputeState(self, s);
    if (s->emuGfxDirty) RestoreGfxAfterEmu(self, s);
    ReturnScratchToCommonOnClose(self, s);
    return ORIG(t_clClose, self, decltype(&Hk_ClClose))(self);
}

static HRESULT STDMETHODCALLTYPE Hk_ClReset(List* self, ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso) {
    bool skip = IsSkipTokenPso(pso);
    EmuPso* e = skip ? nullptr : LookupEmuFast(pso);
    ID3D12PipelineState* hw = (skip || e) ? nullptr : pso;
    Cl(self)->reset(skip ? nullptr : pso, skip, e);
    return ORIG(t_clReset, self, decltype(&Hk_ClReset))(self, alloc, hw);
}

static void STDMETHODCALLTYPE Hk_ClClearState(List* self, ID3D12PipelineState* pso) {
    bool skip = IsSkipTokenPso(pso);
    EmuPso* e = skip ? nullptr : LookupEmuFast(pso);
    ID3D12PipelineState* hw = (skip || e) ? nullptr : pso;
    Cl(self)->clearBindings(skip ? nullptr : pso, skip, e);  // resource barrier states survive ClearState
    ORIG(t_clClearState, self, decltype(&Hk_ClClearState))(self, hw);
}

static void STDMETHODCALLTYPE Hk_ClSetPipelineState(List* self, ID3D12PipelineState* pso) {
    ClState* s = Cl(self);
    bool skip = IsSkipTokenPso(pso);
    EmuPso* e = skip ? nullptr : LookupEmuFast(pso);
    s->skipping = skip;
    s->pso = skip ? nullptr : pso;
    s->emu = e;
    // Never bind skip-token or dummy kNullVs mesh PSOs to the hardware command list.
    if (!skip && !e && s->hwPso != pso) {
        s->hwPso = pso;
        ORIG(t_clSetPipelineState, self, decltype(&Hk_ClSetPipelineState))(self, pso);
    }
}

static void STDMETHODCALLTYPE Hk_ClDrawInstanced(List* self, UINT a, UINT b, UINT c, UINT d) {
    ClState* s = Cl(self);
    if (s->skipping) return;
    if (s->emuGfxDirty) RestoreGfxAfterEmu(self, s);
    ORIG(t_clDrawInstanced, self, decltype(&Hk_ClDrawInstanced))(self, a, b, c, d);
}

static void STDMETHODCALLTYPE Hk_ClDrawIndexedInstanced(List* self, UINT a, UINT b, UINT c, INT d, UINT e) {
    ClState* s = Cl(self);
    if (s->skipping) return;
    if (s->emuGfxDirty) RestoreGfxAfterEmu(self, s);
    ORIG(t_clDrawIndexedInstanced, self, decltype(&Hk_ClDrawIndexedInstanced))(self, a, b, c, d, e);
}

static void STDMETHODCALLTYPE Hk_ClDispatch(List* self, UINT x, UINT y, UINT z) {
    ClState* s = Cl(self);
    if (s->skipping) return;
    if (s->retainedComputeRs) RestoreComputeState(self, s);
    if (s->pso && !s->emu && s->hwPso != s->pso) {
        s->hwPso = s->pso;
        ORIG(t_clSetPipelineState, self, decltype(&Hk_ClSetPipelineState))(self, s->pso);
    }
    ORIG(t_clDispatch, self, decltype(&Hk_ClDispatch))(self, x, y, z);
}

static void STDMETHODCALLTYPE Hk_ClExecuteBundle(List* self, ID3D12GraphicsCommandList* bundle) {
    ClState* s = Cl(self);
    if (s->retainedComputeRs) RestoreComputeState(self, s);
    if (s->emuGfxDirty) RestoreGfxAfterEmu(self, s);
    s->hwPso = nullptr;
    s->hwTopo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    s->hwEmuIb = false;
    s->emuGfxSrvRs = s->emuGfxOffRs = nullptr;
    s->opaqueState = true;
    ORIG(t_clExecuteBundle, self, decltype(&Hk_ClExecuteBundle))(self, bundle);
}

static void STDMETHODCALLTYPE Hk_ClSetDescriptorHeaps(List* self, UINT n, ID3D12DescriptorHeap* const* heaps) {
    ClState* s = Cl(self);
    ID3D12DescriptorHeap* next[2] = {};
    for (UINT i = 0; i < n; i++) {
        if (!heaps[i]) continue;
        UINT t = (UINT)heaps[i]->GetDesc().Type;
        if (t < 2) next[t] = heaps[i];
    }
    if (s->heaps[0] != next[0] || s->heaps[1] != next[1]) {
        if (s->retainedComputeRs) RestoreComputeState(self, s);
        for (UINT i = 0; i < s->gfx.count; i++)
            if (s->gfx.args[i].kind == RootArg::Table) s->gfx.args[i].kind = RootArg::None;
        for (UINT i = 0; i < s->cmp.count; i++)
            if (s->cmp.args[i].kind == RootArg::Table) s->cmp.args[i].kind = RootArg::None;
        s->emuGfxSrvRs = nullptr;
        s->emuCmpUavBound = false;
        s->gfxDirty = ~0ull;
        s->heaps[0] = next[0];
        s->heaps[1] = next[1];
    }
    ORIG(t_clSetDescriptorHeaps, self, decltype(&Hk_ClSetDescriptorHeaps))(self, n, heaps);
}

static void STDMETHODCALLTYPE Hk_ClSetProtectedResourceSession(List* self, ID3D12ProtectedResourceSession* session) {
    Cl(self)->clearBindings(nullptr, false, nullptr);
    ORIG(t_clSetProtectedResourceSession, self, decltype(&Hk_ClSetProtectedResourceSession))(self, session);
}

static void STDMETHODCALLTYPE Hk_ClInitializeMetaCommand(List* self, ID3D12MetaCommand* cmd, const void* p, SIZE_T sz) {
    ClState* s = Cl(self);
    if (s->retainedComputeRs) RestoreComputeState(self, s);
    if (s->emuGfxDirty) RestoreGfxAfterEmu(self, s);
    s->hwPso = nullptr;
    s->opaqueState = true;
    ORIG(t_clInitializeMetaCommand, self, decltype(&Hk_ClInitializeMetaCommand))(self, cmd, p, sz);
}

static void STDMETHODCALLTYPE Hk_ClExecuteMetaCommand(List* self, ID3D12MetaCommand* cmd, const void* p, SIZE_T sz) {
    ClState* s = Cl(self);
    if (s->retainedComputeRs) RestoreComputeState(self, s);
    if (s->emuGfxDirty) RestoreGfxAfterEmu(self, s);
    s->hwPso = nullptr;
    s->opaqueState = true;
    ORIG(t_clExecuteMetaCommand, self, decltype(&Hk_ClExecuteMetaCommand))(self, cmd, p, sz);
}

static void STDMETHODCALLTYPE Hk_ClDispatchRays(List* self, const D3D12_DISPATCH_RAYS_DESC* desc) {
    ClState* s = Cl(self);
    if (s->skipping) return;
    if (s->retainedComputeRs) RestoreComputeState(self, s);
    if (s->pso && !s->emu && s->hwPso != s->pso) {
        s->hwPso = s->pso;
        ORIG(t_clSetPipelineState, self, decltype(&Hk_ClSetPipelineState))(self, s->pso);
    }
    ORIG(t_clDispatchRays, self, decltype(&Hk_ClDispatchRays))(self, desc);
}

static void STDMETHODCALLTYPE Hk_ClRSSetShadingRate(List* self, D3D12_SHADING_RATE r, const D3D12_SHADING_RATE_COMBINER* c) {
    if (g_vrsTier.load(std::memory_order_relaxed) == 0) return;
    ORIG(t_clRSSetShadingRate, self, decltype(&Hk_ClRSSetShadingRate))(self, r, c);
}

static void STDMETHODCALLTYPE Hk_ClRSSetShadingRateImage(List* self, ID3D12Resource* img) {
    if (g_vrsTier.load(std::memory_order_relaxed) == 0) return;
    ORIG(t_clRSSetShadingRateImage, self, decltype(&Hk_ClRSSetShadingRateImage))(self, img);
}

static void STDMETHODCALLTYPE Hk_ClSetComputeRootSignature(List* self, ID3D12RootSignature* rs) {
    ClState* s = Cl(self);
    s->retainedComputeRs = nullptr;
    s->emuCmpUavBound = false;
    s->emuCmpOffValid = false;
    s->gfxDirty = ~0ull;
    s->cmp.reset(rs);
    ORIG(t_clSetComputeRootSignature, self, decltype(&Hk_ClSetComputeRootSignature))(self, rs);
}

static void STDMETHODCALLTYPE Hk_ClSetGraphicsRootSignature(List* self, ID3D12RootSignature* rs) {
    ClState* s = Cl(self);
    if (s->gfx.rs != rs) s->gfxDirty = ~0ull;
    s->emuGfxSrvRs = nullptr;
    s->emuGfxOffRs = nullptr;
    s->gfx.reset(rs);
    ORIG(t_clSetGraphicsRootSignature, self, decltype(&Hk_ClSetGraphicsRootSignature))(self, rs);
}

// Root argument setters: slot 31..42 alternate compute/graphics.
#define ROOT_SETTER(Name, slot, isGfx, Params, Record, Call)                                       \
    static void STDMETHODCALLTYPE Name Params {                                                    \
        ClState* _s = Cl(self);                                                                    \
        if constexpr (isGfx) {                                                                     \
            _s->gfxDirty |= (i < 64 ? (1ull << i) : ~0ull);                                        \
        } else if (_s->retainedComputeRs) {                                                        \
            RestoreComputeState(self, _s);                                                         \
        }                                                                                          \
        BindState& bs = isGfx ? _s->gfx : _s->cmp;                                                 \
        Record;                                                                                    \
        ((decltype(&Name))OrigFor(t_clSetRoot[slot - 31], self))Call;                              \
    }

#define TABLE_REC { if (i < kMaxRootSlots) { auto& a = bs.at(i); a.kind = RootArg::Table; a.value = h.ptr; } }
#define C1_REC { if (i < kMaxRootSlots && off < kMaxRootSlots) { auto& a = bs.at(i); if (a.kind != RootArg::Consts) { a.kind = RootArg::Consts; a.numConsts = 0; } if (a.numConsts <= off) { memset(a.consts + a.numConsts, 0, (off + 1 - a.numConsts) * 4); a.numConsts = (uint8_t)(off + 1); } a.consts[off] = v; } }
#define CN_REC { if (i < kMaxRootSlots && off < kMaxRootSlots) { UINT _n = (off + n <= kMaxRootSlots) ? n : (kMaxRootSlots - off); auto& a = bs.at(i); if (a.kind != RootArg::Consts) { a.kind = RootArg::Consts; a.numConsts = 0; } if (a.numConsts < off) memset(a.consts + a.numConsts, 0, (off - a.numConsts) * 4); if (a.numConsts < off + _n) a.numConsts = (uint8_t)(off + _n); memcpy(a.consts + off, p, _n * 4); } }
#define VA_REC(K) { if (i < kMaxRootSlots) { auto& a = bs.at(i); a.kind = RootArg::K; a.value = va; } }

ROOT_SETTER(Hk_CSetTable, 31, false, (List* self, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h), TABLE_REC, (self, i, h))
ROOT_SETTER(Hk_GSetTable, 32, true, (List* self, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h), TABLE_REC, (self, i, h))
ROOT_SETTER(Hk_CSetC1, 33, false, (List* self, UINT i, UINT v, UINT off), C1_REC, (self, i, v, off))
ROOT_SETTER(Hk_GSetC1, 34, true, (List* self, UINT i, UINT v, UINT off), C1_REC, (self, i, v, off))
ROOT_SETTER(Hk_CSetCN, 35, false, (List* self, UINT i, UINT n, const void* p, UINT off), CN_REC, (self, i, n, p, off))
ROOT_SETTER(Hk_GSetCN, 36, true, (List* self, UINT i, UINT n, const void* p, UINT off), CN_REC, (self, i, n, p, off))
ROOT_SETTER(Hk_CSetCbv, 37, false, (List* self, UINT i, D3D12_GPU_VIRTUAL_ADDRESS va), VA_REC(Cbv), (self, i, va))
ROOT_SETTER(Hk_GSetCbv, 38, true, (List* self, UINT i, D3D12_GPU_VIRTUAL_ADDRESS va), VA_REC(Cbv), (self, i, va))
ROOT_SETTER(Hk_CSetSrv, 39, false, (List* self, UINT i, D3D12_GPU_VIRTUAL_ADDRESS va), VA_REC(Srv), (self, i, va))
ROOT_SETTER(Hk_GSetSrv, 40, true, (List* self, UINT i, D3D12_GPU_VIRTUAL_ADDRESS va), VA_REC(Srv), (self, i, va))
ROOT_SETTER(Hk_CSetUav, 41, false, (List* self, UINT i, D3D12_GPU_VIRTUAL_ADDRESS va), VA_REC(Uav), (self, i, va))
ROOT_SETTER(Hk_GSetUav, 42, true, (List* self, UINT i, D3D12_GPU_VIRTUAL_ADDRESS va), VA_REC(Uav), (self, i, va))

static void STDMETHODCALLTYPE Hk_ClIASetPrimitiveTopology(List* self, D3D12_PRIMITIVE_TOPOLOGY t) {
    ClState* s = Cl(self);
    s->topo = t;
    s->hwTopo = t;
    ORIG(t_clIASetPrimitiveTopology, self, decltype(&Hk_ClIASetPrimitiveTopology))(self, t);
}

static void STDMETHODCALLTYPE Hk_ClIASetIndexBuffer(List* self, const D3D12_INDEX_BUFFER_VIEW* v) {
    ClState* s = Cl(self);
    s->hasIb = v != nullptr;
    if (v) s->ib = *v;
    s->hwEmuIb = false;
    ORIG(t_clIASetIndexBuffer, self, decltype(&Hk_ClIASetIndexBuffer))(self, v);
}

static void STDMETHODCALLTYPE Hk_ClExecuteIndirect(List* self, ID3D12CommandSignature* sig, UINT maxCount,
                                                   ID3D12Resource* args, UINT64 argsOff, ID3D12Resource* count,
                                                   UINT64 countOff);

// ---------------------------------------------------------------------------------------------
// Emulation resources (one set per process; the game has a single device)
// ---------------------------------------------------------------------------------------------

constexpr UINT64 kScratchCap = 256ull << 20;  // usable scratch (must match convert.py); groups beyond it are dropped
constexpr UINT64 kScratchTrash = 1ull << 20;  // writes of dropped groups land here
constexpr UINT64 kDrawArgs = kScratchCap;    // DrawIndexed arguments written by the converted CS (ABI v3)
constexpr UINT kUploadSlots = 4096;            // dispatch sizes for direct DispatchMesh calls (16 bytes each)
constexpr UINT kStatSlots = 1 << 15;           // draw-size samples (DrawIndexed args copied back)
constexpr UINT kProfQueries = 1 << 16;         // timestamp ring: 4 slots per emulated draw (3 used)
constexpr UINT kProfWindow = 8192;             // draws per profile report

struct EmuDev {
    std::mutex mu;
    std::atomic<int> state{0};  // 0 = untried, 1 = ready, -1 = failed (lock-free hot check)
    ID3D12Device* dev = nullptr;
    ID3D12Resource* scratch = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS scratchVA = 0;
    ID3D12CommandSignature* dispatchSig = nullptr;     // {DISPATCH}, stride 12: the game's own arguments
    ID3D12CommandSignature* drawIndexedSig = nullptr;  // {DRAW_INDEXED}
    ID3D12Resource* upload = nullptr;                  // upload heap, persistently mapped
    D3D12_GPU_VIRTUAL_ADDRESS uploadVA = 0;
    UINT* uploadPtr = nullptr;
    std::atomic<UINT> uploadHead{0};
    ID3D12Resource* stats = nullptr;                   // readback heap
    const D3D12_DRAW_INDEXED_ARGUMENTS* statsPtr = nullptr;
    std::atomic<UINT> statsHead{0};
    UINT statsMaxPrims[kStatSlots] = {};
    UINT statsMaxGroups[kStatSlots] = {};
    // Profiling (meshemu\profile.txt): 3 timestamps per emulated draw: start, after cs, after draw.
    bool profile = false;
    ID3D12QueryHeap* qheap = nullptr;
    ID3D12Resource* qrb = nullptr;      // readback, 8 bytes per query
    const UINT64* qptr = nullptr;
    double ticksPerUs = 1000.0;
    std::atomic<UINT64> profDraws{0};
};
static EmuDev g_emu;
static ID3D12Device* g_emu_dev() { return g_emu.dev; }

static ID3D12Resource* MakeHeapBuffer(ID3D12Device* d, D3D12_HEAP_TYPE heap, UINT64 size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp = {heap};
    D3D12_RESOURCE_DESC rd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                              D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ID3D12Resource* r = nullptr;
    HRESULT hr = d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r));
    if (FAILED(hr)) Log("CreateCommittedResource(heap %d, %llu bytes) failed %08x", heap, (unsigned long long)size, hr);
    return r;
}

static ID3D12Resource* MakeBuffer(ID3D12Device* d, UINT64 size) {
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                              D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ID3D12Resource* r = nullptr;
    HRESULT hr = d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                            IID_PPV_ARGS(&r));
    if (FAILED(hr)) Log("CreateCommittedResource(%llu MB) failed %08x", (unsigned long long)(size >> 20), hr);
    return r;
}

static bool EmuInitSlow(List* list) {
    std::lock_guard<std::mutex> lk(g_emu.mu);
    int cur = g_emu.state.load(std::memory_order_relaxed);
    if (cur != 0) return cur > 0;
    auto fail = [] {
        g_emu.state.store(-1, std::memory_order_release);
        return false;
    };
    ID3D12Device* d = nullptr;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&d)))) return fail();
    g_emu.dev = d;
    g_emu.scratch = MakeBuffer(d, kScratchCap + kScratchTrash);
    g_emu.upload = MakeHeapBuffer(d, D3D12_HEAP_TYPE_UPLOAD, kUploadSlots * 16, D3D12_RESOURCE_STATE_GENERIC_READ);
    g_emu.stats = MakeHeapBuffer(d, D3D12_HEAP_TYPE_READBACK, kStatSlots * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS),
                                 D3D12_RESOURCE_STATE_COPY_DEST);
    if (!g_emu.scratch || !g_emu.upload || !g_emu.stats) return fail();
    g_emu.scratch->SetName(L"meshemu scratch");
    g_emu.scratchVA = g_emu.scratch->GetGPUVirtualAddress();
    g_emu.uploadVA = g_emu.upload->GetGPUVirtualAddress();
    D3D12_RANGE none = {0, 0};
    g_emu.upload->Map(0, &none, (void**)&g_emu.uploadPtr);
    g_emu.stats->Map(0, nullptr, (void**)&g_emu.statsPtr);

    g_emu.profile = GetFileAttributesW((g_dir + L"profile.txt").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (g_emu.profile) {
        D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kProfQueries, 0};
        ID3D12CommandQueue* q = nullptr;
        D3D12_COMMAND_QUEUE_DESC cqd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
        UINT64 freq = 0;
        if (SUCCEEDED(d->CreateCommandQueue(&cqd, IID_PPV_ARGS(&q)))) {
            q->GetTimestampFrequency(&freq);
            q->Release();
        }
        g_emu.qrb = MakeHeapBuffer(d, D3D12_HEAP_TYPE_READBACK, kProfQueries * 8ull, D3D12_RESOURCE_STATE_COPY_DEST);
        if (freq && g_emu.qrb && SUCCEEDED(d->CreateQueryHeap(&qd, IID_PPV_ARGS(&g_emu.qheap)))) {
            g_emu.qrb->Map(0, nullptr, (void**)&g_emu.qptr);
            g_emu.ticksPerUs = freq / 1e6;
            Log("profiling enabled (timestamp frequency %llu Hz)", (unsigned long long)freq);
        } else {
            g_emu.profile = false;
            Log("profiling requested but timestamp queries unavailable");
        }
    }

    HRESULT hr;
    D3D12_INDIRECT_ARGUMENT_DESC xa = {D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
    D3D12_COMMAND_SIGNATURE_DESC xsd = {12, 1, &xa, 0};
    if (FAILED(hr = d->CreateCommandSignature(&xsd, nullptr, IID_PPV_ARGS(&g_emu.dispatchSig)))) {
        Log("dispatch command signature failed %08x", hr);
        return fail();
    }
    D3D12_INDIRECT_ARGUMENT_DESC da = {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED};
    D3D12_COMMAND_SIGNATURE_DESC dsd = {sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), 1, &da, 0};
    if (FAILED(hr = d->CreateCommandSignature(&dsd, nullptr, IID_PPV_ARGS(&g_emu.drawIndexedSig)))) {
        Log("draw-indexed command signature failed %08x", hr);
        return fail();
    }
    g_emu.state.store(1, std::memory_order_release);
    Log("emulation resources ready: scratch %llu MB", (unsigned long long)(kScratchCap >> 20));
    return true;
}

static inline bool EmuInit(List* list) {
    int st = g_emu.state.load(std::memory_order_acquire);
    return st != 0 ? (st > 0) : EmuInitSlow(list);
}

// Original (unhooked) command list calls.
#define CL_ORIG(tab, fn) ((decltype(&fn))OrigFor(tab, self))
static inline void* ClVt(List* self, int slot) { return (*(void***)self)[slot]; }

static void Barriers(List* self, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    // ResourceBarrier is not hooked, so the vtable entry is the runtime's.
    using Fn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_RESOURCE_BARRIER*);
    ((Fn)ClVt(self, kClResourceBarrier))(self, n, b);
}

static D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x = {};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
    return x;
}

static D3D12_RESOURCE_BARRIER UavBarrier(ID3D12Resource* r) {
    D3D12_RESOURCE_BARRIER x = {};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    x.UAV.pResource = r;
    return x;
}

static void SetPso(List* self, ID3D12PipelineState* p) { CL_ORIG(t_clSetPipelineState, Hk_ClSetPipelineState)(self, p); }

constexpr D3D12_RESOURCE_STATES kScratchRead = D3D12_RESOURCE_STATE_INDEX_BUFFER |
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT |
    D3D12_RESOURCE_STATE_COPY_SOURCE;

// Move scratch to the given state (tracked per command list); a UAV barrier when it stays UAV.
static void ToStates(List* self, ClState* s, D3D12_RESOURCE_STATES scratch) {
    D3D12_RESOURCE_BARRIER b;
    if (s->scratchState != scratch) {
        b = Transition(g_emu.scratch, s->scratchState, scratch);
        s->scratchState = scratch;
    } else if (scratch == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        b = UavBarrier(g_emu.scratch);
    } else {
        return;
    }
    Barriers(self, 1, &b);
}

static void ReturnScratchToCommonOnClose(List* self, ClState* s) {
    if (s->type == D3D12_COMMAND_LIST_TYPE_DIRECT &&
        s->scratchState != D3D12_RESOURCE_STATE_COMMON && g_emu.scratch) {
        ToStates(self, s, D3D12_RESOURCE_STATE_COMMON);
    }
}

// Bind graphics root arguments as compute root arguments (same root signature).
static void BindAsCompute(List* self, ID3D12RootSignature* rs, const BindState& b) {
    CL_ORIG(t_clSetComputeRootSignature, Hk_ClSetComputeRootSignature)(self, rs);
    for (UINT i = 0; i < b.count; i++) {
        const RootArg& a = b.args[i];
        switch (a.kind) {
        case RootArg::Table:
            ((decltype(&Hk_CSetTable))OrigFor(t_clSetRoot[0], self))(self, i, D3D12_GPU_DESCRIPTOR_HANDLE{a.value});
            break;
        case RootArg::Consts:
            if (a.numConsts)
                ((decltype(&Hk_CSetCN))OrigFor(t_clSetRoot[4], self))(self, i, a.numConsts, a.consts, 0);
            break;
        case RootArg::Cbv: ((decltype(&Hk_CSetCbv))OrigFor(t_clSetRoot[6], self))(self, i, a.value); break;
        case RootArg::Srv: ((decltype(&Hk_CSetSrv))OrigFor(t_clSetRoot[8], self))(self, i, a.value); break;
        case RootArg::Uav: ((decltype(&Hk_CSetUav))OrigFor(t_clSetRoot[10], self))(self, i, a.value); break;
        default: break;
        }
    }
}

static void RestoreComputeState(List* self, ClState* s) {
    if (!s->retainedComputeRs) return;
    s->retainedComputeRs = nullptr;
    s->emuCmpUavBound = false;
    s->emuCmpOffValid = false;
    s->gfxDirty = ~0ull;
    if (s->cmp.rs) BindAsCompute(self, s->cmp.rs, s->cmp);
}

static void RestoreGfxAfterEmu(List* self, ClState* s) {
    if (!s->emuGfxDirty) return;
    s->emuGfxDirty = false;
    if (s->pso && !s->skipping && !s->emu && s->hwPso != s->pso) {
        SetPso(self, s->pso);
        s->hwPso = s->pso;
    }
    if (s->hwEmuIb) {
        CL_ORIG(t_clIASetIndexBuffer, Hk_ClIASetIndexBuffer)(self, s->hasIb ? &s->ib : nullptr);
        s->hwEmuIb = false;
    }
    if (s->topo != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED && s->hwTopo != s->topo) {
        CL_ORIG(t_clIASetPrimitiveTopology, Hk_ClIASetPrimitiveTopology)(self, s->topo);
        s->hwTopo = s->topo;
    }
}

// Retains emulation compute root signature & bindings across consecutive emulated draws on direct lists,
// replaying only dirty graphics root parameters (adapted from FF7RebirthLegacyGPUCompat, MIT).
static void BindEmuCompute(List* self, ClState* s, EmuPso* e) {
    bool canRetain = (s->type == D3D12_COMMAND_LIST_TYPE_DIRECT) && !s->opaqueState;
    bool sameRs = canRetain && (s->retainedComputeRs == e->computeRs);
    if (!sameRs) {
        CL_ORIG(t_clSetComputeRootSignature, Hk_ClSetComputeRootSignature)(self, e->computeRs);
        s->emuCmpUavBound = false;
        s->emuCmpOffValid = false;
    }
    UINT limit = (e->emuUav >= 0 && (UINT)e->emuUav < s->gfx.count) ? (UINT)e->emuUav : s->gfx.count;
    uint64_t mask = sameRs ? s->gfxDirty : ~0ull;
    if (mask) {
        for (UINT i = 0; i < limit; i++) {
            if (i < 64 && !((mask >> i) & 1ull)) continue;
            const RootArg& a = s->gfx.args[i];
            switch (a.kind) {
            case RootArg::Table:
                ((decltype(&Hk_CSetTable))OrigFor(t_clSetRoot[0], self))(self, i, D3D12_GPU_DESCRIPTOR_HANDLE{a.value});
                break;
            case RootArg::Consts:
                if (a.numConsts)
                    ((decltype(&Hk_CSetCN))OrigFor(t_clSetRoot[4], self))(self, i, a.numConsts, a.consts, 0);
                break;
            case RootArg::Cbv: ((decltype(&Hk_CSetCbv))OrigFor(t_clSetRoot[6], self))(self, i, a.value); break;
            case RootArg::Srv: ((decltype(&Hk_CSetSrv))OrigFor(t_clSetRoot[8], self))(self, i, a.value); break;
            case RootArg::Uav: ((decltype(&Hk_CSetUav))OrigFor(t_clSetRoot[10], self))(self, i, a.value); break;
            default: break;
            }
        }
    }
    if (canRetain) {
        s->retainedComputeRs = e->computeRs;
        s->gfxDirty = 0;
    } else {
        s->retainedComputeRs = nullptr;
        s->emuCmpUavBound = false;
        s->emuCmpOffValid = false;
    }
}

static void FinishEmuDrawBatch(List* self, ClState* s) {
    if (s->type != D3D12_COMMAND_LIST_TYPE_DIRECT || s->opaqueState) {
        if (s->retainedComputeRs) RestoreComputeState(self, s);
        else if (s->cmp.rs) BindAsCompute(self, s->cmp.rs, s->cmp);
        RestoreGfxAfterEmu(self, s);
    }
}

static std::atomic<uint64_t> g_skippedDispatchMesh{0}, g_skippedIndirect{0}, g_emulatedIndirect{0}, g_emulatedDirect{0};

static bool EmuReady(List* self, ClState* s, EmuPso* e) {
    if (!e || !EmuInit(self)) return false;
    if (!e->ready.load(std::memory_order_acquire) && !TryLateBuild(e)) return false;
    if (s->gfx.rs != e->rs) {
        LOG_N(20, "mesh draw with root signature %p but PSO expects %p; skipping", s->gfx.rs, e->rs);
        return false;
    }
    return true;
}

// --- GPU timestamp profiling ------------------------------------------------------------------------

static void ProfReport(UINT64 firstDraw) {
    // Draws [firstDraw, firstDraw + kProfWindow) were recorded at least kProfWindow draws ago: long done on the GPU.
    double cs = 0, draw = 0;
    UINT64 lo = ~0ull, hi = 0;
    UINT n = 0;
    for (UINT64 i = firstDraw; i < firstDraw + kProfWindow; i++) {
        const UINT64* q = g_emu.qptr + (i * 4) % kProfQueries;
        if (!q[0] || q[1] < q[0] || q[2] < q[1]) continue;
        cs += double(q[1] - q[0]);
        draw += double(q[2] - q[1]);
        if (q[0] < lo) lo = q[0];
        if (q[2] > hi) hi = q[2];
        n++;
    }
    if (!n || hi <= lo) return;
    double span = double(hi - lo) / g_emu.ticksPerUs / 1000.0, csMs = cs / g_emu.ticksPerUs / 1000.0,
           drawMs = draw / g_emu.ticksPerUs / 1000.0;
    Log("profile: %u draws over %.1f ms of GPU time: emulation %.1f ms (%.0f%%) = cs %.1f ms + draw %.1f ms; "
        "per draw cs %.1f us, draw %.1f us",
        n, span, csMs + drawMs, 100.0 * (csMs + drawMs) / span, csMs, drawMs, 1000.0 * csMs / n, 1000.0 * drawMs / n);
}

static UINT64 ProfBegin(List* self) {
    if (!g_emu.profile) return ~0ull;
    UINT64 d = g_emu.profDraws.fetch_add(1);
    UINT slot = (UINT)((d * 4) % kProfQueries);
    UINT64* q = (UINT64*)g_emu.qptr + slot;
    q[0] = q[1] = q[2] = 0;  // invalid until the GPU resolves them
    using EndQueryFn = void(STDMETHODCALLTYPE*)(List*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT);
    ((EndQueryFn)ClVt(self, kClEndQuery))(self, g_emu.qheap, D3D12_QUERY_TYPE_TIMESTAMP, slot);
    if (d % kProfWindow == 0 && d >= 2 * kProfWindow) ProfReport(d - 2 * kProfWindow);
    return slot;
}

static void ProfMark(List* self, UINT64 slot, UINT i) {
    if (slot == ~0ull) return;
    using EndQueryFn = void(STDMETHODCALLTYPE*)(List*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT);
    ((EndQueryFn)ClVt(self, kClEndQuery))(self, g_emu.qheap, D3D12_QUERY_TYPE_TIMESTAMP, (UINT)slot + i);
    if (i == 2) {
        using ResolveFn = void(STDMETHODCALLTYPE*)(List*, ID3D12QueryHeap*, D3D12_QUERY_TYPE, UINT, UINT, ID3D12Resource*, UINT64);
        ((ResolveFn)ClVt(self, kClResolveQueryData))(self, g_emu.qheap, D3D12_QUERY_TYPE_TIMESTAMP, (UINT)slot, 3,
                                                     g_emu.qrb, slot * 8);
    }
}

// Copy this draw's DrawIndexed arguments (scratch must be readable) to the stats ring; logged periodically.
static void SampleDrawSize(List* self, EmuPso* e) {
    if (!g_emu.profile) return;
    UINT slot = g_emu.statsHead.fetch_add(1) % kStatSlots;
    g_emu.statsMaxPrims[slot] = e->maxPrims;
    g_emu.statsMaxGroups[slot] = e->maxGroups;
    using CopyFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
    ((CopyFn)ClVt(self, kClCopyBufferRegion))(self, g_emu.stats, slot * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS),
                                              g_emu.scratch, kDrawArgs, sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
    if (slot != kStatSlots - 1) return;
    // Whole ring written once: summarize (entries are a frame or two stale at most).
    UINT n = 0, maxG = 0, full = 0;
    double sumG = 0, sumFrac = 0;
    for (UINT i = 0; i < kStatSlots; i++) {
        UINT mp = g_emu.statsMaxPrims[i];
        if (!mp) continue;
        UINT groups = g_emu.statsPtr[i].IndexCountPerInstance / (mp * 3);
        n++;
        sumG += groups;
        sumFrac += (double)groups / g_emu.statsMaxGroups[i];
        if (groups > maxG) maxG = groups;
        if (groups >= g_emu.statsMaxGroups[i]) full++;
    }
    if (n)
        Log("draw sizes over last %u emulated draws: avg %.0f groups, max %u, avg %.2f%% of capacity, %u hit the cap",
            n, sumG / n, maxG, 100.0 * sumFrac / n, full);
}

static void STDMETHODCALLTYPE Hk_ClDispatchMesh(List* self, UINT x, UINT y, UINT z) {
    ClState* s = Cl(self);
    if (s->skipping) return;
    EmuPso* e = s->emu ? s->emu : (s->emu = LookupEmuFast(s->pso));
    if (!EmuReady(self, s, e)) {
        if ((g_skippedDispatchMesh.fetch_add(1, std::memory_order_relaxed) & 0xffff) == 0)
            Log("DispatchMesh skipped (%s pipeline), total %llu", e ? "null" : "unknown",
                (unsigned long long)g_skippedDispatchMesh.load(std::memory_order_relaxed));
        return;
    }
    UINT64 groups = (UINT64)x * y * z;
    if (!groups) return;
    g_emulatedDirect.fetch_add(1, std::memory_order_relaxed);

    // A dispatch larger than scratch holds (maxGroups) is split into chunks of whole xy slices, x rows or x
    // runs, each its own cs + draw with chunk-local group ids; the group offset constants (ABI v10) give the
    // game's code its original SV_GroupID.
    UINT64 mg = e->maxGroups;
    UINT cx = x, cy = y, cz = z;
    if (groups > mg) {
        if ((UINT64)x * y <= mg) cz = (UINT)(mg / ((UINT64)x * y));
        else if (x <= mg) cy = (UINT)(mg / x), cz = 1;
        else cx = (UINT)mg, cy = cz = 1;
        LOG_N(50, "DispatchMesh %ux%ux%u exceeds scratch (%u groups): split into %llu chunks of %ux%ux%u", x, y, z,
              e->maxGroups, (unsigned long long)((x + cx - 1) / cx) * ((y + cy - 1) / cy) * ((z + cz - 1) / cz),
              cx, cy, cz);
    }
    for (UINT oz = 0; oz < z; oz += cz)
        for (UINT oy = 0; oy < y; oy += cy)
            for (UINT ox = 0; ox < x; ox += cx) {
                UINT n[3] = {(std::min)(cx, x - ox), (std::min)(cy, y - oy), (std::min)(cz, z - oz)};
                UINT o[3] = {ox, oy, oz};
                UINT slot = g_emu.uploadHead.fetch_add(1, std::memory_order_relaxed) % kUploadSlots;
                UINT* dims = g_emu.uploadPtr + slot * 4;
                dims[0] = n[0];
                dims[1] = n[1];
                dims[2] = n[2];
                D3D12_GPU_VIRTUAL_ADDRESS dimsVA = g_emu.uploadVA + slot * 16;

                UINT64 prof = ProfBegin(self);
                ToStates(self, s, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                if (s->hwPso != e->cs) { SetPso(self, e->cs); s->hwPso = e->cs; }
                BindEmuCompute(self, s, e);
                if (!s->emuCmpUavBound) {
                    ((decltype(&Hk_CSetUav))OrigFor(t_clSetRoot[10], self))(self, e->emuUav, g_emu.scratchVA);
                    s->emuCmpUavBound = (s->retainedComputeRs != nullptr);
                }
                ((decltype(&Hk_CSetSrv))OrigFor(t_clSetRoot[8], self))(self, e->emuArgs, dimsVA);
                if (!s->emuCmpOffValid || s->emuCmpOff[0] != o[0] || s->emuCmpOff[1] != o[1] || s->emuCmpOff[2] != o[2]) {
                    ((decltype(&Hk_CSetCN))OrigFor(t_clSetRoot[4], self))(self, e->emuOff, kEmuOffDwords, o, 0);
                    if (s->retainedComputeRs) {
                        s->emuCmpOff[0] = o[0]; s->emuCmpOff[1] = o[1]; s->emuCmpOff[2] = o[2];
                        s->emuCmpOffValid = true;
                    }
                }
                CL_ORIG(t_clDispatch, Hk_ClDispatch)(self, n[0], n[1], n[2]);
                ProfMark(self, prof, 1);

                ToStates(self, s, kScratchRead);
                if (s->hwPso != e->gfx) { SetPso(self, e->gfx); s->hwPso = e->gfx; }
                s->emuGfxDirty = true;
                if (s->hwTopo != D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
                    CL_ORIG(t_clIASetPrimitiveTopology, Hk_ClIASetPrimitiveTopology)(self, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    s->hwTopo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
                }
                if (!s->hwEmuIb || s->hwEmuIbRegion != e->idxRegion) {
                    D3D12_INDEX_BUFFER_VIEW ibv = {g_emu.scratchVA, e->idxRegion, DXGI_FORMAT_R32_UINT};
                    CL_ORIG(t_clIASetIndexBuffer, Hk_ClIASetIndexBuffer)(self, &ibv);
                    s->hwEmuIb = true;
                    s->hwEmuIbRegion = e->idxRegion;
                }
                if (s->emuGfxSrvRs != e->rs) {
                    ((decltype(&Hk_GSetSrv))OrigFor(t_clSetRoot[9], self))(self, e->emuSrv, g_emu.scratchVA);
                    s->emuGfxSrvRs = e->rs;
                }
                // ABI v7: a mesh shader run as the VS reads the dispatch size to split SV_VertexID into group
                // coordinates (chunk-local; v10 adds the offset).
                ((decltype(&Hk_GSetSrv))OrigFor(t_clSetRoot[9], self))(self, e->emuArgs, dimsVA);
                if (s->emuGfxOffRs != e->rs || s->emuGfxOff[0] != o[0] || s->emuGfxOff[1] != o[1] || s->emuGfxOff[2] != o[2]) {
                    ((decltype(&Hk_GSetCN))OrigFor(t_clSetRoot[5], self))(self, e->emuOff, kEmuOffDwords, o, 0);
                    s->emuGfxOffRs = e->rs;
                    s->emuGfxOff[0] = o[0]; s->emuGfxOff[1] = o[1]; s->emuGfxOff[2] = o[2];
                }
                UINT draw = n[0] * n[1] * n[2] * e->maxPrims * 3;
                CL_ORIG(t_clDrawIndexedInstanced, Hk_ClDrawIndexedInstanced)(self, draw, 1, 0, 0, 0);
                ProfMark(self, prof, 2);
            }
    FinishEmuDrawBatch(self, s);
}

// ExecuteIndirect(DISPATCH_MESH) without a count buffer: each command is
//   [scratch -> UAV]  cs via ExecuteIndirect({DISPATCH}) on the game's own argument record
//   [scratch -> read] ExecuteIndirect(DRAW_INDEXED) from the arguments the cs wrote; the game's record is the
//                     count buffer, so a command with x == 0 (no groups, nothing written) draws nothing.
// The group count is only known on the GPU, so unlike direct draws these are not split: groups beyond
// maxGroups are still dropped (their writes land in scratch's trash range).
static const UINT kNoOffset[kEmuOffDwords] = {};
static void EmulateIndirect(List* self, ClState* s, EmuPso* e, UINT argStride, UINT maxCount, ID3D12Resource* args,
                            UINT64 argsOff) {
    auto ei = ORIG(t_clExecuteIndirect, self, decltype(&Hk_ClExecuteIndirect));
    if (s->lastArgsRes != args) {
        s->lastArgsRes = args;
        s->lastArgsVA = args->GetGPUVirtualAddress();
    }
    D3D12_GPU_VIRTUAL_ADDRESS argsVA = s->lastArgsVA + argsOff;
    for (UINT k = 0; k < maxCount; k++) {
        g_emulatedIndirect.fetch_add(1, std::memory_order_relaxed);
        UINT64 off = argsOff + (UINT64)k * argStride;
        D3D12_GPU_VIRTUAL_ADDRESS recVA = argsVA + (UINT64)k * argStride;
        UINT64 prof = ProfBegin(self);
        ToStates(self, s, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (s->hwPso != e->cs) { SetPso(self, e->cs); s->hwPso = e->cs; }
        BindEmuCompute(self, s, e);
        if (!s->emuCmpUavBound) {
            ((decltype(&Hk_CSetUav))OrigFor(t_clSetRoot[10], self))(self, e->emuUav, g_emu.scratchVA);
            s->emuCmpUavBound = (s->retainedComputeRs != nullptr);
        }
        ((decltype(&Hk_CSetSrv))OrigFor(t_clSetRoot[8], self))(self, e->emuArgs, recVA);
        if (!s->emuCmpOffValid || s->emuCmpOff[0] != 0 || s->emuCmpOff[1] != 0 || s->emuCmpOff[2] != 0) {
            ((decltype(&Hk_CSetCN))OrigFor(t_clSetRoot[4], self))(self, e->emuOff, kEmuOffDwords, kNoOffset, 0);
            if (s->retainedComputeRs) {
                s->emuCmpOff[0] = s->emuCmpOff[1] = s->emuCmpOff[2] = 0;
                s->emuCmpOffValid = true;
            }
        }
        ei(self, g_emu.dispatchSig, 1, args, off, nullptr, 0);
        ProfMark(self, prof, 1);

        ToStates(self, s, kScratchRead);
        SampleDrawSize(self, e);
        if (s->hwPso != e->gfx) { SetPso(self, e->gfx); s->hwPso = e->gfx; }
        s->emuGfxDirty = true;
        if (s->hwTopo != D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
            CL_ORIG(t_clIASetPrimitiveTopology, Hk_ClIASetPrimitiveTopology)(self, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            s->hwTopo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        }
        if (!s->hwEmuIb || s->hwEmuIbRegion != e->idxRegion) {
            D3D12_INDEX_BUFFER_VIEW ibv = {g_emu.scratchVA, e->idxRegion, DXGI_FORMAT_R32_UINT};
            CL_ORIG(t_clIASetIndexBuffer, Hk_ClIASetIndexBuffer)(self, &ibv);
            s->hwEmuIb = true;
            s->hwEmuIbRegion = e->idxRegion;
        }
        if (s->emuGfxSrvRs != e->rs) {
            ((decltype(&Hk_GSetSrv))OrigFor(t_clSetRoot[9], self))(self, e->emuSrv, g_emu.scratchVA);
            s->emuGfxSrvRs = e->rs;
        }
        ((decltype(&Hk_GSetSrv))OrigFor(t_clSetRoot[9], self))(self, e->emuArgs, recVA);
        if (s->emuGfxOffRs != e->rs || s->emuGfxOff[0] != 0 || s->emuGfxOff[1] != 0 || s->emuGfxOff[2] != 0) {
            ((decltype(&Hk_GSetCN))OrigFor(t_clSetRoot[5], self))(self, e->emuOff, kEmuOffDwords, kNoOffset, 0);
            s->emuGfxOffRs = e->rs;
            s->emuGfxOff[0] = s->emuGfxOff[1] = s->emuGfxOff[2] = 0;
        }
        ei(self, g_emu.drawIndexedSig, 1, g_emu.scratch, kDrawArgs, args, off);
        ProfMark(self, prof, 2);
    }
    FinishEmuDrawBatch(self, s);
}

static void STDMETHODCALLTYPE Hk_ClExecuteIndirect(List* self, ID3D12CommandSignature* sig, UINT maxCount,
                                                   ID3D12Resource* args, UINT64 argsOff, ID3D12Resource* count,
                                                   UINT64 countOff) {
    UINT stride = 0;
    bool mesh = LookupMeshSig(sig, stride);
    ClState* s = Cl(self);
    if (!mesh) {
        if (s->skipping) return;
        if (s->retainedComputeRs) RestoreComputeState(self, s);
        if (s->emuGfxDirty) RestoreGfxAfterEmu(self, s);
        ORIG(t_clExecuteIndirect, self, decltype(&Hk_ClExecuteIndirect))(self, sig, maxCount, args, argsOff, count, countOff);
        return;
    }
    if (s->skipping) return;
    EmuPso* e = s->emu ? s->emu : (s->emu = LookupEmuFast(s->pso));
    if (count) LOG_N(10, "ExecuteIndirect(DispatchMesh) with a count buffer is not supported; skipped");
    if (stride && maxCount && maxCount <= 64 && !count && EmuReady(self, s, e)) {
        LOG_N(30, "ExecuteIndirect(DispatchMesh) emulated: ms=%s maxCount=%u", e->ms.c_str(), maxCount);
        EmulateIndirect(self, s, e, stride, maxCount, args, argsOff);
        if ((g_emulatedIndirect.load(std::memory_order_relaxed) & 0x1ffff) == 0)
            Log("emulated ExecuteIndirect: %llu, skipped: %llu",
                (unsigned long long)g_emulatedIndirect.load(std::memory_order_relaxed),
                (unsigned long long)g_skippedIndirect.load(std::memory_order_relaxed));
        return;
    }
    if ((g_skippedIndirect.fetch_add(1, std::memory_order_relaxed) & 0xfff) == 0)
        Log("ExecuteIndirect(DispatchMesh) skipped (%s), total %llu", !e ? "unknown pipeline" : !e->ready ? "null pipeline" : "other",
            (unsigned long long)g_skippedIndirect.load(std::memory_order_relaxed));
}

static void HookCommandList(void* obj) {
    ID3D12GraphicsCommandList6* l = nullptr;
    if (FAILED(((IUnknown*)obj)->QueryInterface(IID_PPV_ARGS(&l)))) return;
    HookSlot(t_clClose, l, kClClose, (void*)&Hk_ClClose);
    HookSlot(t_clReset, l, kClReset, (void*)&Hk_ClReset);
    HookSlot(t_clClearState, l, kClClearState, (void*)&Hk_ClClearState);
    HookSlot(t_clDrawInstanced, l, kClDrawInstanced, (void*)&Hk_ClDrawInstanced);
    HookSlot(t_clDrawIndexedInstanced, l, kClDrawIndexedInstanced, (void*)&Hk_ClDrawIndexedInstanced);
    HookSlot(t_clDispatch, l, kClDispatch, (void*)&Hk_ClDispatch);
    HookSlot(t_clSetPipelineState, l, kClSetPipelineState, (void*)&Hk_ClSetPipelineState);
    HookSlot(t_clExecuteBundle, l, kClExecuteBundle, (void*)&Hk_ClExecuteBundle);
    HookSlot(t_clSetDescriptorHeaps, l, kClSetDescriptorHeaps, (void*)&Hk_ClSetDescriptorHeaps);
    HookSlot(t_clSetComputeRootSignature, l, kClSetComputeRootSignature, (void*)&Hk_ClSetComputeRootSignature);
    HookSlot(t_clSetGraphicsRootSignature, l, kClSetGraphicsRootSignature, (void*)&Hk_ClSetGraphicsRootSignature);
    void* setters[12] = {(void*)&Hk_CSetTable, (void*)&Hk_GSetTable, (void*)&Hk_CSetC1, (void*)&Hk_GSetC1,
                         (void*)&Hk_CSetCN,    (void*)&Hk_GSetCN,    (void*)&Hk_CSetCbv, (void*)&Hk_GSetCbv,
                         (void*)&Hk_CSetSrv,   (void*)&Hk_GSetSrv,   (void*)&Hk_CSetUav, (void*)&Hk_GSetUav};
    for (int i = 0; i < 12; i++) HookSlot(t_clSetRoot[i], l, 31 + i, setters[i]);
    HookSlot(t_clIASetPrimitiveTopology, l, kClIASetPrimitiveTopology, (void*)&Hk_ClIASetPrimitiveTopology);
    HookSlot(t_clIASetIndexBuffer, l, kClIASetIndexBuffer, (void*)&Hk_ClIASetIndexBuffer);
    HookSlot(t_clExecuteIndirect, l, kClExecuteIndirect, (void*)&Hk_ClExecuteIndirect);
    HookSlot(t_clSetProtectedResourceSession, l, kClSetProtectedResourceSession, (void*)&Hk_ClSetProtectedResourceSession);
    HookSlot(t_clInitializeMetaCommand, l, kClInitializeMetaCommand, (void*)&Hk_ClInitializeMetaCommand);
    HookSlot(t_clExecuteMetaCommand, l, kClExecuteMetaCommand, (void*)&Hk_ClExecuteMetaCommand);
    HookSlot(t_clDispatchRays, l, kClDispatchRays, (void*)&Hk_ClDispatchRays);
    HookSlot(t_clRSSetShadingRate, l, kClRSSetShadingRate, (void*)&Hk_ClRSSetShadingRate);
    HookSlot(t_clRSSetShadingRateImage, l, kClRSSetShadingRateImage, (void*)&Hk_ClRSSetShadingRateImage);
    HookSlot(t_clDispatchMesh, l, kClDispatchMesh, (void*)&Hk_ClDispatchMesh);
    l->Release();
}

static HRESULT STDMETHODCALLTYPE Hk_CreateCommandList(ID3D12Device* self, UINT node, D3D12_COMMAND_LIST_TYPE type,
                                                      ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso,
                                                      REFIID riid, void** out) {
    bool skip = IsSkipTokenPso(pso);
    EmuPso* e = skip ? nullptr : LookupEmuFast(pso);
    ID3D12PipelineState* hw = (skip || e) ? nullptr : pso;
    HRESULT hr = ORIG(t_devCreateCommandList, self, decltype(&Hk_CreateCommandList))(
        self, node, type, alloc, hw, riid, out);
    if (SUCCEEDED(hr) && out && *out && type != D3D12_COMMAND_LIST_TYPE_COPY) {
        HookCommandList(*out);
        ClState* s = Cl(*out);
        s->type = type;
        s->reset(skip ? nullptr : pso, skip, e);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hk_CreateCommandList1(ID3D12Device4* self, UINT node, D3D12_COMMAND_LIST_TYPE type,
                                                       D3D12_COMMAND_LIST_FLAGS flags, REFIID riid, void** out) {
    HRESULT hr = ORIG(t_devCreateCommandList1, self, decltype(&Hk_CreateCommandList1))(self, node, type, flags, riid, out);
    if (SUCCEEDED(hr) && out && *out && type != D3D12_COMMAND_LIST_TYPE_COPY) {
        HookCommandList(*out);
        ClState* s = Cl(*out);
        s->type = type;
        s->reset(nullptr, false, nullptr);
    }
    return hr;
}

// Set once a feature level 12_2 or 12_1 device request had to be served at a lower level (e.g. 12_0 on Polaris/GCN).
static std::atomic<bool> g_spoof122{false};

// Report what the game needs to pick its mesh shader path: mesh shader tier 1 (emulated) and, on 12_1 or 12_0
// hardware, feature level 12_2 / 12_1. This replaces patching ff7rebirth_.exe.
static HRESULT STDMETHODCALLTYPE Hk_CheckFeatureSupport(ID3D12Device* self, D3D12_FEATURE f, void* data, UINT size) {
    HRESULT hr = ORIG(t_devCheckFeatureSupport, self, decltype(&Hk_CheckFeatureSupport))(self, f, data, size);
    if (f == D3D12_FEATURE_D3D12_OPTIONS7 && SUCCEEDED(hr) && size >= sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS7)) {
        auto o7 = (D3D12_FEATURE_DATA_D3D12_OPTIONS7*)data;
        if (o7->MeshShaderTier == D3D12_MESH_SHADER_TIER_NOT_SUPPORTED) {
            o7->MeshShaderTier = D3D12_MESH_SHADER_TIER_1;
            LOG_N(5, "CheckFeatureSupport(OPTIONS7): reporting MeshShaderTier 1 (emulated)");
        }
    }
    if (f == D3D12_FEATURE_FEATURE_LEVELS && g_spoof122 && size >= sizeof(D3D12_FEATURE_DATA_FEATURE_LEVELS)) {
        auto fl = (D3D12_FEATURE_DATA_FEATURE_LEVELS*)data;
        D3D_FEATURE_LEVEL best = SUCCEEDED(hr) ? fl->MaxSupportedFeatureLevel : (D3D_FEATURE_LEVEL)0;
        for (UINT i = 0; i < fl->NumFeatureLevels; i++) {
            if (fl->pFeatureLevelsRequested[i] == D3D_FEATURE_LEVEL_12_2 && best < D3D_FEATURE_LEVEL_12_2)
                best = D3D_FEATURE_LEVEL_12_2;
            else if (fl->pFeatureLevelsRequested[i] == D3D_FEATURE_LEVEL_12_1 && best < D3D_FEATURE_LEVEL_12_1)
                best = D3D_FEATURE_LEVEL_12_1;
        }
        if (best >= D3D_FEATURE_LEVEL_12_1) {
            fl->MaxSupportedFeatureLevel = best;
            LOG_N(5, "CheckFeatureSupport(FEATURE_LEVELS): reporting %x (was %08x)", best, hr);
            hr = S_OK;
        }
    }
    return hr;
}

static void HookDevice(void* obj) {
    ID3D12Device4* d = nullptr;
    if (FAILED(((IUnknown*)obj)->QueryInterface(IID_PPV_ARGS(&d)))) {
        Log("device does not implement ID3D12Device4; not hooking");
        return;
    }
    HookSlot(t_devCreateCommandList, d, kDevCreateCommandList, (void*)&Hk_CreateCommandList);
    HookSlot(t_devCreateCommandList1, d, kDevCreateCommandList1, (void*)&Hk_CreateCommandList1);
    HookSlot(t_devCheckFeatureSupport, d, kDevCheckFeatureSupport, (void*)&Hk_CheckFeatureSupport);
    HookSlot(t_devCreateRootSignature, d, kDevCreateRootSignature, (void*)&Hk_CreateRootSignature);
    HookSlot(t_devCreateCommandSignature, d, kDevCreateCommandSignature, (void*)&Hk_CreateCommandSignature);
    HookSlot(t_devCreatePipelineLibrary, d, kDevCreatePipelineLibrary, (void*)&Hk_CreatePipelineLibrary);
    HookSlot(t_devCreatePipelineState, d, kDevCreatePipelineState, (void*)&Hk_CreatePipelineState);
    HookSlot(t_devCreateGraphicsPipelineState, d, kDevCreateGraphicsPipelineState, (void*)&Hk_CreateGraphicsPipelineState);
    HookSlot(t_devCreateComputePipelineState, d, kDevCreateComputePipelineState, (void*)&Hk_CreateComputePipelineState);

    // What the GPU lacks that game shaders may need (the patch only fills in mesh shaders).
    static std::once_flag once;
    std::call_once(once, [d] {
        // Older runtimes reject shader models they do not know, so step down until one is accepted.
        D3D12_FEATURE_DATA_SHADER_MODEL sm = {D3D_SHADER_MODEL_6_8};
        while (sm.HighestShaderModel && FAILED(d->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))))
            sm.HighestShaderModel = sm.HighestShaderModel > D3D_SHADER_MODEL_6_0   ? (D3D_SHADER_MODEL)(sm.HighestShaderModel - 1)
                                    : sm.HighestShaderModel == D3D_SHADER_MODEL_6_0 ? D3D_SHADER_MODEL_5_1
                                                                                     : (D3D_SHADER_MODEL)0;
        if (sm.HighestShaderModel < D3D_SHADER_MODEL_6_6)
            Log("WARNING: shader model %x < 6.6; the game and the patch need 6.6 (Windows 10 too old, or the game's "
                "D3D12 Agility SDK did not load)", sm.HighestShaderModel);
        D3D12_FEATURE_DATA_D3D12_OPTIONS o0 = {};
        d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o0, sizeof(o0));
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {};
        d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1));
        g_waveMin = o1.WaveLaneCountMin;
        D3D12_FEATURE_DATA_D3D12_OPTIONS4 o4 = {};
        d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &o4, sizeof(o4));
        g_native16 = o4.Native16BitShaderOpsSupported ? 1 : 0;
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5 = {};
        d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5));
        D3D12_FEATURE_DATA_D3D12_OPTIONS6 o6 = {};
        d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &o6, sizeof(o6));
        g_vrsTier = (int)o6.VariableShadingRateTier;
        Log("GPU: shader model %x, native 16-bit ops %d, raytracing tier %x, VRS tier %d, binding tier %d, CR tier %d, ROV %d, wave %u-%u",
            sm.HighestShaderModel, o4.Native16BitShaderOpsSupported, o5.RaytracingTier, o6.VariableShadingRateTier,
            o0.ResourceBindingTier, o0.ConservativeRasterizationTier, o0.ROVsSupported, o1.WaveLaneCountMin,
            o1.WaveLaneCountMax);
        LoadShaderCaches();
    });
    d->Release();
}

extern "C" HRESULT WINAPI Proxy_D3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** out) {
    HRESULT hr = g_realCreateDevice(adapter, fl, riid, out);
    if (FAILED(hr) && (fl == D3D_FEATURE_LEVEL_12_2 || fl == D3D_FEATURE_LEVEL_12_1)) {
        // DX12 Ultimate / 12_1 requested on 12_1 or 12_0 hardware (e.g. AMD Polaris / GCN RX 580):
        // step down 12_2 -> 12_1 -> 12_0 and spoof capability queries.
        HRESULT hrRetry = E_FAIL;
        if (fl == D3D_FEATURE_LEVEL_12_2) {
            hrRetry = g_realCreateDevice(adapter, D3D_FEATURE_LEVEL_12_1, riid, out);
            LOG_N(20, "D3D12CreateDevice(12_2) failed %08x, retried at 12_1 -> %08x", hr, hrRetry);
            if (hr == E_INVALIDARG)
                LOG_N(1, "WARNING: the D3D12 runtime does not know feature level 12_2. Windows is older than 10 version 2004 "
                         "or the game's D3D12 Agility SDK did not load; update Windows");
        }
        if (FAILED(hrRetry)) {
            hrRetry = g_realCreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, riid, out);
            LOG_N(20, "D3D12CreateDevice(%x) failed %08x, retried at 12_0 -> %08x", fl, hr, hrRetry);
        }
        if (SUCCEEDED(hrRetry)) {
            g_spoof122 = true;
            hr = hrRetry;
        }
    }
    LOG_N(20, "D3D12CreateDevice(fl=%x, out=%p) -> %08x", fl, out, hr);
    if (SUCCEEDED(hr) && out && *out) {
        HookDevice(*out);
        static std::once_flag once;
        std::call_once(once, RequestConvert);  // convert anything dumped by earlier sessions
    }
    return hr;
}

// ---------------------------------------------------------------------------------------------
// DllMain
// ---------------------------------------------------------------------------------------------

static void Init(HMODULE self) {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(self, path, MAX_PATH);
    std::wstring dir(path);
    dir = dir.substr(0, dir.find_last_of(L"\\/") + 1) + L"meshemu\\";
    g_dir = dir;
    CreateDirectoryW(dir.c_str(), nullptr);
    CreateDirectoryW((dir + L"dump").c_str(), nullptr);
    CreateDirectoryW((dir + L"cache").c_str(), nullptr);
    g_log = _wfsopen((dir + L"meshemu.log").c_str(), L"w", _SH_DENYWR);

    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    g_real = LoadLibraryW((std::wstring(sys) + L"\\d3d12.dll").c_str());
    if (!g_real) {
        Log("failed to load system d3d12.dll (%lu)", GetLastError());
        return;
    }
    for (int i = 0; i < 18; i++) p_tbl[i] = (void*)GetProcAddress(g_real, kExports[i]);
    g_realCreateDevice = (PFN_D3D12_CREATE_DEVICE)GetProcAddress(g_real, "D3D12CreateDevice");
    g_realCreateRsDeserializer = (PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER)p_tbl[7];
    g_realSerializeRs = (PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE)p_tbl[16];
    Log("meshemu loaded, real d3d12 at %p", g_real);
}

BOOL WINAPI DllMain(HMODULE mod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(mod);
        Init(mod);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_log) fflush(g_log);
    }
    return TRUE;
}
