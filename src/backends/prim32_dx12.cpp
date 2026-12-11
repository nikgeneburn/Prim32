// ============================================================================
// Prim32 D3D12 backend implementation.
//
// GPU pipeline: no vertex/index buffers. One DrawInstanced of four strip
// vertices per primitive; the vertex shader pulls 32-byte primitives from a
// StructuredBuffer (root SRV pointing directly at the mapped ring — the
// GPU reads exactly the bytes the CPU wrote, no copy in between), expands them
// to quads, clips them against a clip table, and the pixel shader evaluates
// analytic SDFs for AA rounded rects / circles / lines / borders / shadows.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#ifdef DrawText
#undef DrawText
#endif
#include <d3d12.h>
#include <dxgi1_6.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <emmintrin.h>
#include <prim32/prim32.h>
#include "prim32_internal.h"
#include <prim32/prim32_dx12.h>
#include <prim32/p32prof.h>

namespace prim32_dx12 {

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

static const uint32_t CLIP_BYTES = 64 * 1024;          // 4096 clip rects
static const uint32_t MAX_FRAMES = 4;
// Smallest prim buffer per ring slot (128 KB). Smaller buys nothing: the 64 KB
// clip table in front of it already dominates.
static const uint32_t MIN_FRAME_PRIMS = 4096;
static const uint32_t MAX_CHUNKS = 24;                 // growth at least doubles: 2^12 << 24 > any maxPrims
static const uint32_t MAX_TEXTURES = 256;
static const uint32_t NO_SLOT = UINT32_MAX;
// 512-byte prefix: the block doubles as a standalone StructuredBuffer (its
// prim array starts at this offset), and every CopyBufferRegion offset in the
// backend is then 512-aligned regardless of how strictly the runtime checks it.
static const uint32_t CACHE_CLIP_BYTES = 512;
static const uint32_t COMPOSITE_STRIDE = 512;   // one 32-byte prim per layer, copy-aligned
static const uint32_t MAX_GPU_ZONES = 40;              // per frame
static const uint32_t TS_PER_FRAME  = MAX_GPU_ZONES * 2;

// ------------------------------------------------------------------- shaders
// Compiled at build time (scripts/build_shaders.ps1) from prim32_shaders.hlsl:
// D3DCompile at startup cost more than the rest of Init put together.
#include <backends/prim32_shaders_gen.h>

// --------------------------------------------------------------------- state
// Allocate the retirement record with the resource, never on its destruction.
// A full retire list must not force an early Release of an unsubmitted command.
struct Owned {
    ID3D12Resource* res;
    Owned* next;
    uint64_t fence;
    uint32_t slot;   // shader-visible descriptors retire with their resource
};

struct CacheBlock {
    Owned* block;
    Owned* raster;
    prim32::CachedLayer* layer;
    D3D12_GPU_VIRTUAL_ADDRESS va;
    uint64_t rasterBytes;
    uint32_t cap, version, w, h;
    bool baked;
};
struct FrameCtx {
    ID3D12Resource* buf;       // [clips 64KB][prims]
    uint8_t*        mapped;
    uint64_t        fenceValue;
    uint32_t        primCap, shrinkCap;
    uint64_t        shrinkSinceMs;
    bool            gpuUpload;
    Owned*          staging;
    uint8_t*        stageMap;
    uint64_t        stageCap, stageUsed, stageLastMs, frameIndex;
};

static struct {
    ID3D12Device*            device;
    ID3D12CommandQueue*      queue;
    ID3D12RootSignature*     rootSig;
    ID3D12PipelineState*     pso;
    ID3D12DescriptorHeap*    srvHeap;
    ID3D12DescriptorHeap*    rtvHeap;
    ID3D12Resource*          composites;  // one immutable-between-bakes Prim per layer ID
    D3D12_GPU_VIRTUAL_ADDRESS compositeVA;
    DXGI_FORMAT              rtvFormat;
    uint32_t                 rtvStride;
    bool                     rasterFormatOK, gpuUploadSupported, frameOpen;
    bool                     autoMarkers, markers;
    BackendInfo              info;
    ID3D12Fence*             fence;
    HANDLE                   fenceEvent;
    uint64_t                 fenceCounter;
    FrameCtx                 frames[MAX_FRAMES];
    uint32_t                 numFrames, frameIdx;
    uint32_t                 maxPrims, maxTextures, texCount;
    uint32_t                 srvStride;
    // gpu timing
    ID3D12QueryHeap*         queryHeap;
    ID3D12Resource*          queryReadback;
    uint64_t*                queryMapped;
    uint64_t                 tsFreq;
    GpuStats                 stats;
    uint64_t                 pendingBytes;
    uint32_t                 pendingDrawCalls;
    // Mid-frame growth. Every ring buffer is laid out by global prim index, so
    // a frame that outgrows its buffer leaves what it wrote in place and
    // continues in a larger one: superseded buffer k holds prims up to
    // chunks[k].end, the slot's current buffer holds the rest. Nothing is
    // copied (the memory is write-only) and the larger buffer is simply the
    // slot's buffer from the next frame on.
    struct Chunk { D3D12_GPU_VIRTUAL_ADDRESS va; uint32_t end; };
    Chunk                    chunks[MAX_CHUNKS];
    uint32_t                 chunkCount;
    D3D12_GPU_VIRTUAL_ADDRESS clipVA;      // the frame's clip table stays in the buffer it started in
    uint8_t*                 clipMapped;
    uint32_t                 lastPrims;    // previous frame's demand sizes the next one
    prim32::Context*           ctx;
    // gpu zones
    struct ZoneRec {
        const char* name; int depth; uint32_t q0, q1;
        uint32_t sq;      // pipeline-statistics query index, 0xFFFFFFFF = none
        uint32_t prims;   // primitives actually drawn in the range (draws for inline prims)
    };
    ZoneRec                  zones[MAX_FRAMES][MAX_GPU_ZONES];
    uint32_t                 zoneCount[MAX_FRAMES];
    uint32_t                 uiZone[MAX_FRAMES];
    uint32_t                 tsUsed;
    int                      zoneStack[8]; int zoneSp;
    bool                     zonesWanted;      // requested by the app
    bool                     zonesActive;      // latched for the frame in flight
    bool                     detailWanted, detailActive;
    int                      skippedZones;
    // pixel statistics (created on first use: apps that never ask pay nothing)
    ID3D12QueryHeap*         statHeap;
    ID3D12Resource*          statReadback;
    D3D12_QUERY_DATA_PIPELINE_STATISTICS* statMapped;
    uint32_t                 statUsed;
    bool                     statsWanted, statsActive;
    // The queries slow the pass they count (a 24-window UI: 0.065 -> 0.205 ms
    // GPU), so they run on a sampled frame a few times a second. Such a frame
    // reports the last clean timing, and clean frames the last pixel counts.
    struct PixelFrame { bool enabled, sampled; };
    PixelFrame               statFrame[MAX_FRAMES];
    uint64_t                 lastStatMs;
    struct ZoneCarry { const char* name; float ms; uint64_t pixels; uint32_t prims; };
    ZoneCarry                carry[MAX_GPU_ZONES];
    IDXGIAdapter3*           adapter3;
    uint64_t                 lastVramMs;
    // texture slots (font atlases + images); owned resources released here
    struct TexRes { Owned* owner; uint64_t bytes; };
    // queued glyph-atlas region updates (flushed at the start of Render)
    struct TexUpd { uint32_t slot; int x, y, w, h; size_t pixels; };
    TexUpd*                  texUpd;
    uint32_t                 texUpdCount, texUpdCap;
    uint8_t*                 updatePixels;
    size_t                   updateUsed, updateCap;
    TexRes                   texRes[MAX_TEXTURES];
    uint16_t                 freeSlots[MAX_TEXTURES];
    uint32_t                 freeCount;
    uint64_t                 texBytes;
    // Textures created since the last Render. Their pixels wait in mapped
    // upload chunks and are copied on the app's command list with everything
    // else: no private command list, no fence wait per texture.
    struct PendingTex { ID3D12Resource* tex; ID3D12Resource* src; uint64_t base; uint32_t slot; };
    PendingTex*              pendTex;
    uint32_t                 pendTexCount, pendTexCap;
    Owned**                  upChunks;
    uint32_t                 upChunkCount, upChunkCap;
    uint8_t*                 upMap;
    uint64_t                 upCap, upUsed;
    bool                     imageMips;
    // cached-layer VRAM blocks (indexed by CachedLayer::id)
    CacheBlock               cache[256];
    Owned*                   dead;
    Owned*                   pendingDead;   // tagged with the actual signal at NotifyExecuted
    uint64_t                 cacheBytes;
} S;

// ------------------------------------------------------------------- helpers
struct GpuEvent {
    ID3D12GraphicsCommandList* list;
    GpuEvent(ID3D12GraphicsCommandList* cmd, const char* name) : list(S.markers ? cmd : nullptr) {
        if (list) list->BeginEvent(1, name, (UINT)strlen(name) + 1);
    }
    ~GpuEvent() { if (list) list->EndEvent(); }
};

static void NameResource(ID3D12Object* obj, const wchar_t* prefix, const char* label) {
    wchar_t name[160];
    int n = swprintf_s(name, L"Prim32 %ls ", prefix);
    size_t bytes = label ? strlen(label) : 0;
    if (bytes > _countof(name) - 1 - n) bytes = _countof(name) - 1 - n;
    int chars = bytes ? MultiByteToWideChar(CP_UTF8, 0, label, (int)bytes, name + n, (int)bytes) : 0;
    name[n + chars] = 0;
    obj->SetName(name);
}

static void NameSlot(ID3D12Object* obj, const wchar_t* kind, uint32_t slot) {
    wchar_t name[80];
    swprintf_s(name, L"Prim32 %ls slot %u", kind, slot);
    obj->SetName(name);
}

static Owned* Own(ID3D12Resource* res, uint32_t slot = NO_SLOT) {
    if (!res) return nullptr;
    Owned* p = (Owned*)malloc(sizeof(Owned));
    if (!p) { res->Release(); return nullptr; }
    *p = { res, nullptr, 0, slot };
    return p;
}

static void Retire(Owned*& p) {
    if (!p) return;
    Owned*& list = S.frameOpen ? S.pendingDead : S.dead;
    p->fence = S.fenceCounter;
    p->next = list; list = p; p = nullptr;
}

static void Transition(ID3D12GraphicsCommandList* cmd, ID3D12Resource* res,
                       D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    cmd->ResourceBarrier(1, &b);
}

static ID3D12Resource* CreateBuffer(uint64_t size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = heap;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* res = nullptr;
    S.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                      IID_PPV_ARGS(&res));
    return res;
}

// Pipeline-statistics queries are one Begin/End pair per range plus a resolve
// and readback every frame: only worth it while the profiler is looking, so the
// heap and its readback appear the first time stats are requested.
static bool EnsurePixelStats() {
    if (S.statMapped) return true;
    if (!S.device) return false;
    const uint32_t slotQueries = MAX_GPU_ZONES;   // range zones per frame
    if (!S.statHeap) {
        D3D12_QUERY_HEAP_DESC qh = {};
        qh.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
        qh.Count = S.numFrames * slotQueries;
        if (FAILED(S.device->CreateQueryHeap(&qh, IID_PPV_ARGS(&S.statHeap)))) return false;
        S.statHeap->SetName(L"Prim32 pixel statistics");
    }
    const uint64_t bytes = (uint64_t)S.numFrames * slotQueries * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
    if (!S.statReadback) {
        S.statReadback = CreateBuffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!S.statReadback) return false;
        S.statReadback->SetName(L"Prim32 pixel-stat readback");
    }
    D3D12_RANGE all = { 0, (SIZE_T)bytes };   // the CPU only ever reads
    if (FAILED(S.statReadback->Map(0, &all, (void**)&S.statMapped))) return false;
    p32prof::TrackMem("gpu: pixel-stat readback", bytes);
    return true;
}

static ID3D12Resource* MappedUpload(uint64_t bytes, D3D12_HEAP_TYPE heap, uint8_t** map) {
    // Both abstract heap types use UNKNOWN page/pool properties. GENERIC_READ
    // includes the vertex SRV and copy-source usages; the CPU never reads them.
    ID3D12Resource* res = CreateBuffer(bytes, heap, D3D12_RESOURCE_STATE_GENERIC_READ);
    D3D12_RANGE empty = { 0, 0 };
    if (res && FAILED(res->Map(0, &empty, (void**)map))) SafeRelease(res);
    return res;
}

struct UploadSlice { ID3D12Resource* res; uint8_t* ptr; uint64_t offset; };
static UploadSlice Stage(FrameCtx& f, uint64_t bytes, uint32_t align) {
    uint64_t offset = (f.stageUsed + align - 1) & ~(uint64_t)(align - 1);
    if (offset + bytes > f.stageCap) {
        uint64_t cap = 64 * 1024;
        // Earlier slices remain in the retired page, so a large request need
        // not round up a second time just because a few glyphs preceded it.
        const uint64_t need = bytes > f.stageCap ? bytes : offset + bytes;
        while (cap < need) cap <<= 1;
        uint8_t* map = nullptr;
        Owned* p = Own(MappedUpload(cap, D3D12_HEAP_TYPE_UPLOAD, &map));
        if (!p) return {};
        NameSlot(p->res, L"staging", S.frameIdx);
        Retire(f.staging);    // earlier copies on this very list still reference it
        S.info.stagingBytes += cap - f.stageCap;
        p32prof::TrackMem("gpu: staging (upload)", S.info.stagingBytes);
        f.staging = p; f.stageMap = map; f.stageCap = cap; offset = 0;
    }
    f.stageUsed = offset + bytes;
    f.stageLastMs = GetTickCount64();
    return { f.staging->res, f.stageMap + offset, offset };
}

static uint32_t ChooseFrameCapacity(uint64_t requiredPrims) {
    if (requiredPrims > S.maxPrims) return 0;
    const uint32_t floor = S.maxPrims < MIN_FRAME_PRIMS ? S.maxPrims : MIN_FRAME_PRIMS;
    uint64_t cap = 1;
    while (cap < requiredPrims || cap < floor) cap <<= 1;
    return cap > S.maxPrims ? S.maxPrims : (uint32_t)cap;
}

static bool ResizeFrameBuffer(FrameCtx& frame, uint32_t primCap) {
    const uint64_t bytes = CLIP_BYTES + (uint64_t)primCap * sizeof(prim32::Prim);
    uint8_t* mapped = nullptr;
    ID3D12Resource* replacement = nullptr;
    if (S.gpuUploadSupported && S.adapter3) {
        DXGI_QUERY_VIDEO_MEMORY_INFO local = {};
        if (SUCCEEDED(S.adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local))
            && local.Budget >= local.CurrentUsage && local.Budget - local.CurrentUsage >= bytes * 2)
            replacement = MappedUpload(bytes, D3D12_HEAP_TYPE_GPU_UPLOAD, &mapped);
    }
    const bool gpuUpload = replacement != nullptr;
    if (!replacement) replacement = MappedUpload(bytes, D3D12_HEAP_TYPE_UPLOAD, &mapped);
    if (!replacement) return false;
    NameSlot(replacement, gpuUpload ? L"GPU-upload ring" : L"upload ring", (uint32_t)(&frame - S.frames));
    // The caller has completed this slot's fence; no contents need copying.
    SafeRelease(frame.buf);
    frame.buf = replacement;
    frame.mapped = mapped;
    frame.gpuUpload = gpuUpload;
    frame.primCap = primCap;
    frame.shrinkCap = 0;
    frame.shrinkSinceMs = 0;
    uint64_t rings[2] = {};
    for (uint32_t i = 0; i < S.numFrames; i++)
        if (S.frames[i].buf)
            rings[S.frames[i].gpuUpload] += CLIP_BYTES + (uint64_t)S.frames[i].primCap * sizeof(prim32::Prim);
    p32prof::TrackMem("gpu: upload ring (system RAM)", rings[0]);
    p32prof::TrackMem("gpu: upload ring (GPU upload)", rings[1]);
    return true;
}

static bool CreatePipeline(DXGI_FORMAT rtvFormat) {
    // 8 regular constants + a prim/clip for allocation-failure draws, 2 root SRVs, texture table + sampler
    D3D12_DESCRIPTOR_RANGE range = {};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = S.maxTextures;
    range.BaseShaderRegister = 0; range.RegisterSpace = 1;
    range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER params[4] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0; params[0].Constants.Num32BitValues = 20;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor.ShaderRegister = 0;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[2].Descriptor.ShaderRegister = 1;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[3].DescriptorTable.NumDescriptorRanges = 1;
    params[3].DescriptorTable.pDescriptorRanges = &range;
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC samp = {};
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.MaxLOD = S.imageMips ? D3D12_FLOAT32_MAX : 0.0f;   // other textures have one level either way
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rs = {};
    rs.NumParameters = 4; rs.pParameters = params;
    rs.NumStaticSamplers = 1; rs.pStaticSamplers = &samp;
    rs.Flags = (D3D12_ROOT_SIGNATURE_FLAGS)(
               D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
               D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
               D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS);

    ID3DBlob* sig = nullptr, *err = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
        if (err) { OutputDebugStringA((char*)err->GetBufferPointer()); err->Release(); }
        return false;
    }
    HRESULT hr = S.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                               IID_PPV_ARGS(&S.rootSig));
    sig->Release();
    if (FAILED(hr)) return false;
    S.rootSig->SetName(L"Prim32 root signature");


    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = S.rootSig;
    pd.VS = { kPrim32VS, sizeof(kPrim32VS) };
    pd.PS = { kPrim32PS, sizeof(kPrim32PS) };
    pd.BlendState.RenderTarget[0].BlendEnable = TRUE;
    pd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    pd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = rtvFormat;
    pd.SampleDesc.Count = 1;
    hr = S.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&S.pso));
    if (SUCCEEDED(hr)) S.pso->SetName(L"Prim32 UI pipeline");
    return SUCCEEDED(hr);
}

// ------------------------------------------------- texture creation (shared)
// The built-in atlas, runtime font atlases and images. Creation returns at
// once; the pixel copy is recorded at the start of the next Render.
static void WriteSrv(uint32_t slot, ID3D12Resource* tex, DXGI_FORMAT format, uint32_t mips = 1) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = S.srvHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += (size_t)slot * S.srvStride;
    D3D12_SHADER_RESOURCE_VIEW_DESC nd = {};
    nd.Format = format;
    nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nd.Texture2D.MipLevels = mips;
    S.device->CreateShaderResourceView(tex, &nd, h);
}

static void FreeSlot(uint32_t slot) {
    if (slot >= MAX_TEXTURES || S.freeCount >= MAX_TEXTURES) return;
    WriteSrv(slot, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);
    S.freeSlots[S.freeCount++] = (uint16_t)slot;
}

static void ReleaseNow(Owned* p) {
    if (!p) return;
    if (p->slot != NO_SLOT) FreeSlot(p->slot);
    p->res->Release();
    free(p);
}

static void CollectDead(Owned*& list, uint64_t done) {
    for (Owned** link = &list; *link;) {
        Owned* p = *link;
        if (p->fence <= done) { *link = p->next; ReleaseNow(p); }
        else link = &p->next;
    }
}

static uint32_t AllocTexSlot() {
    if (S.freeCount) return S.freeSlots[--S.freeCount];
    if (S.texCount < S.maxTextures) return S.texCount++;
    return 0xFFFFFFFFu;
}

// Room for one texture's subresources in the current upload chunk.
static uint8_t* UploadSpace(uint64_t bytes, ID3D12Resource** res, uint64_t* base) {
    uint64_t off = (S.upUsed + 511) & ~511ull;      // D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT
    if (!S.upChunkCount || off + bytes > S.upCap) {
        if (S.upChunkCount == S.upChunkCap) {
            const uint32_t nc = S.upChunkCap ? S.upChunkCap * 2 : 8;
            void* np = realloc(S.upChunks, nc * sizeof(*S.upChunks));
            if (!np) return nullptr;
            S.upChunks = (Owned**)np; S.upChunkCap = nc;
        }
        const uint64_t cap = bytes > (1u << 20) ? bytes : (1u << 20);
        uint8_t* map = nullptr;
        Owned* chunk = Own(MappedUpload(cap, D3D12_HEAP_TYPE_UPLOAD, &map));
        if (!chunk) return nullptr;
        chunk->res->SetName(L"Prim32 texture upload chunk");
        S.upChunks[S.upChunkCount++] = chunk;
        S.upMap = map; S.upCap = cap; off = 0;
    }
    S.upUsed = off + bytes;
    *res = S.upChunks[S.upChunkCount - 1]->res; *base = off;
    return S.upMap + off;
}

// Next mip level, 2x2 box weighted by alpha: the colour of fully transparent
// texels must not bleed into the edge of a sprite.
static void HalveRgba(const uint8_t* src, int sw, int sh, uint8_t* dst, int dw, int dh) {
    for (int y = 0; y < dh; y++) {
        const int y0 = y * 2 < sh ? y * 2 : sh - 1, y1 = y * 2 + 1 < sh ? y * 2 + 1 : sh - 1;
        for (int x = 0; x < dw; x++) {
            const int x0 = x * 2 < sw ? x * 2 : sw - 1, x1 = x * 2 + 1 < sw ? x * 2 + 1 : sw - 1;
            const uint8_t* p[4] = { src + ((size_t)y0 * sw + x0) * 4, src + ((size_t)y0 * sw + x1) * 4,
                                    src + ((size_t)y1 * sw + x0) * 4, src + ((size_t)y1 * sw + x1) * 4 };
            uint32_t a = 0, c[3] = {}, flat[3] = {};
            for (int k = 0; k < 4; k++) {
                a += p[k][3];
                for (int ch = 0; ch < 3; ch++) { c[ch] += (uint32_t)p[k][ch] * p[k][3]; flat[ch] += p[k][ch]; }
            }
            uint8_t* o = dst + ((size_t)y * dw + x) * 4;
            for (int ch = 0; ch < 3; ch++) o[ch] = (uint8_t)(a ? (c[ch] + a / 2) / a : (flat[ch] + 2) / 4);
            o[3] = (uint8_t)((a + 2) / 4);
        }
    }
}

static uint32_t CreateTexture2D(const void* pixels, int w, int h, int fmt, const char* dbgName) {
    const char* name = dbgName ? dbgName : "texture";
    if (!pixels || w <= 0 || h <= 0 || !S.device) return NO_SLOT;
    const DXGI_FORMAT dxfmt = fmt == 0 ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const uint32_t bpp = fmt == 0 ? 1u : 4u;

    // Optional mip chain for images, built on the CPU (upload memory is
    // write-combined: each level is filtered here and then copied out once).
    uint32_t mips = 1;
    uint8_t* chain = nullptr;
    if (S.imageMips && fmt == 1) {
        size_t bytes = 0;
        for (int mw = w, mh = h; mw > 1 || mh > 1; mips++) {
            mw = mw > 1 ? mw >> 1 : 1; mh = mh > 1 ? mh >> 1 : 1;
            bytes += (size_t)mw * mh * 4;
        }
        if (mips > 1 && !(chain = (uint8_t*)malloc(bytes))) mips = 1;   // out of memory: a single level still draws
    }
    if (S.pendTexCount == S.pendTexCap) {
        const uint32_t nc = S.pendTexCap ? S.pendTexCap * 2 : 16;
        void* np = realloc(S.pendTex, nc * sizeof(*S.pendTex));
        if (!np) { free(chain); return NO_SLOT; }
        S.pendTex = (decltype(S.pendTex))np; S.pendTexCap = nc;
    }
    uint32_t slot = AllocTexSlot();
    if (slot == NO_SLOT) { free(chain); return NO_SLOT; }

    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = (UINT64)w; td.Height = (UINT)h;
    td.DepthOrArraySize = 1; td.MipLevels = (UINT16)mips;
    td.Format = dxfmt;
    td.SampleDesc.Count = 1;
    ID3D12Resource* tex = nullptr;
    S.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex));
    Owned* owner = Own(tex, slot);          // from here the slot is released with the texture
    if (!owner) { FreeSlot(slot); free(chain); return NO_SLOT; }
    NameResource(tex, L"texture", name);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[16]; UINT rows[16]; UINT64 total = 0;
    S.device->GetCopyableFootprints(&td, 0, mips, 0, fp, rows, nullptr, &total);

    ID3D12Resource* src = nullptr; uint64_t base = 0;
    uint8_t* dst = UploadSpace(total, &src, &base);
    if (!dst) { ReleaseNow(owner); free(chain); return NO_SLOT; }
    const uint8_t* level = (const uint8_t*)pixels;
    uint8_t* next = chain;
    for (uint32_t m = 0, mw = (uint32_t)w, mh = (uint32_t)h; m < mips; m++) {
        for (UINT r = 0; r < rows[m]; r++)
            memcpy(dst + fp[m].Offset + (size_t)r * fp[m].Footprint.RowPitch,
                   level + (size_t)r * mw * bpp, (size_t)mw * bpp);
        if (m + 1 < mips) {
            const uint32_t nw = mw > 1 ? mw >> 1 : 1, nh = mh > 1 ? mh >> 1 : 1;
            HalveRgba(level, (int)mw, (int)mh, next, (int)nw, (int)nh);
            level = next; next += (size_t)nw * nh * 4; mw = nw; mh = nh;
        }
    }
    free(chain);

    WriteSrv(slot, tex, dxfmt, mips);
    S.pendTex[S.pendTexCount++] = { tex, src, base, slot };
    S.texRes[slot] = { owner, total };
    S.texBytes += total;
    p32prof::TrackMem("gpu: textures (fonts+images)", S.texBytes);
    return slot;
}

// Record the copies for every texture created since the last Render, then let
// the upload chunks go once the GPU is past this command list. Runs before the
// glyph-region updates (a region may target a page that is still pending) and
// before any draw.
static void FlushPendingTextures(ID3D12GraphicsCommandList* cmd) {
    if (!S.upChunkCount) return;
    GpuEvent event(cmd, "Prim32 texture uploads");
    for (uint32_t i = 0; i < S.pendTexCount; i++) {
        const auto& p = S.pendTex[i];
        const D3D12_RESOURCE_DESC td = p.tex->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[16];
        S.device->GetCopyableFootprints(&td, 0, td.MipLevels, p.base, fp, nullptr, nullptr, nullptr);
        D3D12_TEXTURE_COPY_LOCATION dl = {}, sl = {};
        dl.pResource = p.tex; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        sl.pResource = p.src; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        for (UINT m = 0; m < td.MipLevels; m++) {
            dl.SubresourceIndex = m; sl.PlacedFootprint = fp[m];
            cmd->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        }
        Transition(cmd, p.tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    S.pendTexCount = 0;
    for (uint32_t i = 0; i < S.upChunkCount; i++) Retire(S.upChunks[i]);
    S.upChunkCount = 0; S.upMap = nullptr; S.upCap = S.upUsed = 0;
}

// prim32 resource-layer hooks
static uint32_t HookCreateTexture(const void* px, int w, int h, int fmt, const char* name) {
    return CreateTexture2D(px, w, h, fmt, name);
}
static void HookDestroyTexture(uint32_t slot) {
    if (slot >= MAX_TEXTURES || !S.texRes[slot].owner) return;
    // Destroyed before its first Render: forget the copy (the chunk goes with the next flush).
    uint32_t kept = 0;
    for (uint32_t i = 0; i < S.pendTexCount; ++i)
        if (S.pendTex[i].slot != slot) S.pendTex[kept++] = S.pendTex[i];
    S.pendTexCount = kept;
    Retire(S.texRes[slot].owner);
    // A failed staging allocation can leave a glyph upload pending across frames.
    uint32_t n = 0;
    for (uint32_t i = 0; i < S.texUpdCount; ++i)
        if (S.texUpd[i].slot != slot) S.texUpd[n++] = S.texUpd[i];
    S.texUpdCount = n;
    if (!n) S.updateUsed = 0;
    S.texBytes -= S.texRes[slot].bytes;
    p32prof::TrackMem("gpu: textures (fonts+images)", S.texBytes);
    S.texRes[slot] = {};
}
// Queue a region update; pixels are copied NOW (tight pitch), uploaded at the
// start of the next Render on the app's command list.
static void HookUpdateTexture(uint32_t slot, int x, int y, int w, int h, const uint8_t* pixels, int pitch) {
    if (slot >= MAX_TEXTURES || !S.texRes[slot].owner || w <= 0 || h <= 0) return;
    if (S.texUpdCount == S.texUpdCap) {
        uint32_t nc = S.texUpdCap ? S.texUpdCap * 2 : 64;
        void* np = realloc(S.texUpd, nc * sizeof(*S.texUpd));
        if (!np) return;
        S.texUpd = (decltype(S.texUpd))np; S.texUpdCap = nc;
    }
    const size_t bytes = (size_t)w * h;
    if (bytes > SIZE_MAX - S.updateUsed) return;
    if (S.updateUsed + bytes > S.updateCap) {
        size_t cap = S.updateCap ? S.updateCap : 4096;
        while (cap < S.updateUsed + bytes) cap *= 2;
        uint8_t* p = (uint8_t*)realloc(S.updatePixels, cap);
        if (!p) return;
        S.updatePixels = p; S.updateCap = cap;
    }
    for (int r = 0; r < h; r++)
        memcpy(S.updatePixels + S.updateUsed + (size_t)r * w, pixels + (size_t)r * pitch, (size_t)w);
    S.texUpd[S.texUpdCount++] = { slot, x, y, w, h, S.updateUsed };
    S.updateUsed += bytes;
}

// Flush queued atlas updates: one aligned staging slice, barriers per
// texture, one CopyTextureRegion per region. Runs only on frames where new
// glyphs appeared (first sight of a string) — steady state records nothing.
static void FlushTextureUpdates(ID3D12GraphicsCommandList* cmd) {
    if (!S.texUpdCount) return;
    uint64_t total = 0;
    for (uint32_t i = 0; i < S.texUpdCount; i++) {
        uint64_t rowPitch = ((uint64_t)S.texUpd[i].w + 255) & ~255ull;
        total = ((total + 511) & ~511ull) + rowPitch * S.texUpd[i].h;
    }
    UploadSlice up = Stage(S.frames[S.frameIdx], total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    if (!up.res) return;   // keep the queued pixels intact and retry next frame
    GpuEvent event(cmd, "Prim32 atlas upload");

    bool touched[MAX_TEXTURES] = {};
    D3D12_RESOURCE_BARRIER bars[MAX_TEXTURES]; uint32_t nb = 0;
    for (uint32_t i = 0; i < S.texUpdCount; i++) {
        uint32_t sl = S.texUpd[i].slot;
        if (touched[sl]) continue;
        touched[sl] = true;
        D3D12_RESOURCE_BARRIER& b = bars[nb++];
        b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = S.texRes[sl].owner->res;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    if (nb) cmd->ResourceBarrier(nb, bars);

    uint64_t off = 0;
    for (uint32_t i = 0; i < S.texUpdCount; i++) {
        const auto& u = S.texUpd[i];
        uint64_t rowPitch = ((uint64_t)u.w + 255) & ~255ull;
        off = (off + 511) & ~511ull;
        for (int r = 0; r < u.h; r++)
            memcpy(up.ptr + off + (uint64_t)r * rowPitch, S.updatePixels + u.pixels + (size_t)r * u.w, (size_t)u.w);
        D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
        dst.pResource = S.texRes[u.slot].owner->res;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = up.res;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = up.offset + off;
        src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8_UNORM;
        src.PlacedFootprint.Footprint.Width = (UINT)u.w;
        src.PlacedFootprint.Footprint.Height = (UINT)u.h;
        src.PlacedFootprint.Footprint.Depth = 1;
        src.PlacedFootprint.Footprint.RowPitch = (UINT)rowPitch;
        cmd->CopyTextureRegion(&dst, (UINT)u.x, (UINT)u.y, 0, &src, nullptr);
        off += rowPitch * u.h;
    }
    for (uint32_t i = 0; i < nb; i++) {
        D3D12_RESOURCE_STATES t = bars[i].Transition.StateBefore;
        bars[i].Transition.StateBefore = bars[i].Transition.StateAfter;
        bars[i].Transition.StateAfter = t;
    }
    if (nb) cmd->ResourceBarrier(nb, bars);
    S.updateUsed = 0;
    S.texUpdCount = 0;
}

static void DropBlock(CacheBlock& b) {
    if (!b.block) return;
    S.cacheBytes -= CACHE_CLIP_BYTES + (uint64_t)b.cap * sizeof(prim32::Prim);
    p32prof::TrackMem("gpu: cached layers (vram)", S.cacheBytes);
    Retire(b.block);
    b.cap = 0; b.va = 0;
}

static void DropRaster(CacheBlock& b) {
    if (!b.raster) return;
    S.info.rasterCacheBytes -= b.rasterBytes;
    --S.info.rasterCaches;
    p32prof::TrackMem("gpu: raster caches", S.info.rasterCacheBytes);
    Retire(b.raster);
    b.rasterBytes = 0; b.baked = false; b.w = b.h = 0;
}

static void HookReleaseCache(uint32_t id) {
    if (id >= 256) return;
    CacheBlock& b = S.cache[id];
    DropBlock(b); DropRaster(b); b = {};
}

// AddPrims ran out of room: continue the frame in a larger buffer. The old one
// keeps the prims already written and lives until this frame has executed.
static bool HookGrowFrame(uint32_t usedPrims, uint32_t morePrims, prim32::Prim** prims, uint32_t* primCap) {
    if (!S.frameOpen || S.chunkCount == MAX_CHUNKS) return false;
    const uint32_t cap = ChooseFrameCapacity((uint64_t)usedPrims + morePrims);
    if (!cap) return false;
    FrameCtx& f = S.frames[S.frameIdx];
    Owned* old = (Owned*)malloc(sizeof(Owned));
    if (!old) return false;
    *old = { f.buf, nullptr, 0, NO_SLOT };
    f.buf = nullptr;   // ResizeFrameBuffer releases what it replaces
    if (!ResizeFrameBuffer(f, cap)) { f.buf = old->res; free(old); return false; }
    S.chunks[S.chunkCount++] = { old->res->GetGPUVirtualAddress() + CLIP_BYTES, usedPrims };
    Retire(old);
    *prims = (prim32::Prim*)(f.mapped + CLIP_BYTES);
    *primCap = cap;
    return true;
}

static const prim32::Prim32BackendHooks s_prim32Hooks = {
    &HookCreateTexture, &HookDestroyTexture, &HookUpdateTexture, &HookReleaseCache, &HookGrowFrame
};

// Upload the built-in font atlas: slot 0, after null-filling the whole table
// so dynamic indexing of untouched slots is always defined.
static bool UploadFontAtlas() {
    const prim32::FontAtlas& fa = S.ctx->font;
    for (uint32_t i = 0; i < S.maxTextures; i++) WriteSrv(i, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);
    S.texCount = 0;
    S.freeCount = 0;
    // page 0 of the built-in font (notdef + prewarmed ASCII) must land in slot 0
    return CreateTexture2D(fa.pagePixels, fa.pageW, fa.pageH, 0, "built-in font atlas") == 0;
}

// ----------------------------------------------------------------------- API
bool Init(prim32::Context* ctx, const InitDesc& desc) {
    memset(&S, 0, sizeof(S));
    S.ctx = ctx;
    S.device = desc.device;
    S.queue = desc.queue;
    S.numFrames = desc.framesInFlight ? desc.framesInFlight : 3;
    if (S.numFrames > MAX_FRAMES) S.numFrames = MAX_FRAMES;
    S.maxPrims = desc.maxPrims ? desc.maxPrims : (1u << 20);
    const uint32_t initialCap = ChooseFrameCapacity(desc.initialPrims);
    if (!initialCap) return false;
    S.maxTextures = desc.maxTextures ? desc.maxTextures : MAX_TEXTURES;
    if (S.maxTextures > MAX_TEXTURES) S.maxTextures = MAX_TEXTURES;
    S.srvStride = S.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    S.rtvFormat = desc.rtvFormat;
    S.imageMips = desc.imageMips;
    S.rtvStride = S.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    // A target without alpha turns cleared transparent pixels into opaque black.
    switch (desc.rtvFormat) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM: case DXGI_FORMAT_B5G5R5A1_UNORM: {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fmt = {};
        fmt.Format = desc.rtvFormat;
        const UINT need = D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_BLENDABLE | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE;
        S.rasterFormatOK = SUCCEEDED(S.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fmt, sizeof(fmt)))
                        && (fmt.Support1 & need) == need;
        break;
    }
    }
    D3D12_FEATURE_DATA_ARCHITECTURE1 arch = {};
    if (SUCCEEDED(S.device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch)))) {
        S.info.uma = arch.UMA != FALSE; S.info.cacheCoherentUma = arch.CacheCoherentUMA != FALSE;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 opt = {};
    S.gpuUploadSupported = !desc.disableGpuUploadHeap
        && SUCCEEDED(S.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &opt, sizeof(opt)))
        && opt.GPUUploadHeapSupported;
    S.autoMarkers = GetModuleHandleW(L"WinPixGpuCapturer.dll") || GetModuleHandleW(L"renderdoc.dll");
    S.markers = S.autoMarkers;
    S.detailWanted = S.detailActive = true;
    S.zonesWanted = S.zonesActive = true;
    // adapter interface: VRAM usage/budget + name for the profiler
    IDXGIFactory4* fac = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) {
        LUID luid = S.device->GetAdapterLuid();
        // Pin PDH GPU% to this adapter only (hybrid iGPU+dGPU machines double-count otherwise).
        p32prof::SetAdapterLuid(((uint64_t)(uint32_t)luid.HighPart << 32) | (uint32_t)luid.LowPart);
        IDXGIAdapter3* ad = nullptr;
        if (SUCCEEDED(fac->EnumAdapterByLuid(luid, IID_PPV_ARGS(&ad)))) {
            S.adapter3 = ad;
            DXGI_ADAPTER_DESC d = {};
            ad->GetDesc(&d);
            char nm[128]; int k = 0;
            for (; k < 127 && d.Description[k]; k++) nm[k] = d.Description[k] < 128 ? (char)d.Description[k] : '?';
            nm[k] = 0;
            p32prof::SetAdapterName(nm);
        }
        fac->Release();
    }

    if (FAILED(S.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&S.fence)))) { Shutdown(); return false; }
    S.fence->SetName(L"Prim32 frame fence");
    S.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!S.fenceEvent) { Shutdown(); return false; }

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = S.maxTextures;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(S.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&S.srvHeap)))) { Shutdown(); return false; }
    S.srvHeap->SetName(L"Prim32 texture SRVs");
    if (!CreatePipeline(desc.rtvFormat) || !UploadFontAtlas()) { Shutdown(); return false; }

    for (uint32_t i = 0; i < S.numFrames; i++) {
        if (!ResizeFrameBuffer(S.frames[i], initialCap)) {
            Shutdown();
            return false;
        }
    }

    // GPU timestamps
    D3D12_QUERY_HEAP_DESC qh = {};
    qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qh.Count = S.numFrames * TS_PER_FRAME;
    S.device->CreateQueryHeap(&qh, IID_PPV_ARGS(&S.queryHeap));
    if (S.queryHeap) S.queryHeap->SetName(L"Prim32 GPU timestamps");
    S.queryReadback = CreateBuffer((uint64_t)S.numFrames * TS_PER_FRAME * sizeof(uint64_t),
                                   D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    if (S.queryReadback) {
        S.queryReadback->SetName(L"Prim32 timestamp readback");
        D3D12_RANGE all = { 0, (SIZE_T)S.numFrames * TS_PER_FRAME * sizeof(uint64_t) };
        S.queryReadback->Map(0, &all, (void**)&S.queryMapped);
    }
    S.queue->GetTimestampFrequency(&S.tsFreq);
    if (!S.tsFreq) S.tsFreq = 1;

    prim32::Prim32SetBackendHooks(&s_prim32Hooks);   // resource layer can now create textures

    const prim32::FontAtlas& fat = ctx->font;
    p32prof::TrackMem("gpu: font atlas", (uint64_t)fat.pageW * fat.pageH);
    p32prof::TrackMem("cpu: font atlas copy", (uint64_t)fat.pageW * fat.pageH);
    p32prof::TrackMem("gpu: query readback", (uint64_t)S.numFrames * TS_PER_FRAME * 8);
    return true;
}

void Shutdown() {
    prim32::Prim32SetBackendHooks(nullptr);        // no more loads after this
    // drain the queue
    if (S.queue && S.fence && S.fenceEvent) {
        S.queue->Signal(S.fence, ++S.fenceCounter);
        if (S.fence->GetCompletedValue() < S.fenceCounter) {
            S.fence->SetEventOnCompletion(S.fenceCounter, S.fenceEvent);
            WaitForSingleObject(S.fenceEvent, INFINITE);
        }
    }
    S.frameOpen = false;
    for (uint32_t i = 0; i < 256; ++i) {
        CacheBlock& b = S.cache[i];
        // The CPU staging for an uploaded version no longer exists. Re-record
        // retained layers after backend recreation, just as one reloads textures.
        if (b.layer && b.version == b.layer->version) b.layer->primCount = 0;
        HookReleaseCache(i);
    }
    for (uint32_t i = 0; i < S.maxTextures; ++i) Retire(S.texRes[i].owner);
    CollectDead(S.pendingDead, UINT64_MAX);
    CollectDead(S.dead, UINT64_MAX);
    free(S.texUpd); free(S.updatePixels); free(S.pendTex);
    for (uint32_t i = 0; i < S.upChunkCount; i++) ReleaseNow(S.upChunks[i]);
    free(S.upChunks);
    for (uint32_t i = 0; i < S.numFrames; i++) {
        SafeRelease(S.frames[i].buf);
        ReleaseNow(S.frames[i].staging);
    }
    p32prof::TrackMem("gpu: upload ring (system RAM)", 0);
    p32prof::TrackMem("gpu: upload ring (GPU upload)", 0);
    p32prof::TrackMem("gpu: staging (upload)", 0);
    p32prof::TrackMem("gpu: textures (fonts+images)", 0);
    SafeRelease(S.queryReadback); SafeRelease(S.queryHeap);
    SafeRelease(S.statReadback); SafeRelease(S.statHeap);
    p32prof::TrackMem("gpu: pixel-stat readback", 0);
    SafeRelease(S.composites); SafeRelease(S.rtvHeap); SafeRelease(S.srvHeap);
    SafeRelease(S.pso); SafeRelease(S.rootSig);
    SafeRelease(S.fence);
    SafeRelease(S.adapter3);
    if (S.fenceEvent) { CloseHandle(S.fenceEvent); S.fenceEvent = nullptr; }
    memset(&S, 0, sizeof(S));
}

prim32::FrameMem NewFrame(uint32_t requiredPrims) {
    // Demand follows the previous frame; a caller's reservation only raises it.
    // No slack on top: rounding to a power of two already leaves room, and a
    // frame that needs more grows once and keeps the larger buffer.
    const uint32_t targetCap = ChooseFrameCapacity(requiredPrims > S.lastPrims ? requiredPrims : S.lastPrims);
    if (!targetCap) return {};
    FrameCtx& f = S.frames[S.frameIdx];
    if (f.fenceValue && S.fence->GetCompletedValue() < f.fenceValue) {
        S.fence->SetEventOnCompletion(f.fenceValue, S.fenceEvent);
        WaitForSingleObject(S.fenceEvent, INFINITE);
    }
    if (S.dead) CollectDead(S.dead, S.fence->GetCompletedValue());
    f.stageUsed = 0;
    if (f.staging && GetTickCount64() - f.stageLastMs >= 2000) {
        S.info.stagingBytes -= f.stageCap;
        p32prof::TrackMem("gpu: staging (upload)", S.info.stagingBytes);
        ReleaseNow(f.staging);
        f.staging = nullptr; f.stageMap = nullptr; f.stageCap = 0;
    }
    if (targetCap > f.primCap) {
        if (!ResizeFrameBuffer(f, targetCap)) return {};
    } else if (targetCap <= f.primCap / 2) {
        const uint64_t now = GetTickCount64();
        if (f.shrinkCap != targetCap) {
            f.shrinkCap = targetCap;
            f.shrinkSinceMs = now;
        } else if (now - f.shrinkSinceMs >= 2000) {
            if (!ResizeFrameBuffer(f, targetCap)) f.shrinkSinceMs = now;
        }
    } else {
        f.shrinkCap = 0;
        f.shrinkSinceMs = 0;
    }
    S.chunkCount = 0;
    S.clipVA = f.buf->GetGPUVirtualAddress();
    S.clipMapped = f.mapped;
    // this ring slot's timestamps are certainly resolved now: publish GPU zones
    if (S.queryMapped && f.fenceValue) {
        static p32prof::GpuZone out[MAX_GPU_ZONES];
        const uint64_t* ts = S.queryMapped + (size_t)S.frameIdx * TS_PER_FRAME;
        const auto* ps = S.statMapped
            ? S.statMapped + (size_t)S.frameIdx * MAX_GPU_ZONES : nullptr;
        uint32_t n = S.zoneCount[S.frameIdx];
        // The pass zone has no query of its own: it reports the total of its ranges.
        uint64_t sumPixels = 0; uint32_t sumPrims = 0;
        for (uint32_t i = 0; i < n; i++) {
            const auto& r = S.zones[S.frameIdx][i];
            if (r.q1 == 0xFFFFFFFFu || !ps || r.sq == 0xFFFFFFFFu) continue;
            sumPixels += ps[r.sq].PSInvocations; sumPrims += r.prims;
        }
        const auto pixelFrame = S.statFrame[S.frameIdx];
        int m = 0;
        for (uint32_t i = 0; i < n; i++) {
            const auto& r = S.zones[S.frameIdx][i];
            if (r.q1 == 0xFFFFFFFFu) continue;
            uint64_t a = ts[r.q0], b = ts[r.q1];
            float ms = b > a ? (float)((double)(b - a) * 1000.0 / (double)S.tsFreq) : 0.0f;
            uint64_t px = 0; uint32_t pr = 0;
            if (ps && r.sq != 0xFFFFFFFFu) { px = ps[r.sq].PSInvocations; pr = r.prims; }
            if (i == S.uiZone[S.frameIdx]) { px = sumPixels; pr = sumPrims; }
            auto& carry = S.carry[m];
            if (carry.name == r.name) {   // zones keep their order while the UI keeps its shape
                if (pixelFrame.sampled) ms = carry.ms;
                else if (pixelFrame.enabled) { px = carry.pixels; pr = carry.prims; }
            }
            carry = { r.name, ms, px, pr };
            if (i == S.uiZone[S.frameIdx]) S.stats.gpuMs = ms;
            out[m].name = r.name; out[m].ms = ms; out[m].depth = r.depth;
            out[m].pixels = px; out[m].prims = pr; m++;
        }
        if (m) p32prof::SetGpuZonesForFrame(f.frameIndex, out, m);
    }
    if (!S.zonesWanted && (S.zonesActive || S.zoneCount[S.frameIdx])) {
        S.stats.gpuMs = 0;
        p32prof::SetGpuZones(nullptr, 0);
    }
    S.zoneCount[S.frameIdx] = 0;
    S.uiZone[S.frameIdx] = 0;
    S.tsUsed = 0;
    S.statUsed = 0;
    S.zoneSp = 0;
    S.skippedZones = 0;
    S.zonesActive = S.zonesWanted && S.queryHeap && S.queryReadback && S.queryMapped;
    S.detailActive = S.zonesActive && S.detailWanted;
    const bool countPixels = S.statsWanted && S.detailActive;
    S.statsActive = countPixels && GetTickCount64() - S.lastStatMs >= 100 && EnsurePixelStats();
    if (S.statsActive) S.lastStatMs = GetTickCount64();
    // Readback arrives after this slot's fence. Only carry a sample between
    // frames that requested detailed counts, never into a coarse batched pass.
    S.statFrame[S.frameIdx] = { countPixels, S.statsActive };
    S.frameOpen = true;

    // VRAM usage/budget (cheap, but no need for more than ~2 Hz)
    if (S.adapter3) {
        uint64_t now = GetTickCount64();
        if (now - S.lastVramMs > 500) {
            S.lastVramMs = now;
            DXGI_QUERY_VIDEO_MEMORY_INFO l = {}, nl = {};
            S.adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &l);
            S.adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nl);
            p32prof::SetVideoMemory(l.CurrentUsage / 1048576.0, l.Budget / 1048576.0,
                                  nl.CurrentUsage / 1048576.0, nl.Budget / 1048576.0);
        }
    }
    prim32::FrameMem m;
    m.clips   = (prim32::ClipRect*)f.mapped;
    m.clipCap = CLIP_BYTES / sizeof(prim32::ClipRect);
    m.prims   = (prim32::Prim*)(f.mapped + CLIP_BYTES);
    m.primCap = f.primCap;
    return m;
}

// Upload atomically with respect to allocation failure: until both resources
// exist the new CPU recording stays readable and no old version is overwritten.
static bool UploadCache(ID3D12GraphicsCommandList* cmd, FrameCtx& f, CacheBlock& b, prim32::CachedLayer& l) {
    Owned* fresh = nullptr;
    uint32_t cap = b.cap;
    if (!b.block || cap < l.primCount) {
        uint64_t target = CACHE_CLIP_BYTES + ((uint64_t)l.primCount + l.primCount / 4u) * sizeof(prim32::Prim);
        target = (((target + 65535) & ~65535ull) - CACHE_CLIP_BYTES) / sizeof(prim32::Prim);
        cap = target < l.primCap ? (uint32_t)target : l.primCap;
        const uint64_t width = CACHE_CLIP_BYTES + (uint64_t)cap * sizeof(prim32::Prim);
        fresh = Own(CreateBuffer(width, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST));
        if (!fresh) return false;
        NameResource(fresh->res, L"cache block", l.name);
    }
    const uint64_t bytes = (uint64_t)l.primCount * sizeof(prim32::Prim);
    const uint32_t clipBytes = l.clipCount * sizeof(prim32::ClipRect);
    // Keeping the tiny local clip table with the block makes it drawable even
    // when the entire screen-space clip ring has already been filled.
    UploadSlice clips = Stage(f, clipBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    UploadSlice prims = clips.res ? Stage(f, bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) : UploadSlice{};
    if (!prims.res) { ReleaseNow(fresh); return false; }
    memcpy(clips.ptr, l.clips, clipBytes);
    memcpy(prims.ptr, l.prims, (size_t)bytes);
    prim32::Prim32ReleaseCacheStaging(&l);

    GpuEvent upload(cmd, "Prim32 cache upload");
    if (fresh) {
        DropBlock(b);
        b.block = fresh; b.cap = cap; b.va = fresh->res->GetGPUVirtualAddress() + CACHE_CLIP_BYTES;
        S.cacheBytes += CACHE_CLIP_BYTES + (uint64_t)cap * sizeof(prim32::Prim);
        p32prof::TrackMem("gpu: cached layers (vram)", S.cacheBytes);
    } else Transition(cmd, b.block->res, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    cmd->CopyBufferRegion(b.block->res, 0, clips.res, clips.offset, clipBytes);
    cmd->CopyBufferRegion(b.block->res, CACHE_CLIP_BYTES, prims.res, prims.offset, bytes);
    Transition(cmd, b.block->res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (!(l.flags & prim32::CACHE_RASTERIZE)) DropRaster(b);
    b.version = l.version; b.layer = &l; b.baked = false;
    return true;
}

static void Viewport(ID3D12GraphicsCommandList* cmd, float w, float h) {
    D3D12_VIEWPORT vp = { 0, 0, w, h, 0, 1 };
    D3D12_RECT sc = { 0, 0, (LONG)w, (LONG)h };
    cmd->RSSetViewports(1, &vp);
    cmd->RSSetScissorRects(1, &sc);
}

struct DrawConstants {
    float sx, sy, ox, oy;
    uint32_t base, clipBase;
    float clipX, clipY;
};

static inline void DrawPrims(ID3D12GraphicsCommandList* cmd, uint32_t count) {
    cmd->DrawInstanced(4, count, 0, 0);
    ++S.pendingDrawCalls;
}

static D3D12_CPU_DESCRIPTOR_HANDLE RasterRTV(uint32_t id) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = S.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += (size_t)id * S.rtvStride;
    return h;
}

static bool EnsureRasterTables() {
    if (!S.rtvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 256;
        if (FAILED(S.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&S.rtvHeap)))) return false;
        S.rtvHeap->SetName(L"Prim32 raster RTVs");
    }
    if (!S.composites) {
        S.composites = CreateBuffer(256 * COMPOSITE_STRIDE, D3D12_HEAP_TYPE_DEFAULT,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (!S.composites) return false;
        S.composites->SetName(L"Prim32 raster composite primitives");
        S.compositeVA = S.composites->GetGPUVirtualAddress();
    }
    return true;
}

static bool CreateRaster(CacheBlock& b, const prim32::CachedLayer& l, uint32_t w, uint32_t h) {
    uint32_t slot = AllocTexSlot();
    if (slot == NO_SLOT) return false;
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = S.rtvFormat; td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE clear = {}; clear.Format = td.Format;
    ID3D12Resource* tex = nullptr;
    S.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                      &clear, IID_PPV_ARGS(&tex));
    b.raster = Own(tex, slot);
    if (!b.raster) { FreeSlot(slot); return false; }
    NameResource(tex, L"raster", l.name);
    // RTV descriptors are consumed at record time. SRVs instead need a fresh
    // slot on resize: earlier command lists may still be sampling the old SRV.
    S.device->CreateRenderTargetView(tex, nullptr, RasterRTV(l.id));
    WriteSrv(slot, tex, td.Format);
    b.w = w; b.h = h;
    b.rasterBytes = S.device->GetResourceAllocationInfo(0, 1, &td).SizeInBytes;
    S.info.rasterCacheBytes += b.rasterBytes; ++S.info.rasterCaches;
    p32prof::TrackMem("gpu: raster caches", S.info.rasterCacheBytes);
    return true;
}

static bool BakeRaster(ID3D12GraphicsCommandList* cmd, FrameCtx& f, CacheBlock& b,
                       const D3D12_CPU_DESCRIPTOR_HANDLE* appRTV, prim32::Vec2 display,
                       uint32_t& usedClips, uint32_t& usedPrims) {
    const prim32::CachedLayer& l = *b.layer;
    const prim32::ClipRect rect = { floorf(l.bounds.x0), floorf(l.bounds.y0), ceilf(l.bounds.x1), ceilf(l.bounds.y1) };
    const float w = rect.x1 - rect.x0, h = rect.y1 - rect.y0;
    if (b.raster && (w != b.w || h != b.h)) DropRaster(b);
    if (!appRTV || !S.rasterFormatOK || !(w > 0 && w <= 16384 && h > 0 && h <= 16384)
        || l.clipCount > CLIP_BYTES / sizeof(prim32::ClipRect) - usedClips || !EnsureRasterTables()) return false;

    // The persistent composite frees subsequent frames from any ring-space or
    // RTV requirement. Upload its 32 bytes only on bake, using spare ring space
    // when possible (the cache upload may have exactly filled a large arena).
    UploadSlice quad = {};
    bool inRing = usedPrims < f.primCap;
    if (inRing) {
        uint64_t off = CLIP_BYTES + (uint64_t)usedPrims * sizeof(prim32::Prim);
        quad = { f.buf, f.mapped + off, off };
    } else {
        quad = Stage(f, sizeof(prim32::Prim), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        if (!quad.res) return false;
    }
    const bool reuse = b.raster != nullptr;
    if (!reuse && !CreateRaster(b, l, (uint32_t)w, (uint32_t)h)) return false;

    GpuEvent raster(cmd, "Prim32 raster pass");
    if (reuse) Transition(cmd, b.raster->res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE target = RasterRTV(l.id);
    cmd->OMSetRenderTargets(1, &target, FALSE, nullptr);
    const float clear[4] = {};
    cmd->ClearRenderTargetView(target, clear, 0, nullptr);
    Viewport(cmd, w, h);
    DrawConstants cb = { 2.0f / w, 2.0f / h, -rect.x0, -rect.y0, 0, usedClips, 0, 0 };
    prim32::ClipRect* local = (prim32::ClipRect*)S.clipMapped + usedClips;
    for (uint32_t i = 0; i < l.clipCount; ++i) {
        const auto& c = l.clips[i];
        local[i] = { c.x0 - rect.x0, c.y0 - rect.y0, c.x1 - rect.x0, c.y1 - rect.y0 };
    }
    usedClips += l.clipCount;
    cmd->SetGraphicsRootShaderResourceView(1, b.va);
    cmd->SetGraphicsRootShaderResourceView(2, S.clipVA);
    cmd->SetGraphicsRoot32BitConstants(0, 8, &cb, 0);
    DrawPrims(cmd, l.primCount);
    Transition(cmd, b.raster->res, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cmd->OMSetRenderTargets(1, appRTV, FALSE, nullptr);
    Viewport(cmd, display.x, display.y);

    const prim32::Prim p = { rect.x0, rect.y0, rect.x1, rect.y1, 0, UINT32_MAX, 0xffffffffu,
                             prim32::PackMeta(prim32::PRIM_IMAGE_PREMUL, 0, b.raster->slot) };
    memcpy(quad.ptr, &p, sizeof(p));
    if (inRing) ++usedPrims;
    {
        GpuEvent upload(cmd, "Prim32 raster quad upload");
        Transition(cmd, S.composites, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd->CopyBufferRegion(S.composites, (uint64_t)l.id * COMPOSITE_STRIDE, quad.res, quad.offset, sizeof(p));
        Transition(cmd, S.composites, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    b.baked = true;
    DropBlock(b);
    return true;
}

void Render(prim32::DrawData* dd, ID3D12GraphicsCommandList* cmd, const D3D12_CPU_DESCRIPTOR_HANDLE* rtv) {
    FrameCtx& f = S.frames[S.frameIdx];
    f.frameIndex = p32prof::FrameIndex();
    S.pendingBytes = 0;
    S.pendingDrawCalls = 0;
    p32prof::SetDisplayPixels((uint64_t)dd->displaySize.x * (uint64_t)dd->displaySize.y);
    GpuEvent pass(cmd, "Prim32 UI pass");
    S.uiZone[S.frameIdx] = S.zoneCount[S.frameIdx];
    GpuZoneBegin(cmd, "UI pass");

    FlushPendingTextures(cmd);  // new textures first: a glyph region below may target one of them
    FlushTextureUpdates(cmd);   // atlas copies are ordered before raster bakes as well as ordinary draws
    if (dd->displaySize.x > 0 && dd->displaySize.y > 0) {
        Viewport(cmd, dd->displaySize.x, dd->displaySize.y);

        cmd->SetPipelineState(S.pso);
        cmd->SetGraphicsRootSignature(S.rootSig);
        cmd->SetDescriptorHeaps(1, &S.srvHeap);
        cmd->SetGraphicsRootDescriptorTable(3, S.srvHeap->GetGPUDescriptorHandleForHeapStart());
        // Strip topology + instancing: 4 vertices per prim instead of 6. Primitive
        // assembly restarts the strip at every instance, so each prim is still its
        // own pair of triangles.
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

        const D3D12_GPU_VIRTUAL_ADDRESS base = S.clipVA;
        const D3D12_GPU_VIRTUAL_ADDRESS ringVA = f.buf->GetGPUVirtualAddress() + CLIP_BYTES;
        D3D12_GPU_VIRTUAL_ADDRESS boundVA = ringVA, boundClips = base;
        cmd->SetGraphicsRootShaderResourceView(1, ringVA);
        cmd->SetGraphicsRootShaderResourceView(2, base);
        const uint32_t unusedInline[12] = {};
        cmd->SetGraphicsRoot32BitConstants(0, 12, unusedInline, 8);
        const float sx = 2.0f / dd->displaySize.x, sy = 2.0f / dd->displaySize.y;
        uint32_t usedPrims = dd->totalPrims, usedClips = dd->clipCount;

        const bool mergeDynamic = !S.detailActive && !S.markers;
        for (uint32_t i = 0; i < dd->rangeCount; i++) {
            const prim32::DrawRange& r = dd->ranges[i];
            if (!r.count || (r.cache && r.cache->id >= 256)) continue;
            const char* label = r.label ? r.label : "(range)";
            GpuEvent range(cmd, label);
            const uint32_t zoneIdx = S.zoneCount[S.frameIdx];
            if (S.detailActive) GpuZoneBegin(cmd, label);
            // Pixel stats ride on the zone record: a range the zone table refused
            // records no query and publishes 0/0.
            uint32_t sq = 0xFFFFFFFFu;
            const bool statZone = S.statsActive && S.zoneCount[S.frameIdx] != zoneIdx;
            if (statZone) {
                sq = S.statUsed++;
                S.zones[S.frameIdx][zoneIdx].sq = sq;
                cmd->BeginQuery(S.statHeap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                                S.frameIdx * MAX_GPU_ZONES + sq);
            }
            D3D12_GPU_VIRTUAL_ADDRESS va = ringVA, clips = base;
            DrawConstants cb = { sx, sy, r.ox, r.oy, r.start, r.clipBase, 0, 0 };
            uint32_t count = r.count;
            bool inlinePrims = false;
            if (r.cache) {
                auto& l = *const_cast<prim32::CachedLayer*>(r.cache); // upload decommits its CPU staging
                CacheBlock& b = S.cache[l.id];
                if ((b.layer == &l && b.version == l.version) || UploadCache(cmd, f, b, l)) {
                    if (!b.baked && (l.flags & prim32::CACHE_RASTERIZE) &&
                        BakeRaster(cmd, f, b, rtv, dd->displaySize, usedClips, usedPrims))
                        boundVA = boundClips = 0;   // bake bound the local block and screen clip table
                    if (b.baked) {
                        va = S.compositeVA; cb.base = l.id * (COMPOSITE_STRIDE / sizeof(prim32::Prim)); count = 1;
                        cb.ox = roundf(r.ox); cb.oy = roundf(r.oy);
                        if (cb.clipBase == NO_SLOT) cb.clipBase = 0;  // already clipped at bake
                    } else {
                        va = b.va;
                        if (cb.clipBase == NO_SLOT) {
                            clips = va - CACHE_CLIP_BYTES;
                            cb.clipBase = 0; cb.clipX = r.ox; cb.clipY = r.oy;
                        }
                    }
                } else if (cb.clipBase != NO_SLOT && count <= f.primCap - usedPrims) {
                    memcpy(f.mapped + CLIP_BYTES + (size_t)usedPrims * sizeof(prim32::Prim),
                           l.prims + r.start, (size_t)count * sizeof(prim32::Prim));
                    cb.base = usedPrims; usedPrims += count;
                } else {
                    // Device allocations failed and there is no ring room. Root
                    // constants are recorded by value; no live GPU memory is overwritten.
                    inlinePrims = true; cb.base = NO_SLOT; cb.clipBase = 0;
                    cb.clipX = r.ox; cb.clipY = r.oy;
                }
            } else if (mergeDynamic) {
                // Follow painter order, never address order. Chunk boundaries
                // are handled below using the same global primitive indices.
                while (i + 1 < dd->rangeCount) {
                    const auto& next = dd->ranges[i + 1];
                    if (next.cache || !next.count || next.start != (uint64_t)r.start + count ||
                        next.ox != r.ox || next.oy != r.oy || next.clipBase != r.clipBase) break;
                    count += next.count;
                    ++i;
                }
            }
            const bool chunked = !r.cache && S.chunkCount;
            if (va != boundVA && !chunked) { cmd->SetGraphicsRootShaderResourceView(1, va); boundVA = va; }
            if (clips != boundClips) { cmd->SetGraphicsRootShaderResourceView(2, clips); boundClips = clips; }
            cmd->SetGraphicsRoot32BitConstants(0, 8, &cb, 0);
            uint32_t drawn = count;   // a baked raster composite is the quad only
            if (inlinePrims) {
                drawn = 0;
                for (uint32_t j = 0; j < count; ++j) {
                    const auto& p = r.cache->prims[r.start + j];
                    uint32_t ci = (p.meta >> 4) & 4095u;
                    if (ci >= r.cache->clipCount) continue;
                    cmd->SetGraphicsRoot32BitConstants(0, 8, &p, 8);
                    cmd->SetGraphicsRoot32BitConstants(0, 4, &r.cache->clips[ci], 16);
                    DrawPrims(cmd, 1);
                    ++drawn;
                }
            } else if (chunked) {
                // The frame outgrew its buffer: draw each stretch from the buffer it was written to.
                for (uint32_t k = 0, left = count; left; ++k) {
                    const bool current = k == S.chunkCount;
                    const uint32_t end = current ? cb.base + left : S.chunks[k].end;
                    if (cb.base >= end) continue;
                    const uint32_t n = left < end - cb.base ? left : end - cb.base;
                    const D3D12_GPU_VIRTUAL_ADDRESS chunkVA = current ? ringVA : S.chunks[k].va;
                    if (chunkVA != boundVA) { cmd->SetGraphicsRootShaderResourceView(1, chunkVA); boundVA = chunkVA; }
                    cmd->SetGraphicsRoot32BitConstants(0, 1, &cb.base, 4);
                    DrawPrims(cmd, n);
                    cb.base += n; left -= n;
                }
            } else DrawPrims(cmd, count);
            if (statZone) {
                S.zones[S.frameIdx][zoneIdx].prims = drawn;
                cmd->EndQuery(S.statHeap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                              S.frameIdx * MAX_GPU_ZONES + sq);
            }
            if (S.detailActive) GpuZoneEnd(cmd);
        }
        S.pendingBytes = (uint64_t)usedPrims * sizeof(prim32::Prim) + (uint64_t)usedClips * sizeof(prim32::ClipRect);
        // Size the next frame for the room this one asked for, not just what
        // it used: otherwise a reservation larger than the next power of two
        // would regrow the buffer in the middle of every frame.
        S.lastPrims = dd->reservedPrims > usedPrims ? dd->reservedPrims : usedPrims;
        if (S.lastPrims > S.maxPrims) S.lastPrims = S.maxPrims;
    }

    // Staging, ring appends and clip copies are write-combined: publish them
    // before the caller records or submits anything that reads them.
    _mm_sfence();
    GpuZoneEnd(cmd);   // UI pass
    if (S.queryHeap && S.tsUsed)
        cmd->ResolveQueryData(S.queryHeap, D3D12_QUERY_TYPE_TIMESTAMP,
                              S.frameIdx * TS_PER_FRAME, S.tsUsed,
                              S.queryReadback, (uint64_t)S.frameIdx * TS_PER_FRAME * sizeof(uint64_t));
    if (S.statsActive && S.statUsed)
        cmd->ResolveQueryData(S.statHeap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                              S.frameIdx * MAX_GPU_ZONES, S.statUsed, S.statReadback,
                              (uint64_t)S.frameIdx * MAX_GPU_ZONES * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
}

void NotifyExecuted() {
    FrameCtx& f = S.frames[S.frameIdx];
    S.queue->Signal(S.fence, ++S.fenceCounter);
    f.fenceValue = S.fenceCounter;
    S.frameOpen = false;
    while (S.pendingDead) {
        Owned* p = S.pendingDead; S.pendingDead = p->next;
        p->fence = f.fenceValue; p->next = S.dead; S.dead = p;
    }
    S.frameIdx = (S.frameIdx + 1) % S.numFrames;
    S.stats.bytesStreamed = S.pendingBytes;
    S.stats.drawCalls = S.pendingDrawCalls;
}

void SetGpuZonesEnabled(bool e) { S.zonesWanted = e; }
bool GetGpuZonesEnabled() { return S.zonesWanted; }
void SetGpuZoneDetail(bool perRange) { S.detailWanted = perRange; }
bool GetGpuZoneDetail() { return S.detailWanted; }
void SetGpuPixelStats(bool e) { S.statsWanted = e; }
bool GetGpuPixelStats() { return S.statsWanted; }
void SetDebugMarkers(int mode) { S.markers = mode < 0 ? S.autoMarkers : mode != 0; }
BackendInfo GetBackendInfo() {
    BackendInfo info = S.info;
    info.gpuUploadHeap = S.frames[S.frameIdx].gpuUpload;
    return info;
}

void GpuZoneBegin(ID3D12GraphicsCommandList* cmd, const char* name) {
    if (!S.zonesActive) return;
    uint32_t fi = S.frameIdx;
    if (S.skippedZones || S.zoneSp >= 8 || S.zoneCount[fi] >= MAX_GPU_ZONES
        || S.tsUsed + S.zoneSp + 2 > TS_PER_FRAME) { ++S.skippedZones; return; }
    uint32_t z = S.zoneCount[fi]++;
    auto& rec = S.zones[fi][z];
    rec.name = name; rec.depth = S.zoneSp; rec.q0 = S.tsUsed++; rec.q1 = 0xFFFFFFFFu;
    rec.sq = 0xFFFFFFFFu; rec.prims = 0;   // app zones carry no pixel stats
    S.zoneStack[S.zoneSp++] = (int)z;
    cmd->EndQuery(S.queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, fi * TS_PER_FRAME + rec.q0);
}

void GpuZoneEnd(ID3D12GraphicsCommandList* cmd) {
    if (!S.zonesActive) return;
    if (S.skippedZones) { --S.skippedZones; return; } // don't pop a parent for an omitted child
    if (S.zoneSp <= 0) return;
    uint32_t fi = S.frameIdx;
    auto& rec = S.zones[fi][S.zoneStack[--S.zoneSp]];
    rec.q1 = S.tsUsed++;
    cmd->EndQuery(S.queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, fi * TS_PER_FRAME + rec.q1);
}

uint32_t RegisterTexture(ID3D12Resource* tex, DXGI_FORMAT srvFormat) {
    uint32_t slot = AllocTexSlot();
    if (slot == 0xFFFFFFFFu) return 0;
    WriteSrv(slot, tex, srvFormat);   // caller keeps ownership
    return slot;
}

GpuStats GetGpuStats() { return S.stats; }
} // namespace prim32_dx12
