// wavefix: inspects and safely rewrites DXIL declared wave size (e.g. [WaveSize(32)] -> [WaveSize(64)])
// for GPUs with fixed 64-lane wavefronts (such as AMD Polaris / GCN, e.g. Radeon RX 580).
//
//   wavefix scan <in.dxil>
//   wavefix fix  <in.dxil> <out.dxil> [target_wave]
//
// Uses dxcompiler.dll found next to wavefix.exe (IDxcUtils, IDxcCompiler3, IDxcAssembler, IDxcValidator).
// No separate dxil.dll is required when using DXC 1.8.2502's dxcompiler.dll.
// When [target_wave] is supplied (e.g. 64 from the proxy), D3D12CreateDevice is skipped entirely so no
// secondary D3D12 device is created while the game is running.
//
// Safety rule: refuses to rewrite any shader whose disassembled DXIL IR references wave-, quad-, or
// derivative-dependent intrinsics, because widening the wave size on such shaders would alter results.
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <atlbase.h>
#include <d3d12.h>
#include <dxcapi.h>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static const char* const kWaveSensitiveTokens[] = {
    "waveGetLaneIndex",
    "waveGetLaneCount",
    "waveActiveAllTrue",
    "waveActiveAnyTrue",
    "waveActiveBallot",
    "waveActiveCountBits",
    "waveActiveMax",
    "waveActiveMin",
    "waveActiveProduct",
    "waveActiveSum",
    "waveAll",
    "waveAny",
    "waveReadLaneAt",
    "waveReadLaneFirst",
    "wavePrefix",
    "waveIsFirstLane",
    "waveMatch",
    "waveMultiPrefix",
    "WaveReadLane",
    "WaveGetLane",
    "QuadReadLaneAt",
    "QuadReadAcrossX",
    "QuadReadAcrossY",
    "QuadReadAcrossDiagonal",
    "quadReadLane",
    "quadAny",
    "quadAll",
    "quadReadAcross",
    "Derivatives",
    "derivFine",
    "derivCoarse",
    "ddx",
    "ddy",
    "fwidth",
};

struct WaveInfo {
    bool hasWave = false;
    int declaredWave = 0;
    std::string node;
    const char* sensitive = nullptr;
};

static std::wstring ExeDir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L"\\/") + 1);
}

static void PrintErrors(IDxcOperationResult* r) {
    CComPtr<IDxcBlobEncoding> err;
    if (SUCCEEDED(r->GetErrorBuffer(&err)) && err && err->GetBufferSize() > 1)
        fprintf(stderr, "%.*s\n", (int)err->GetBufferSize(), (const char*)err->GetBufferPointer());
}

static bool ReadAll(const char* path, std::vector<uint8_t>& out) {
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") != 0 || !f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize(sz > 0 ? (size_t)sz : 0);
    bool ok = (sz <= 0) || (fread(out.data(), 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);
    return ok;
}

static WaveInfo Inspect(const std::vector<char>& irBytes) {
    WaveInfo info;
    std::string ir(irBytes.begin(), irBytes.end());

    // DXIL entry-point property tag 11 (kDxilWaveSizeTag = 11) points to a metadata node `!<N> = !{i32 <W>}`.
    size_t pos = 0;
    while (true) {
        size_t hit = ir.find("i32 11, !", pos);
        if (hit == std::string::npos) break;
        size_t start = hit + 9;
        size_t p = start;
        while (p < ir.size() && std::isdigit((unsigned char)ir[p])) ++p;
        if (p > start) {
            info.node = ir.substr(start, p - start);
            break;
        }
        pos = p;
    }

    if (info.node.empty()) return info;

    std::string prefix = "!" + info.node + " = !{i32 ";
    size_t dpos = ir.find(prefix);
    if (dpos == std::string::npos) return info;

    size_t start = dpos + prefix.size();
    size_t p = start;
    while (p < ir.size() && std::isdigit((unsigned char)ir[p])) ++p;
    if (p == start) return info;

    info.hasWave = true;
    info.declaredWave = std::atoi(ir.substr(start, p - start).c_str());

    for (const char* tok : kWaveSensitiveTokens) {
        if (ir.find(tok) != std::string::npos) {
            info.sensitive = tok;
            break;
        }
    }
    return info;
}

int main(int argc, char** argv) {
    bool isScan = (argc == 3 && std::strcmp(argv[1], "scan") == 0);
    bool isFix = ((argc == 4 || argc == 5) && std::strcmp(argv[1], "fix") == 0);
    if (!isScan && !isFix) {
        fprintf(stderr, "usage: wavefix scan <in.dxil>\n       wavefix fix  <in.dxil> <out.dxil> [target_wave]\n");
        return 2;
    }
    UINT cliWave = 0;
    if (argc == 5) {
        int w = std::atoi(argv[4]);
        if (w < 32 || (w & (w - 1)) != 0) {
            fprintf(stderr, "invalid target_wave: %s\n", argv[4]);
            return 2;
        }
        cliWave = (UINT)w;
    }
    std::string mode(argv[1]);

    HMODULE compMod = LoadLibraryW((ExeDir() + L"dxcompiler.dll").c_str());
    if (!compMod) {
        fprintf(stderr, "dxcompiler.dll not found next to wavefix.exe\n");
        return 1;
    }
    auto createFn = (DxcCreateInstanceProc)GetProcAddress(compMod, "DxcCreateInstance");
    if (!createFn) {
        fprintf(stderr, "no DxcCreateInstance\n");
        return 1;
    }

    CComPtr<IDxcUtils> utils;
    CComPtr<IDxcCompiler3> comp;
    CComPtr<IDxcAssembler> as;
    CComPtr<IDxcValidator> val;
    if (FAILED(createFn(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) ||
        FAILED(createFn(CLSID_DxcCompiler, IID_PPV_ARGS(&comp))) ||
        FAILED(createFn(CLSID_DxcAssembler, IID_PPV_ARGS(&as))) ||
        FAILED(createFn(CLSID_DxcValidator, IID_PPV_ARGS(&val)))) {
        fprintf(stderr, "DxcCreateInstance failed\n");
        return 1;
    }

    std::vector<uint8_t> bytes;
    if (!ReadAll(argv[2], bytes) || bytes.empty()) {
        fprintf(stderr, "cannot read %s\n", argv[2]);
        return 1;
    }

    DxcBuffer buf = {bytes.data(), bytes.size(), 0};
    CComPtr<IDxcResult> disRes;
    if (FAILED(comp->Disassemble(&buf, IID_PPV_ARGS(&disRes))) || !disRes) {
        fprintf(stderr, "disassembly failed\n");
        return 1;
    }
    HRESULT st = E_FAIL;
    disRes->GetStatus(&st);
    if (FAILED(st)) {
        fprintf(stderr, "disassembly failed\n");
        PrintErrors(disRes);
        return 1;
    }

    CComPtr<IDxcBlobUtf8> disBlob;
    disRes->GetOutput(DXC_OUT_DISASSEMBLY, IID_PPV_ARGS(&disBlob), nullptr);
    if (!disBlob || disBlob->GetBufferSize() == 0) {
        fprintf(stderr, "disassembly produced nothing\n");
        return 1;
    }

    const char* ptr = disBlob->GetStringPointer();
    std::vector<char> irBytes(ptr, ptr + disBlob->GetBufferSize());
    WaveInfo info = Inspect(irBytes);

    if (!info.hasWave) {
        printf("no wave-size declaration: nothing to repair\n");
        return 0;
    }

    printf("declared wave size %d", info.declaredWave);
    if (info.sensitive) printf(", but uses %s", info.sensitive);
    printf("\n");

    if (mode == "scan") {
        printf("%s\n", info.sensitive ? "NOT SAFE to rewrite: the shader is wave-sensitive"
                                      : "safe to rewrite: no wave/quad/derivative intrinsic");
        return 0;
    }

    if (info.sensitive) {
        fprintf(stderr, "refusing: %s depends on the wave width, so rewriting it would change results\n",
                info.sensitive);
        return 3;
    }

    // Use caller-provided wave size if given; otherwise query the active GPU's minimum supported wave lane count.
    UINT targetWave = cliWave ? cliWave : 64;
    if (!cliWave) {
        CComPtr<ID3D12Device> dev;
        if (SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_1, IID_PPV_ARGS(&dev))) && dev) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {};
            if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1))) &&
                o1.WaveLaneCountMin >= 32) {
                targetWave = o1.WaveLaneCountMin;
            }
        }
    }

    if ((int)targetWave == info.declaredWave) {
        printf("already %u: nothing to repair\n", targetWave);
        return 0;
    }

    std::string ir(irBytes.begin(), irBytes.end());
    std::string oldDecl = "!" + info.node + " = !{i32 " + std::to_string(info.declaredWave) + "}";
    std::string newDecl = "!" + info.node + " = !{i32 " + std::to_string(targetWave) + "}";
    size_t pos = ir.find(oldDecl);
    if (pos == std::string::npos) {
        fprintf(stderr, "could not locate %s\n", oldDecl.c_str());
        return 1;
    }
    ir.replace(pos, oldDecl.size(), newDecl);
    printf("%s -> %s\n", oldDecl.c_str(), newDecl.c_str());

    CComPtr<IDxcBlobEncoding> src;
    if (FAILED(utils->CreateBlob(ir.data(), (UINT32)ir.size(), CP_UTF8, &src))) {
        fprintf(stderr, "CreateBlob failed\n");
        return 1;
    }

    CComPtr<IDxcOperationResult> ar;
    if (FAILED(as->AssembleToContainer(src, &ar)) || FAILED(ar->GetStatus(&st)) || FAILED(st)) {
        fprintf(stderr, "assembly failed\n");
        if (ar) PrintErrors(ar);
        return 1;
    }

    CComPtr<IDxcBlob> container;
    ar->GetResult(&container);

    CComPtr<IDxcOperationResult> vr;
    if (FAILED(val->Validate(container, DxcValidatorFlags_InPlaceEdit, &vr)) || FAILED(vr->GetStatus(&st)) ||
        FAILED(st)) {
        fprintf(stderr, "validation failed\n");
        if (vr) PrintErrors(vr);
        return 1;
    }

    std::string tmpPath = std::string(argv[3]) + ".tmp";
    FILE* out = nullptr;
    if (fopen_s(&out, tmpPath.c_str(), "wb") != 0 || !out) {
        fprintf(stderr, "cannot write %s\n", tmpPath.c_str());
        return 1;
    }
    size_t written = fwrite(container->GetBufferPointer(), 1, container->GetBufferSize(), out);
    fclose(out);
    if (written != container->GetBufferSize() || !MoveFileExA(tmpPath.c_str(), argv[3], MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileA(tmpPath.c_str());
        fprintf(stderr, "cannot finalize %s\n", argv[3]);
        return 1;
    }
    printf("ok %zu bytes -> %s\n", (size_t)container->GetBufferSize(), argv[3]);
    return 0;
}
