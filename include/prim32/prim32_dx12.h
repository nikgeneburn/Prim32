// ============================================================================
// Prim32 D3D12 backend.
//
//   InitDesc: your device/queue + limits. The backend owns:
//     - one PSO + one root signature (set once per frame)
//     - a ring of persistently-mapped upload buffers (frames-in-flight deep)
//     - the font atlas texture + a 256-slot bindless-style texture table
//     - GPU timestamp queries
//
//   Frame flow:
//     prim32::FrameMem mem = prim32_dx12::NewFrame();     // waits ring fence
//     if (!mem.prims || !mem.clips || !mem.primCap || !mem.clipCap) return; // no submission
//     prim32::NewFrame(mem, io);
//     ... widgets / draws ...                          // write straight into GPU memory
//     prim32::DrawData* dd = prim32::EndFrame();
//     prim32_dx12::Render(dd, cmdList, &rtv);            // rtv enables raster bakes
//     queue->ExecuteCommandLists(...);
//     prim32_dx12::NotifyExecuted();                     // fences the ring slot
// ============================================================================
#pragma once
#include <d3d12.h>
#include <prim32/prim32.h>

namespace prim32_dx12 {

struct InitDesc {
    ID3D12Device*       device;
    ID3D12CommandQueue* queue;          // used for atlas upload + ring fencing
    DXGI_FORMAT         rtvFormat;      // e.g. DXGI_FORMAT_R8G8B8A8_UNORM
    uint32_t            framesInFlight; // typically 3 (match swapchain)
    uint32_t            maxPrims;       // per-frame ceiling; 0 -> 1,048,576 (32 MB/frame at most)
    uint32_t            maxTextures;    // 0 -> 256 (slot 0 = font atlas)
    uint32_t            initialPrims;   // reserved up front; 0 -> start at 4,096 and follow demand
    bool                disableGpuUploadHeap = false; // force a system-RAM UPLOAD ring
    // Full mip chain for RGBA images (alpha-weighted box filter), sampled
    // trilinearly. Costs a third more image memory, so it is opt-in: worth it
    // when images are drawn well below their native size. Glyph atlases,
    // raster caches and RegisterTexture textures always have one level.
    bool                imageMips = false;
};

struct GpuStats {
    float    gpuMs;          // UI pass GPU time of the last completed frame
    uint64_t bytesStreamed;  // prim+clip bytes written last frame
    uint32_t drawCalls;      // actual DrawInstanced calls in the last submitted UI pass, including bakes
};

struct BackendInfo {
    bool     gpuUploadHeap;   // current frame slot uses D3D12_HEAP_TYPE_GPU_UPLOAD
    bool     uma, cacheCoherentUma;
    uint32_t rasterCaches;
    uint64_t rasterCacheBytes, stagingBytes;
};
PRIM32_API BackendInfo    GetBackendInfo();

PRIM32_API bool           Init(prim32::Context* ctx, const InitDesc& desc);
PRIM32_API void           Shutdown();
// The frame buffer follows demand: it is sized from what the previous frame
// asked for and grows mid-frame when prim32::ReservePrims (which every window,
// widget and text draw calls) needs more, up to maxPrims. Past that, and for
// inline draws that outrun their reservation, prims are dropped and
// Stats::overflow is set. requiredPrims reserves room in advance and is only
// worth passing for a known large burst, which then costs no mid-frame growth.
// A reservation above maxPrims, or a failed allocation, returns empty memory:
// do not build, Render, or NotifyExecuted that frame.
PRIM32_API prim32::FrameMem NewFrame(uint32_t requiredPrims = 0);
// Pass the currently bound UI RTV to bake changed raster caches. With no RTV
// unbaked versions draw as primitives; already baked textures need no RTV switch.
PRIM32_API void           Render(prim32::DrawData* dd, ID3D12GraphicsCommandList* cmd,
                                 const D3D12_CPU_DESCRIPTOR_HANDLE* rtv = nullptr);
PRIM32_API void           NotifyExecuted();
PRIM32_API uint32_t       RegisterTexture(ID3D12Resource* tex, DXGI_FORMAT srvFormat);
// GPU timestamp zones (nest up to 8 deep). Record only BETWEEN NewFrame() and
// the end of Render() — Render resolves the queries. Results appear in p32prof
// (framesInFlight frames latent).
PRIM32_API void           GpuZoneBegin(ID3D12GraphicsCommandList* cmd, const char* name);
PRIM32_API void           GpuZoneEnd(ID3D12GraphicsCommandList* cmd);
// Timestamp zones are not free: ~2 EndQuery per zone plus one ResolveQueryData
// and a readback every frame, and the resolve serializes against the draws.
// That is worth it while you are looking at the profiler and pure overhead when
// you are not. Latched at NewFrame() so a frame never records a half-open zone.
// Default: on.
PRIM32_API void           SetGpuZonesEnabled(bool enabled);
PRIM32_API bool           GetGpuZonesEnabled();
// Default true. False records the UI pass but omits per-range timestamps.
PRIM32_API void           SetGpuZoneDetail(bool perRange);
PRIM32_API bool           GetGpuZoneDetail();
// Per-range pipeline statistics: p32prof::GpuZone::pixels/prims (PS invocations
// and submitted primitives, including pixels the shader then discards). The
// queries slow the pass they count about threefold, so only one frame in every
// 100 ms carries them; that frame reports the previous frame's GPU timings and
// the frames between report its counts. Default off. Needs GPU zones and
// per-range detail; latched at NewFrame like them.
PRIM32_API void           SetGpuPixelStats(bool enabled);
PRIM32_API bool           GetGpuPixelStats();
// PIX / RenderDoc / Nsight markers: -1 = detect at Init, 0 = off, 1 = on.
PRIM32_API void           SetDebugMarkers(int mode);
PRIM32_API GpuStats       GetGpuStats();

} // namespace prim32_dx12
