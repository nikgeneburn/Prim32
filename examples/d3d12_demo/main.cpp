// ============================================================================
// Prim32 benchmark & demo
//   - flip-model swapchain with tearing (true uncapped FPS)
//   - stress modes: solid rects / rounded / circles / glyphs / widget clusters
//     from 1k to 2,000,000 primitives, plus 50 full-resolution moving images
//     and a real-text mode (short strings through the public text API)
//   - live stats: FPS, frame ms, CPU build ms, GPU ms, MB/s streamed
//   F9 = screenshot (swapchain readback)  F10 = profile dump
//   F11 = borderless fullscreen
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#include <shellapi.h>    // CommandLineToArgvW
#include <d3d12.h>
#include <dxgi1_6.h>
#include <stdio.h>
#include <stdlib.h>      // _wtoi / _wtof
#include <wchar.h>       // wcscmp
#include <math.h>
#include <emmintrin.h>   // SSE2: baseline on x64
#ifdef DrawText
#undef DrawText
#endif
#include <prim32/prim32.h>
#include <prim32/prim32_dx12.h>
#include <prim32/p32prof.h>
#include "embedded_png.h"

using namespace prim32;

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

// ------------------------------------------------------------------ D3D state
static const UINT kMaxFrames = 3;
static UINT                       g_frameCount = kMaxFrames;
static HWND                       g_hwnd;
static ID3D12Device*              g_device;
static ID3D12CommandQueue*        g_queue;
static IDXGISwapChain3*           g_swap;
static ID3D12DescriptorHeap*      g_rtvHeap;
static ID3D12Resource*            g_back[kMaxFrames];
static D3D12_CPU_DESCRIPTOR_HANDLE g_rtv[kMaxFrames];
static ID3D12CommandAllocator*    g_alloc[kMaxFrames];
static ID3D12GraphicsCommandList* g_cl;
static ID3D12Fence*               g_fence;
static HANDLE                     g_fenceEvent;
static HANDLE                     g_frameLatencyWaitable;
static UINT64                     g_fenceCounter;
static UINT64                     g_slotFence[kMaxFrames];
static UINT                       g_frame;
static bool                       g_tearing;
static int                        g_width = 1680, g_height = 945;
static bool                       g_occluded;
static float                      g_mouseWheel;
static int                        s_latency = 2;

static UINT SwapChainFlags() {
    return DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
           (g_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
}

static void WaitIdle() {
    g_queue->Signal(g_fence, ++g_fenceCounter);
    if (g_fence->GetCompletedValue() < g_fenceCounter) {
        g_fence->SetEventOnCompletion(g_fenceCounter, g_fenceEvent);
        WaitForSingleObject(g_fenceEvent, INFINITE);
    }
}

static void CreateRTVs() {
    UINT stride = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < g_frameCount; i++) {
        g_swap->GetBuffer(i, IID_PPV_ARGS(&g_back[i]));
        g_rtv[i] = { h.ptr + (size_t)i * stride };
        g_device->CreateRenderTargetView(g_back[i], nullptr, g_rtv[i]);
    }
    p32prof::TrackMem("gpu: swapchain buffers", (uint64_t)g_width * g_height * 4 * g_frameCount);
}

static void Resize(int w, int h) {
    if (!g_swap || w <= 0 || h <= 0) return;
    WaitIdle();
    for (UINT i = 0; i < g_frameCount; i++) SafeRelease(g_back[i]);
    g_swap->ResizeBuffers(g_frameCount, w, h, DXGI_FORMAT_UNKNOWN, SwapChainFlags());
    g_width = w; g_height = h;   // BEFORE CreateRTVs so TrackMem sees the new size
    CreateRTVs();
}

static bool InitD3D() {
#if defined(_DEBUG)
    { ID3D12Debug* dbg = nullptr;
      if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) { dbg->EnableDebugLayer(); dbg->Release(); } }
#endif
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g_device)))) return false;

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(g_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue)))) return false;

    IDXGIFactory4* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    { IDXGIFactory5* f5 = nullptr;
      if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&f5)))) {
          BOOL allow = FALSE;
          if (SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))))
              g_tearing = allow != 0;
          f5->Release();
      } }

    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = g_width; sd.Height = g_height;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = g_frameCount;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = SwapChainFlags();
    IDXGISwapChain1* sc1 = nullptr;
    if (FAILED(factory->CreateSwapChainForHwnd(g_queue, g_hwnd, &sd, nullptr, nullptr, &sc1))) { factory->Release(); return false; }
    sc1->QueryInterface(IID_PPV_ARGS(&g_swap));
    sc1->Release();
    factory->MakeWindowAssociation(g_hwnd, DXGI_MWA_NO_ALT_ENTER);
    factory->Release();
    if (!g_swap || FAILED(g_swap->SetMaximumFrameLatency(s_latency))) return false;
    g_frameLatencyWaitable = g_swap->GetFrameLatencyWaitableObject();
    if (!g_frameLatencyWaitable) return false;

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = g_frameCount;
    g_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_rtvHeap));
    CreateRTVs();

    for (UINT i = 0; i < g_frameCount; i++)
        g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_alloc[i]));
    g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0], nullptr, IID_PPV_ARGS(&g_cl));
    g_cl->Close();

    g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence));
    g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return true;
}

// ------------------------------------------------------------------ screenshot
// Captures the swapchain back buffer, not the screen. The pixels are exactly
// what this renderer produced: no compositor in the way, no window focus to
// win, and no other application can end up in the frame. Works while the
// window is behind others or minimized, which is what makes it safe to run
// unattended from a script.
static char   s_shotPath[260] = "";
static float  s_shotAfter = -1.0f;      // < 0 = no timed capture
static bool   s_shotPending = false;    // F9 requests one for the next frame
static bool   s_shotDone = false;
static ID3D12Resource* s_shotBuf;
static D3D12_PLACED_SUBRESOURCE_FOOTPRINT s_shotFp;
static UINT   s_shotRows;
static UINT64 s_shotRowBytes, s_shotTotal;
static int    s_shotW, s_shotH;

static bool EnsureShotBuffer() {
    if (s_shotBuf && s_shotW == g_width && s_shotH == g_height) return true;
    SafeRelease(s_shotBuf);
    s_shotW = g_width; s_shotH = g_height;
    D3D12_RESOURCE_DESC td = g_back[0]->GetDesc();
    g_device->GetCopyableFootprints(&td, 0, 1, 0, &s_shotFp, &s_shotRows,
                                    &s_shotRowBytes, &s_shotTotal);
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = s_shotTotal; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s_shotBuf)));
}

static bool ShouldCaptureNow(float time) {
    if (s_shotPending) return true;
    return s_shotPath[0] && !s_shotDone && s_shotAfter >= 0.0f && time >= s_shotAfter;
}

// 24-bit BMP: no encoder dependency, and every image tool reads it.
static bool WriteShotBmp(const char* path) {
    if (!s_shotBuf) return false;
    uint8_t* src = nullptr;
    D3D12_RANGE readAll = { 0, (SIZE_T)s_shotTotal };
    if (FAILED(s_shotBuf->Map(0, &readAll, (void**)&src))) return false;
    FILE* f = fopen(path, "wb");
    if (!f) { D3D12_RANGE none = { 0, 0 }; s_shotBuf->Unmap(0, &none); return false; }

    const int w = s_shotW, h = s_shotH;
    const int rowRaw = w * 3;
    const int pad = (4 - (rowRaw & 3)) & 3;
    const int rowSz = rowRaw + pad;
    const uint32_t dataSz = (uint32_t)rowSz * h;
    const uint32_t fileSz = 54 + dataSz;
    uint8_t hdr[54] = {};
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &fileSz, 4);
    uint32_t off = 54; memcpy(hdr + 10, &off, 4);
    uint32_t hs = 40;  memcpy(hdr + 14, &hs, 4);
    int32_t wi = w, hi = h; memcpy(hdr + 18, &wi, 4); memcpy(hdr + 22, &hi, 4);
    uint16_t planes = 1, bpp = 24;
    memcpy(hdr + 26, &planes, 2); memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &dataSz, 4);
    fwrite(hdr, 1, 54, f);

    uint8_t* row = (uint8_t*)calloc(1, (size_t)rowSz);
    for (int y = h - 1; y >= 0; y--) {          // BMP rows run bottom-up
        const uint8_t* s = src + s_shotFp.Offset + (size_t)y * s_shotFp.Footprint.RowPitch;
        for (int x = 0; x < w; x++) {           // R8G8B8A8 -> BGR
            row[x * 3 + 0] = s[x * 4 + 2];
            row[x * 3 + 1] = s[x * 4 + 1];
            row[x * 3 + 2] = s[x * 4 + 0];
        }
        fwrite(row, 1, (size_t)rowSz, f);
    }
    free(row);
    fclose(f);
    D3D12_RANGE none = { 0, 0 };
    s_shotBuf->Unmap(0, &none);                 // CPU wrote nothing back
    return true;
}

// ------------------------------------------------------------------ stress UI
// 0 rects 1 rounded 2 circles 3 glyphs 4 clusters 5 overdraw 6 shadows 7 images 8 text
// 9 panels 10 charts 11 stacked 12 static-panels 13 min-images 14 long-lists (real-UI scenes)
static int   s_mode = 1;
static int   s_countExp = 60;       // slider 0..100 -> 1k..2M log scale
static bool  s_animate = true;
static bool  s_onDemand = false, s_idleRecently = false;
static int   s_idleHz = 4;
static bool  s_cacheStress = false, s_cacheRaster = false;
static bool  s_disableGpuUploadHeap = false;
static int   s_markers = -1;
static bool  s_bigQuads = false;
static bool  s_vsync = false;
static bool  s_extraWindows = false;
static bool  s_profiler = true;
static bool  s_bare = false;           // scene only: none of the demo's own windows
static bool  s_opaqueWindows = false;  // theme default is a 96%-opaque window background
static bool  s_pixelStats = false;     // pixels shaded per window (pipeline-statistics queries)
static bool  s_childDemo = false;
// Per-frame timestamp queries + resolve. Only useful while the profiler is up.
static bool  s_gpuZones = true;
static bool  s_perWindowGpuZones = true;

// ---- full-resolution image stress -----------------------------------------
static const int kImageStressCount = 50;
static ImageHandle s_imageStress[kImageStressCount];
static int   s_imageLoadedCount = 0;
static bool  s_imageLoadAttempted = false;
static Vec2  s_imageNaturalSize = {};
static float s_imageLoadMs = 0.0f;
static float s_targetFps = 0.0f;     // 0 = uncapped (the image stress default)
static bool  s_imageTestOnly = false;
static char  s_imagePath[1024] =
    "C:\\Program Files (x86)\\Steam\\steamapps\\common\\Rust\\Bundles\\items\\clone.hemp.png";
static char  s_imageLoadError[256] = {};

// ---- text stress -----------------------------------------------------------
// Mode 3 (glyph storm) measures raw glyph throughput: one ~200-character row
// string, re-drawn. That is the best case the text path ever sees. This mode
// measures what a UI actually does -- thousands of SHORT independent strings --
// so the per-call cost (font resolve, pen setup, the loop never reaching steady
// state) is paid at UI frequency instead of being amortized over a long line.
static bool  s_textWrapped = false;   // route through DrawTextOpt: measure + word wrap + clip
static bool  s_textAltFont = false;   // runtime-loaded font: its own atlas page => its own texture slot
static FontHandle s_textFont;
static bool  s_textFontTried = false;
static char  s_textFontError[128] = {};

// Plausible UI/console content: mixed case, digits and punctuation, so the
// kerning table and the non-ASCII-free parts of the walk are actually hit.
static const char* const kTextLines[] = {
    "prim32::Context   32 B/prim   ring 64 MB   slot 2/3",
    "[12:04:19.331] swapchain resized to 1680x945 (flip-discard)",
    "src/backends/prim32_dx12.cpp:735  FlushTextureUpdates(cmd)",
    "glyph atlas page 0   512x512 R8   penX=214 penY=196 shelf=17",
    "DrawInstanced(4, 95635, 0, 0)   1 range   0.243 ms GPU",
    "warning: prim buffer 91.4% full -- raise maxPrims",
    "kerning: 1284 pairs, 95x95 ASCII table, 0 binary searches",
    "Segoe UI 17px   ascent 16   descent 5   lineHeight 22",
    "D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE <- COPY_DEST",
    "cache \"stress cache\" v7 baked: 95,635 prims -> 2.92 MB VRAM",
    "PollWin32Input: mouse (1204, 617) wheel 0.0 dt 0.412 ms",
    "EndFrame: 6 ranges, z-sorted, 98,798 prims total",
    "font mem: OK (consola.ttf bytes, 15px) rasterizer=GDI",
    "[12:04:19.774] image \"clone.hemp.png\" 512x512 -> slot 12",
    "assert(sizeof(Prim) == 32) passed at prim32.h:72",
    "budget governor off | cpu 1.00% | gpu 1.00% | period 0.00 ms",
    "NonUniformResourceIndex(meta.y) -- atlas page != slot 0",
    "vram 81.1 / 11347.0 MB | shared 219.8 / 15157.0 MB",
    "hot: DrawTextAtlas 8.83 ms (97.2% of frame) @ 1,668,293 glyphs",
    "F10 dump | F11 fullscreen | ESC quit",
};
static const int kTextLineCount = (int)(sizeof(kTextLines) / sizeof(kTextLines[0]));

// ---- profile logging -------------------------------------------------------
// F10 writes a dump at any time. For scripted / A-B runs the command line can
// warm up for N seconds, write the dump, and quit -- so two builds can be
// compared from files instead of by eye. See ParseArgs().
static char  s_dumpPath[260] = "prim32_profile.txt";
static bool  s_dumpAppend = false;
static char  s_runLabel[128] = "";
static float s_dumpAfter = 0.0f;    // 0 = never (F10 only)
static float s_exitAfter = 0.0f;    // 0 = run until closed
static bool  s_dumped = false;
// Latest "res ... | prims ..." banner, shared by the profiler window and dumps.
static char  s_extraInfo[512] = "";

static void WriteDump() {
    char info[sizeof(s_extraInfo) + sizeof(s_runLabel) + 64];
    snprintf(info, sizeof(info), "%s%s%s%s\nframe slots %u | latency %d",
             s_runLabel[0] ? "run: " : "", s_runLabel, s_runLabel[0] ? "\n" : "",
             s_extraInfo, g_frameCount, s_latency);
    p32prof::DumpToFile(s_dumpPath, info, s_dumpAppend);
}

// ---- efficiency governor: highest fps that fits in a CPU/GPU budget ----
static bool  s_budget = false;
static float s_budgetCpu = 1.0f;    // % of the whole machine (Task-Manager style)
static float s_budgetGpu = 1.0f;    // % of the GPU (timestamp busy / frame period)
static float s_trimCpu = 1.0f, s_trimGpu = 1.0f;   // feedback correction
static float s_lastSleepMs = 0, s_lastWaitMs = 0;
static float s_activeMs = 0.5f;     // EMA of real CPU work per frame (wall - waits)
static float s_gpuCostMs = 0.2f;    // EMA of GPU work per frame (zone total)
static float s_periodMs = 0;        // governed frame period

static inline float ClampF(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// avg ms of a top-level CPU scope, from the profiler's window stats
static float CpuScopeAvg(const char* name) {
    for (int i = p32prof::NodeFirstChild(0); i != -1; i = p32prof::NodeNextSibling(i)) {
        const p32prof::NodeView& v = p32prof::NodeGet(i);
        if (!strcmp(v.name, name)) return v.avgMs;
    }
    return 0.0f;
}

// Which wall are we on? Computed from measured splits so the answer is
// always in front of you instead of needing dump forensics.
static const char* BottleneckVerdict() {
    if (s_onDemand && s_idleRecently) return "on-demand (idle by design)";
    float frame = p32prof::FrameAvgMs();
    if (frame < 0.01f) return "warming up";
    p32prof::ZoneStats zs;
    float gpu = 0;
    if (p32prof::GetGpuZoneWindow("UI pass", &zs)) gpu += zs.avgMs;
    if (p32prof::GetGpuZoneWindow("Clear+Barrier", &zs)) gpu += zs.avgMs;
    float build = CpuScopeAvg("BuildUI");
    float wait  = CpuScopeAvg("WaitFrameFence") + CpuScopeAvg("WaitSwapchain");
    float pres  = CpuScopeAvg("Present");
    if (s_budget)               return "budget governor (sleeping by design)";
    if (s_targetFps > 0.0f && s_lastSleepMs > 0.01f)
                                return "target FPS cap (sleeping by design)";
    if (s_vsync)                return "vsync (waiting for vblank by design)";
    if (gpu > 0.6f * frame)     return "GPU raster/fill -- caching can't help; fewer/smaller prims or lower res";
    if (build > 0.5f * frame)   return "CPU emit/build -- caching and SIMD emit help here";
    if (wait + pres > 0.4f * frame && gpu < 0.4f * frame)
                                return "present pacing (windowed compositor) -- try F11 fullscreen";
    return "mixed / idle";
}

// Feed-forward from measured per-frame cost + slow feedback against the
// process-wide measured usage (GetProcessTimes / PDH GPU engines).
static void UpdateBudgetPeriod() {
    // reset the controller whenever the budgets change (no stale state)
    static float pbc = -1, pbg = -1;
    if (pbc != s_budgetCpu || pbg != s_budgetGpu) {
        pbc = s_budgetCpu; pbg = s_budgetGpu;
        s_trimCpu = 1.0f; s_trimGpu = 1.0f;
    }
    const p32prof::ProcStats& ps = p32prof::GetProcStats();
    float gpuMs = p32prof::GetGpuBusyMs();
    if (gpuMs > 0.0f) s_gpuCostMs += (gpuMs - s_gpuCostMs) * 0.3f;

    // Prefer windowed min of root zones so idle downclocks do not explode period.
    float gpuMinMs = 0;
    const p32prof::GpuZone* z; int zn = p32prof::GetGpuZones(&z);
    for (int i = 0; i < zn; i++) {
        if (z[i].depth != 0) continue;
        p32prof::ZoneStats zs;
        if (p32prof::GetGpuZoneWindow(z[i].name, &zs) && zs.minMs > 0)
            gpuMinMs += zs.minMs;
    }

    int cores = ps.cores > 0 ? ps.cores : 1;
    // period = cost / budget: 0.9 ms work at 1% budget => 90 ms frames (~11 fps),
    // wall-clock GPU duty ~1% (what Task Manager used to show when "idle").
    float gpuCost = gpuMinMs > 0.01f ? gpuMinMs : s_gpuCostMs;
    if (gpuCost < 0.05f) gpuCost = 0.05f;
    float pGpu = gpuCost / (s_budgetGpu * 0.01f);
    // CPU: feed-forward + small clamped trim vs measured process usage
    // (covers driver threads etc.). Deadband stops integrator windup.
    if (ps.cpuTotalPct > 0.001f) {
        float r = ps.cpuTotalPct / s_budgetCpu;
        if      (r > 1.15f) s_trimCpu = ClampF(s_trimCpu * 1.01f,  0.7f, 2.5f);
        else if (r < 0.85f) s_trimCpu = ClampF(s_trimCpu * 0.995f, 0.7f, 2.5f);
    }
    float pCpu = s_activeMs / (s_budgetCpu * 0.01f * cores) * s_trimCpu;
    s_periodMs = ClampF(pGpu > pCpu ? pGpu : pCpu, 0.0f, 500.0f);
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

struct FrameCap {
    HANDLE timer = nullptr;
    LONGLONG lastDeadline = 0, lastPeriod = 0;
    ~FrameCap() { if (timer) CloseHandle(timer); }
};

// Pace to the schedule, not to "one period from the end of rendering".
// A late frame has already spent its budget waiting or working. Return now
// and start a fresh schedule; don't add another period or burst to catch up.
static void PaceFrame(FrameCap& cap, LONGLONG frameStart, LONGLONG frequency, bool fixedRate) {
    const LONGLONG period = (LONGLONG)(frequency * ((double)s_periodMs / 1000.0) + 0.5);
    // Budget periods adapt every frame; only a continuous fixed cap has a phase to keep.
    const LONGLONG due = (fixedRate && cap.lastDeadline && period == cap.lastPeriod
                           ? cap.lastDeadline : frameStart) + period;
    cap.lastPeriod = fixedRate ? period : 0;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart >= due) {
        cap.lastDeadline = now.QuadPart;
        s_lastSleepMs = 0;
        return;
    }
    const LONGLONG start = now.QuadPart;
    if (!cap.timer) {
        cap.timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                           TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (!cap.timer) cap.timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    // Block for the bulk of the interval. The final precision wait is bounded
    // by 0.4 ms and by 1/64 of a period, including at high target rates.
    const LONGLONG tail = fixedRate ? ((period / 64 < frequency / 2500) ? period / 64 : frequency / 2500) : 0;
    do {
        const LONGLONG left = due - now.QuadPart;
        if (left > tail) {
            LARGE_INTEGER relative;
            relative.QuadPart = -(LONGLONG)((double)(left - tail) * 1e7 / frequency + 1);
            if (!cap.timer || !SetWaitableTimer(cap.timer, &relative, 0, nullptr, nullptr, FALSE) ||
                WaitForSingleObject(cap.timer, INFINITE) != WAIT_OBJECT_0)
                Sleep((DWORD)ceil((double)left * 1000.0 / frequency));
        } else {
            YieldProcessor();
        }
        QueryPerformanceCounter(&now);
    } while (now.QuadPart < due);
    // Ordinary wake jitter must not accumulate, but a full lost period cannot
    // be recovered without producing a short catch-up frame.
    cap.lastDeadline = now.QuadPart - due >= period ? now.QuadPart : due;
    s_lastSleepMs = (float)((now.QuadPart - start) * 1000.0 / frequency);
}

static uint32_t StressCount() {
    static int previousExp = -1;
    static uint32_t count = 0;
    if (previousExp != s_countExp) {
        // Preserve the original float division and double pow on a cache miss.
        float t = s_countExp / 100.0f;
        count = (uint32_t)(1000.0 * pow(2000.0, (double)t));
        previousExp = s_countExp;
    }
    return count;
}

static inline uint32_t Hash32(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x;
}

static void LoadImageStress() {
    if (s_imageLoadAttempted) return;
    s_imageLoadAttempted = true;
    LARGE_INTEGER qpf, begin, end;
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&begin);
    for (int i = 0; i < kImageStressCount; i++) {
        ImageHandle image = LoadImageFromFile(s_imagePath);
        if (!IsValid(image)) {
            snprintf(s_imageLoadError, sizeof(s_imageLoadError),
                     "copy %d: %s", i + 1, GetLastResourceError());
            break;
        }
        s_imageStress[s_imageLoadedCount++] = image;
    }
    QueryPerformanceCounter(&end);
    s_imageLoadMs = (float)((end.QuadPart - begin.QuadPart) * 1000.0 /
                            (double)qpf.QuadPart);
    if (s_imageLoadedCount > 0)
        s_imageNaturalSize = GetImageSize(s_imageStress[0]);
}

static void BuildImageStress(Context* c, float time) {
    P32PROF_SCOPE("emit 50 images");
    LoadImageStress();
    if (!s_imageLoadedCount) return;

    // Keep every image independently visible at once. The 512x512 sources
    // remain resident at full quality; only their destination rectangles are
    // small. One sprite per horizontal lane prevents overlap or hiding.
    const float cellH = (float)g_height / kImageStressCount;
    float drawSize = cellH * 0.76f;
    if (drawSize > 28.0f) drawSize = 28.0f;
    if (drawSize < 6.0f) drawSize = 6.0f;
    const float travel = (float)g_width - drawSize;
    const float t = s_animate ? time : 0.0f;
    DrawList draw = { c };
    for (int i = 0; i < s_imageLoadedCount; i++) {
        const float phase = i * 0.731f;
        const float speed = 1100.0f + (i % 13) * 97.0f; // pixels per second
        const float start = (i * 0.61803398875f - floorf(i * 0.61803398875f)) * travel;
        const float x = travel > 0.0f ? fmodf(start + t * speed, travel) : 0.0f;
        const float y = i * cellH + (cellH - drawSize) * 0.5f;
        const uint8_t r = (uint8_t)(160.0f + 95.0f * sinf(t * 1.13f + phase));
        const uint8_t g = (uint8_t)(160.0f + 95.0f * sinf(t * 1.31f + phase + 2.094f));
        const uint8_t b = (uint8_t)(160.0f + 95.0f * sinf(t * 1.47f + phase + 4.189f));
        draw.Image(s_imageStress[i], prim32::Rect{ x, y, drawSize, drawSize }, COL32(r, g, b, 210));
    }
}

// Columns of short strings, scrolling, redrawn until the requested glyph count
// is reached. The count slider means the same thing as in every other mode:
// primitives emitted, so mode 8 sits directly next to modes 0-6 in a dump.
static void BuildTextStress(Context* c, float time) {
    P32PROF_SCOPE("emit text");
    const uint32_t n = StressCount();
    const float W = (float)g_width, H = (float)g_height;

    FontHandle font = InvalidFontHandle;
    if (s_textAltFont) {
        if (!s_textFontTried) {                      // load once, never in the hot path
            s_textFontTried = true;
            s_textFont = LoadFontFromFile("C:\\Windows\\Fonts\\consola.ttf", 16.0f);
            if (!IsValid(s_textFont))
                snprintf(s_textFontError, sizeof(s_textFontError), "%s", GetLastResourceError());
        }
        if (IsValid(s_textFont)) font = s_textFont;
    }

    float lh = GetFontLineHeight(font);
    if (lh < 1.0f) lh = 1.0f;
    const float colW = 480.0f;
    int cols = (int)(W / colW); if (cols < 1) cols = 1;
    const float colStep = W / cols;
    int rowsPerCol = (int)(H / lh) + 2;
    const float scroll = s_animate ? fmodf(time * 40.0f, lh) : 0.0f;

    const uint32_t start = c->primCount;
    DrawList draw = { c };
    int idx = 0;
    // One pass fills the screen once; passes repeat (with a per-pass shift, so
    // the cache-friendly identical-string case is not the only thing measured)
    // until the glyph budget is spent -- same overdraw shape as the glyph storm.
    for (int pass = 0; pass < 8192; pass++) {
        const float jitter = (float)(pass & 7);
        for (int col = 0; col < cols; col++) {
            const float x = col * colStep + 8.0f + jitter;
            for (int row = 0; row < rowsPerCol; row++) {
                const char* line = kTextLines[idx % kTextLineCount];
                idx++;
                const float y = row * lh - scroll;
                uint32_t h = Hash32((uint32_t)idx * 2654435761u);
                Col tc = COL32(150 + (h & 63), 165 + ((h >> 7) & 55), 195 + ((h >> 14) & 60), 255);
                if (s_textWrapped) {
                    // measure + greedy word wrap + clip: the layout path, which
                    // walks the string twice more than a plain draw does
                    TextOptions to;
                    to.color = tc; to.wrapWidth = colW - 24.0f; to.clip = true;
                    draw.Text(font, line, prim32::Rect{ x, y, colW - 16.0f, lh }, to);
                } else if (IsValid(font)) {
                    DrawText(c, font, x, y, tc, line);
                } else {
                    DrawText(c, x, y, tc, line);
                }
                if (c->primCount - start >= n) return;
            }
        }
    }
}

// SIMD grid emitter (modes 0/1/2). Works identically when redirected into a
// cached layer by BeginCache().
static void EmitGrid(Context* c, uint32_t n, float W, float H,
                     const float* wobX, const float* wobY) {
    // rects / rounded / circles — SIMD emit path.
    // Geometry and metadata survive identical inputs; animated rects do not.
    // the inner loop is one SSE2 add + xor and two non-temporal 16-byte
    // streams per primitive, written straight into mapped GPU memory.
    P32PROF_SCOPE("emit grid");
    ReservePrims(c, n);   // bulk AddPrims below: nothing in between makes room
    static bool valid = false, previousBig;
    static uint32_t previousN, previousClip;
    static float previousW, previousH;
    static int previousMode;
    static int cols, rows;
    static float cellW, cellH, sz;
    static uint32_t alpha;

    static __m128  colRect[4096];   // {x0, 0, x1, 0}
    static __m128i colTail[4096];   // {uv0, uv1, colHash(no alpha), meta}
    if (!valid || previousN != n || previousW != W || previousH != H ||
        previousMode != s_mode || previousBig != s_bigQuads || previousClip != c->curClip) {
        cols = (int)ceilf(sqrtf((float)n * (W / H)));
        if (cols < 1) cols = 1;
        if (cols > 4096) cols = 4096;
        rows = (int)((n + cols - 1) / cols);
        cellW = W / cols; cellH = H / (rows > 0 ? rows : 1);
        sz = s_bigQuads ? 150.0f : (cellW < cellH ? cellW : cellH) * 0.9f;
        if (!s_bigQuads && sz > 22) sz = 22;
        if (sz < 0.75f) sz = 0.75f;
        const uint32_t type = s_mode == 0 ? PRIM_RECT : s_mode == 1 ? PRIM_RECT_ROUNDED : PRIM_CIRCLE;
        const uint32_t meta = PackMeta(type, c->curClip, 0);
        const uint32_t uv0 = s_mode == 1 ? PackF16x2(sz * 0.3f, 0.0f) : 0;
        alpha = (s_bigQuads ? 0x5Au : 0xFFu) << 24;
        for (int col = 0; col < cols; col++) {
            uint32_t hc = Hash32((uint32_t)col * 2654435761u) & 0x00FFFFFFu;
            colTail[col] = _mm_setr_epi32((int)uv0, 0, (int)hc, (int)meta);
        }
        previousN = n; previousW = W; previousH = H;
        previousMode = s_mode; previousBig = s_bigQuads; previousClip = c->curClip;
        valid = true;
    }
    {
        P32PROF_SCOPE("column tables");
        for (int col = 0; col < cols; col++) {
            float x = col * cellW + wobX[col & 255];
            colRect[col] = _mm_setr_ps(x, 0.0f, x + sz, 0.0f);
        }
    }

    uint32_t i = 0;
    for (int r = 0; r < rows && i < n; r++) {
        float y = r * cellH + wobY[r & 255];
        __m128 rowRect = _mm_setr_ps(0.0f, y, 0.0f, y + sz);
        uint32_t hr = (Hash32((uint32_t)r * 0x9E3779B9u) & 0x00FFFFFFu) | alpha;
        __m128i rowColor = _mm_slli_si128(_mm_cvtsi32_si128((int)hr), 8);   // lane 2
        uint32_t want = n - i; if (want > (uint32_t)cols) want = (uint32_t)cols;
        Prim* p = AddPrims(c, want);
        if (!p) break;
        for (uint32_t col = 0; col < want; col++, p++) {
            _mm_stream_si128((__m128i*)p,     _mm_castps_si128(_mm_add_ps(colRect[col], rowRect)));
            _mm_stream_si128((__m128i*)p + 1, _mm_xor_si128(colTail[col], rowColor));
        }
        i += want;
    }
}

// ---- real-UI scenes (modes 9-14) -------------------------------------------
// The stress modes measure raw primitive throughput. These measure what an
// application's UI costs instead: window chrome, borders, shadows, labels,
// scroll regions, diagonal lines, stacked windows and minified images. Every
// scene is a pure function of `time` (fully static with --no-animate), so two
// builds can be compared from their dumps.
static const char* const kSceneNames[] = { "panels", "charts", "stacked", "static-panels", "min-images", "long-lists" };
static const char* SceneName() { return s_mode >= 9 && s_mode <= 14 ? kSceneNames[s_mode - 9] : "-"; }

struct PanelState { bool checks[4]; float f[2]; int i; };
static PanelState s_panelState[32];

// One screenful of ordinary widgets. `t` only feeds the values shown.
static void PanelContent(int idx, float t, int repeats) {
    PanelState& ps = s_panelState[idx & 31];
    PushID(idx);
    for (int r = 0; r < repeats; r++) {
        PushID(r);
        Button("Apply"); SameLine(); Button("Revert"); SameLine(); Button("Export");
        Button("Start"); SameLine(); Button("Stop");   SameLine(); Button("Reset view");
        Checkbox("Enabled", &ps.checks[0]); SameLine(); Checkbox("Visible", &ps.checks[1]);
        Checkbox("Locked", &ps.checks[2]);  SameLine(); Checkbox("Pinned", &ps.checks[3]);
        SliderFloat("Strength", &ps.f[0], 0.0f, 1.0f);
        SliderFloat("Radius", &ps.f[1], 0.0f, 64.0f, "%.1f px");
        SliderInt("Samples", &ps.i, 0, 64);
        ProgressBar(fmodf(0.37f + idx * 0.11f + t * 0.1f, 1.0f));
        Text("Status:"); SameLine(); Text("ready"); SameLine(); Text("queue"); SameLine(); Text("idle");
        TextF("frame %.3f ms", 4.0f + sinf(t * 1.3f + idx) * 2.0f);
        SameLine(); TextF("load %d%%", (int)(50.0f + 40.0f * sinf(t + idx * 0.7f)));
        TextF("items %d / %d", 128 + (int)(t * 10.0f) % 64, 4096);
        SameLine(); TextF("mem %.1f MB", 96.0f + idx + cosf(t) * 3.0f);
        PopID();
    }
    if (BeginChild("log", { 340, 70 }, CF_Border)) {
        for (int k = 0; k < 6; k++) TextF("[%02d] event %d ok", k, idx * 10 + k);
        EndChild();
    }
    PopID();
}

static bool s_imageMips = false;     // InitDesc::imageMips
static bool s_listClipper = false;   // scene 14: skip hidden rows in the app (BeginListClip)

static void BuildScene(Context* c, float time) {
    const float t = s_animate ? time : 0.0f;
    const float W = (float)g_width, H = (float)g_height;
    const uint32_t fixed = WF_NoBringToFront | WF_NoMove;
    char name[32];
    switch (s_mode) {
    case 9: {   // overlapping panels: chrome, borders, shadows, widget labels
        P32PROF_SCOPE("scene panels");
        const float ww = 380.0f, wh = 420.0f;       // < 180000 px^2: the soft shadow is drawn
        for (int i = 0; i < 24; i++) {
            snprintf(name, sizeof(name), "Panel %02d##sp%d", i, i);
            SetNextWindowPos({ (i % 6) * (W - ww) / 5.0f, (i / 6) * (H - wh) / 3.0f }, true);
            SetNextWindowSize({ ww, wh });
            if (Begin(name, fixed)) PanelContent(i, t, 1);
            End();
        }
    } break;
    case 10: {  // plots: short chart segments plus long diagonal connectors
        P32PROF_SCOPE("scene charts");
        DrawList* draw = GetDrawList();
        for (int i = 0; i < 6; i++) {
            snprintf(name, sizeof(name), "Chart %d##sc%d", i, i);
            SetNextWindowPos({ 20.0f + (i % 3) * 550.0f, 20.0f + (i / 3) * 460.0f }, true);
            SetNextWindowSize({ 520.0f, 400.0f });
            if (Begin(name, fixed | WF_NoShadow)) {
                const Vec2 p = GetCursorScreenPos();
                const float pw = 500.0f, ph = 350.0f;
                Dummy({ pw, ph });
                draw->Rect(prim32::Rect{ p.x, p.y, pw, ph }, c->style.colors[ZC_Border], 1.0f);
                for (int gi = 1; gi < 11; gi++) {
                    const float gy = p.y + ph * gi / 11.0f, gx = p.x + pw * gi / 11.0f;
                    draw->Line({ p.x, gy }, { p.x + pw, gy }, COL32(60, 66, 80, 160), 1.0f);
                    draw->Line({ gx, p.y }, { gx, p.y + ph }, COL32(60, 66, 80, 160), 1.0f);
                }
                // A typical series: many short segments, whose bounding boxes are already tight.
                for (int s = 0; s < 4; s++) {
                    const Col col = COL32(90 + s * 40, 200 - s * 30, 140 + s * 25, 255);
                    Vec2 prev = { p.x, p.y + ph * 0.5f };
                    for (int k = 1; k <= 128; k++) {
                        const Vec2 cur = { p.x + pw * k / 128.0f,
                            p.y + ph * (0.5f + 0.4f * sinf(k * 0.11f * (s + 1) + t * (0.7f + s * 0.2f) + i)) };
                        draw->Line(prev, cur, col, 1.5f);
                        prev = cur;
                    }
                }
                // Node-graph style connectors: long diagonals, where a bounding-box quad is mostly empty.
                for (int k = 0; k < 24; k++) {
                    const uint32_t h = Hash32((uint32_t)(i * 97 + k) * 2654435761u);
                    const Vec2 a = { p.x + (h & 255) / 255.0f * pw * 0.3f,
                                     p.y + ((h >> 8) & 255) / 255.0f * ph + sinf(t + k) * 6.0f };
                    const Vec2 b = { p.x + pw * (0.7f + ((h >> 16) & 255) / 255.0f * 0.3f),
                                     p.y + (h >> 24) / 255.0f * ph };
                    draw->Line(a, b, COL32(200, 170, 90, 200), 1.5f);
                }
            }
            End();
        }
    } break;
    case 11: {  // eleven panels completely covered by one large window
        P32PROF_SCOPE("scene stacked");
        for (int i = 0; i < 11; i++) {
            snprintf(name, sizeof(name), "Under %02d##st%d", i, i);
            SetNextWindowPos({ 40.0f + (i % 4) * 395.0f, 30.0f + (i / 4) * 230.0f }, true);
            SetNextWindowSize({ 380.0f, 420.0f });
            if (Begin(name, fixed)) PanelContent(i, t, 1);
            End();
        }
        // Created last, so it is on top. Its opaque interior (the rect shrunk by
        // the corner radius) contains every panel above including their shadows.
        SetNextWindowPos({ 10.0f, 5.0f }, true);
        SetNextWindowSize({ 1660.0f, 935.0f });
        if (Begin("Cover##stc", fixed)) PanelContent(11, t, 2);
        End();
    } break;
    case 12: {  // panels whose content never changes, next to one small window that does
        P32PROF_SCOPE("scene static panels");
        for (int i = 0; i < 8; i++) {
            snprintf(name, sizeof(name), "Static %d##ss%d", i, i);
            SetNextWindowPos({ 10.0f + (i % 4) * 418.0f, 10.0f + (i / 4) * 466.0f }, true);
            SetNextWindowSize({ 400.0f, 440.0f });
            if (Begin(name, fixed)) PanelContent(i, 0.0f, 1);
            End();
        }
        SetNextWindowPos({ W - 200.0f, H - 70.0f }, true);
        SetNextWindowSize({ 190.0f, 60.0f });
        if (Begin("Clock##ssc", fixed | WF_NoShadow)) TextF("t = %.2f s", t);
        End();
    } break;
    case 13: {  // large textures drawn small: every sprite samples a 1024x1024 image at 48 px
        P32PROF_SCOPE("scene min images");
        static ImageHandle tex[4];
        static bool made = false;
        if (!made) {
            made = true;
            if (uint32_t* px = (uint32_t*)malloc(1024u * 1024u * 4u)) {
                for (uint32_t k = 0; k < 4; k++) {
                    for (uint32_t y = 0; y < 1024; y++)
                        for (uint32_t x = 0; x < 1024; x++) {
                            const uint32_t h = Hash32((x * 73856093u) ^ (y * 19349663u) ^ (k * 83492791u));
                            const bool checker = (((x >> 3) ^ (y >> 3)) & 1u) != 0;
                            px[y * 1024 + x] = 0xFF000000u | (checker ? h : (h >> 2) & 0x3F3F3Fu);
                        }
                    tex[k] = LoadImageFromRgba(px, 1024, 1024);
                }
                free(px);
            }
        }
        DrawList draw = { c };
        const float s = 48.0f, drift = fmodf(t * 30.0f, s);
        const int cols = (int)(W / s) + 2, rows = (int)(H / s) + 2;
        for (int r = 0; r < rows; r++)
            for (int col = 0; col < cols; col++)
                draw.Image(tex[(r * cols + col) & 3], prim32::Rect{ col * s - drift, r * s - drift, s, s });
    } break;
    case 14: {  // scroll regions holding far more rows than fit
        P32PROF_SCOPE("scene long lists");
        static const char* const words[] = { "idle", "queued", "running", "blocked", "done", "failed", "retry", "paused" };
        for (int i = 0; i < 6; i++) {
            snprintf(name, sizeof(name), "List %d##sl%d", i, i);
            SetNextWindowPos({ 20.0f + (i % 3) * 550.0f, 20.0f + (i / 3) * 460.0f }, true);
            SetNextWindowSize({ 500.0f, 420.0f });
            if (Begin(name, fixed)) {
                if (BeginChild("rows", { 0, 0 }, CF_Border)) {
                    int first = 0, last = 1500;
                    // Without the clipper every row is still formatted and measured
                    // (hidden rows are culled at emit); with it, only visible rows run.
                    if (!s_listClipper || BeginListClip(1500, 0.0f, &first, &last))
                        for (int r = first; r < last; r++)
                            TextF("row %04d  value %.3f  %s", r, r * 0.137f + t, words[(r + i) & 7]);
                    if (s_listClipper) EndListClip();
                    EndChild();
                }
            }
            End();
        }
    } break;
    }
}

static void BuildStress(Context* c, float time) {
    if (s_mode >= 9) {
        BuildScene(c, time);
        return;
    }
    if (s_mode == 7) {
        BuildImageStress(c, time);
        return;
    }
    if (s_mode == 8) {
        BuildTextStress(c, time);
        return;
    }
    const uint32_t n = StressCount();
    const float W = (float)g_width, H = (float)g_height;

    // per-frame wobble table: animation for millions of prims at ~zero CPU cost
    static float wobX[256], wobY[256];
    {
    P32PROF_SCOPE("wobble table");
    if (s_animate)
        for (int i = 0; i < 256; i++) {
            wobX[i] = sinf(time * 1.9f + i * 0.245f) * 9.0f;
            wobY[i] = cosf(time * 2.3f + i * 0.171f) * 7.0f;
        }
    else
        for (int i = 0; i < 256; i++) wobX[i] = wobY[i] = 0.0f;
    }

    if (s_mode == 3) {   // glyph storm
        P32PROF_SCOPE("emit glyphs");
        static const char* line = "Prim32 streams a million glyphs a frame as 32-byte prims. ";
        const int lineLen = (int)strlen(line);
        int perRow = (int)(W / 8.5f); if (perRow < 8) perRow = 8;
        if (perRow > 500) perRow = 500;
        static char row[512];
        for (int i = 0; i < perRow; i++) row[i] = line[i % lineLen];
        row[perRow] = 0;
        int rows = (int)((n + perRow - 1) / perRow);
        float lh = c->font.lineHeight * 0.999f;
        float visRows = H / lh;
        for (int r = 0; r < rows; r++) {
            float y = fmodf(r * lh, visRows * lh) - lh;
            float x = wobX[r & 255] - 12.0f;
            Col col = COL32(120 + (Hash32(r) & 63), 160, 200 + (Hash32(r * 7) & 55), 255);
            DrawText(c, x, y + wobY[(r * 3) & 255] * 0.25f, col, row);
            if ((uint32_t)c->primCount >= n) break;   // approximate cutoff
        }
        return;
    }

    if (s_mode == 4) {   // fake widget clusters: 8 prims each
        P32PROF_SCOPE("emit widget clusters");
        uint32_t clusters = n / 8;
        ReservePrims(c, clusters * 11u);   // the stroke is four edge strips
        float cw = 150, ch = 64;
        int cols = (int)(W / cw); if (cols < 1) cols = 1;
        for (uint32_t i = 0; i < clusters; i++) {
            uint32_t h = Hash32(i);
            float x = (float)(i % cols) * cw + wobX[i & 255] * 0.4f;
            float y = fmodf((float)(i / cols) * ch, H + ch) - ch * 0.5f + wobY[i & 255] * 0.4f;
            DrawRectRounded(c, x, y, x + cw - 8, y + ch - 8, COL32(30, 34, 44, 230), 6, COL32(24, 26, 34, 230));
            DrawRectStroke(c, x, y, x + cw - 8, y + ch - 8, COL32(80, 90, 110, 120), 6, 1);
            DrawRect(c, x + 8, y + 8, x + 8 + (h & 63), y + 14, COL32(90, 140, 220, 255));
            DrawRectRounded(c, x + 8, y + 22, x + cw - 20, y + 34, COL32(50, 56, 70, 255), 3);
            float t = ((h >> 8) & 255) / 255.0f;
            DrawCircle(c, x + 12 + t * (cw - 36), y + 28, 7, COL32(140, 180, 250, 255));
            DrawLine(c, x + 8, y + 44, x + cw - 20, y + 44, COL32(90, 100, 120, 180), 1.5f);
            DrawCircleStroke(c, x + cw - 28, y + 50, 5, COL32(120, 200, 160, 255), 2);
            DrawRect(c, x + 8, y + 48, x + 40, y + 52, COL32(74, 144, 110, 255));
        }
        return;
    }

    if (s_mode == 5) {   // overdraw: big blended gradient rects — pure fill/blend rate
        P32PROF_SCOPE("emit overdraw");
        ReservePrims(c, n);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t h = Hash32(i * 2654435761u);
            float sz = 220.0f + (float)(h & 255);
            float x = (float)(h % (uint32_t)(W + 400.0f)) - 200.0f + wobX[i & 255] * 2.0f;
            float y = (float)((h >> 11) % (uint32_t)(H + 400.0f)) - 200.0f + wobY[i & 255] * 2.0f;
            Col ca = COL32(60 + (h & 127), 80 + ((h >> 7) & 127), 140 + ((h >> 14) & 63), 72);
            Col cb = COL32((h >> 3) & 255, 90, 200, 60);
            DrawRectRounded(c, x, y, x + sz, y + sz * 0.8f, ca, 48.0f, cb);
        }
        return;
    }

    if (s_mode == 6) {   // shadows: 3x-inflated quads + gaussian ALU per pixel
        P32PROF_SCOPE("emit shadows");
        ReservePrims(c, n);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t h = Hash32(i * 0x9E3779B9u);
            float x = (float)(h % (uint32_t)W) + wobX[i & 255];
            float y = (float)((h >> 12) % (uint32_t)H) + wobY[i & 255];
            DrawShadow(c, x, y, x + 110, y + 80, COL32(0, 0, 0, 190), 14.0f, 24.0f);
        }
        return;
    }

    if (s_cacheStress) {
        // Retained path: bake ONCE into a cached layer (VRAM), then draw it
        // every frame for free. Movement is a root-constant offset: zero
        // re-emit, zero streaming, zero rebake.
        P32PROF_SCOPE("cached stress");
        static CachedLayer* cacheL = nullptr;
        static uint64_t bakedKey = ~0ull;
        static const float zeroWob[256] = {};
        uint64_t key = ((uint64_t)s_mode << 52) ^ ((uint64_t)n << 12)
                     ^ ((uint64_t)s_cacheRaster << 63)
                     ^ ((uint64_t)(s_bigQuads ? 1 : 0) << 8)
                     ^ ((uint64_t)g_width << 24) ^ (uint64_t)g_height;
        if (!cacheL) {
            cacheL = CreateCachedLayer(2u * 1024u * 1024u, "stress cache");
        }
        if (cacheL && bakedKey != key) {
            P32PROF_SCOPE("bake (only on change)");
            cacheL->flags = s_cacheRaster ? CACHE_RASTERIZE : CACHE_NONE;
            BeginCache(cacheL);
            if (cacheL->recording) {
                EmitGrid(c, n, W, H, zeroWob, zeroWob);
                EndCache();
                bakedKey = key;
            }
        }
        Vec2 off = s_animate ? Vec2{ wobX[0] * 2.5f, wobY[0] * 2.5f } : Vec2{ 0, 0 };
        DrawCached(cacheL, off);
        return;
    }

    EmitGrid(c, n, W, H, wobX, wobY);
}

// ------------------------------------------------- DrawList / resources demo
// Exercises every load path: font from file, font from memory, image from
// memory (embedded PNG), image from file (missing -> clean error), invalid
// handles, PushFont/PopFont, SetDefaultFont, MeasureText, GetImageSize,
// TextOptions (wrap/align/clip) and tinted/uv-cropped image draws.
static void ShowDrawListDemo(Context* c) {
    static bool loaded = false;
    static FontHandle titleFont, memFont, cjkFont, iconFont;
    static ImageHandle memImg, fileImg;
    static bool useMemDefault = false;
    static char log0[96], log1[96], log2[96];
    if (!loaded) {
        loaded = true;
        titleFont = LoadFontFromFile("C:\\Windows\\Fonts\\arialbd.ttf", 24.0f);
        snprintf(log0, sizeof(log0), "font file:  %s", IsValid(titleFont) ? "OK (arialbd.ttf 24px)" : GetLastResourceError());
        FILE* f = fopen("C:\\Windows\\Fonts\\consola.ttf", "rb");   // read to RAM,
        if (f) {                                                        // load, FREE:
            fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
            void* buf = malloc((size_t)n);
            if (buf && fread(buf, 1, (size_t)n, f) == (size_t)n)        // caller keeps
                memFont = LoadFontFromMemory(buf, (size_t)n, 15.0f);    // ownership
            free(buf);
            fclose(f);
        }
        snprintf(log1, sizeof(log1), "font mem:   %s", IsValid(memFont) ? "OK (consola.ttf bytes, 15px)" : GetLastResourceError());
        memImg = LoadImageFromMemory(kEmbeddedPng, sizeof(kEmbeddedPng));
        // Unicode showcase fonts (stock Windows): CJK + the MDL2 icon font
        cjkFont = LoadFontFromFile("C:\\Windows\\Fonts\\msyh.ttc", 18.0f);      // Microsoft YaHei
        if (!IsValid(cjkFont)) cjkFont = LoadFontFromFile("C:\\Windows\\Fonts\\simsun.ttc", 18.0f);
        iconFont = LoadFontFromFile("C:\\Windows\\Fonts\\segmdl2.ttf", 22.0f);   // Segoe MDL2 Assets (PUA icons)
        fileImg = LoadImageFromFile("assets/logo.png");                 // error-path demo when absent
        snprintf(log2, sizeof(log2), "image file: %s", IsValid(fileImg) ? "OK (assets/logo.png)" : GetLastResourceError());
    }
    SetNextWindowPos({ 24, 640 });
    if (Begin("DrawList showcase##dl", WF_AutoSize)) {
        DrawList* draw = GetDrawList();
        Vec2 p = GetCursorScreenPos();
        Dummy({ 440, 196 });                       // reserve the free-draw area
        float x = p.x, y = p.y;
        draw->Text("draw->Text: default font", { x, y });                       y += 20;
        draw->Text(titleFont, "Explicit title font", { x, y }, COL32(255, 220, 120)); y += 32;
        PushFont(memFont);                          // invalid handles are rejected safely
        draw->Text("PushFont/PopFont: memory-loaded font", { x, y });
        PopFont();                                  y += 26;
        draw->Image(memImg, prim32::Rect{ x, y, 48, 48 });
        draw->Image(memImg, prim32::Rect{ x + 56, y, 48, 48 }, COL32(255, 255, 255, 110));       // tint alpha
        draw->Image(memImg, prim32::Rect{ x + 112, y, 48, 48 }, Vec2{ 0, 0 }, Vec2{ 0.5f, 0.5f });// uv crop
        draw->Image(fileImg, prim32::Rect{ x + 168, y, 48, 48 });   // invalid when absent: debug placeholder / release no-op
        y += 56;
        prim32::Rect box{ x, y, 300, 56 };
        draw->Rect(box, c->style.colors[ZC_Border], 1.0f, 4.0f);
        TextOptions to; to.align = ALIGN_CENTER; to.valign = VALIGN_MIDDLE;
        to.wrapWidth = 288; to.clip = true;
        draw->Text("Wrapped, centered, vertically-aligned and clipped text in a bounds rect via TextOptions.", box, to);

        // ---- Unicode: any script, glyphs rasterize on first use ----
        {
            Vec2 u = GetCursorScreenPos();
            Dummy({ 440, 118 });
            float uy = u.y;
            // Cyrillic through the DEFAULT font (Segoe UI covers it)
            draw->Text("\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82, \xD0\xBC\xD0\xB8\xD1\x80! (Cyrillic, default font)", { u.x, uy });
            uy += 22;
            // Chinese through an explicit CJK font
            if (IsValid(cjkFont))
                draw->Text(cjkFont, "\xE4\xB8\xAD\xE6\x96\x87\xE6\xB8\xB2\xE6\x9F\x93\xE6\xB5\x8B\xE8\xAF\x95 \xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x8C\xE4\xB8\x96\xE7\x95\x8C", { u.x, uy }, COL32(180, 235, 190));
            uy += 26;
            // icon font: PUA codepoints via EncodeUtf8
            if (IsValid(iconFont)) {
                static const uint32_t icons[] = { 0xE700, 0xE706, 0xE713, 0xE734, 0xE77B, 0xE8FB };
                float ix = u.x;
                for (uint32_t ic : icons) {
                    char b[5];
                    EncodeUtf8(ic, b);
                    draw->Text(iconFont, b, { ix, uy }, COL32(140, 200, 255));
                    ix += 34;
                }
                draw->Text("<- Segoe MDL2 icons (PUA)", { ix + 8, uy + 4 });
            }
            uy += 34;
            // CJK word wrap (breaks between ideographs)
            if (IsValid(cjkFont)) {
                prim32::Rect ubox{ u.x, uy, 200, 30 };
                TextOptions uo; uo.wrapWidth = 192; uo.clip = true;
                draw->Text(cjkFont, "\xE8\xBF\x99\xE6\xAE\xB5\xE4\xB8\xAD\xE6\x96\x87\xE6\x96\x87\xE6\x9C\xAC\xE4\xBC\x9A\xE8\x87\xAA\xE5\x8A\xA8\xE6\x8D\xA2\xE8\xA1\x8C", ubox, uo);
            }
        }

        Vec2 m = MeasureText("MeasureText sample");
        Vec2 isz = GetImageSize(memImg);
        TextF("MeasureText: %.0f x %.0f | GetImageSize: %.0f x %.0f", m.x, m.y, isz.x, isz.y);
        Text(log0); Text(log1); Text(log2);
        if (Checkbox("SetDefaultFont(memory font)##dfont", &useMemDefault))
            SetDefaultFont(useMemDefault ? memFont : InvalidFontHandle);   // Invalid = built-in
        ResourceStats rs = GetResourceStats();
        TextF("resources: %u images, %u fonts | %.2f MB tex, %.2f MB atlases",
              rs.images, rs.fonts, rs.textureBytes / 1048576.0, rs.atlasBytes / 1048576.0);
    }
    End();
}

// ---------------------------------------------------------- child scroll demo
static void ShowChildDemo() {
    SetNextWindowPos({ 500, 640 });
    if (Begin("Child regions##child", WF_AutoSize)) {
        Text("Wheel over the log to scroll it.");
        if (BeginChild("Event log", { 360, 150 }, CF_Border)) {
            for (int i = 0; i < 40; i++)
                TextF("event %02d: persistent child scroll state", i + 1);
            EndChild();
        }
    }
    End();
}

// -------------------------------------------------------------------- main UI
static void FinishBanner(const prim32_dx12::BackendInfo& backend) {
    size_t used = strlen(s_extraInfo);
    snprintf(s_extraInfo + used, sizeof(s_extraInfo) - used,
             "\nring %s | raster %s | on-demand %s | scene %s | opaque %s | pixelstats %s\nbound by: %s",
             backend.gpuUploadHeap ? "vram" : "sysmem", s_cacheRaster ? "on" : "off",
             s_onDemand ? "on" : "off", SceneName(), s_opaqueWindows ? "on" : "off",
             s_pixelStats ? "on" : "off", BottleneckVerdict());
}

// "res ... | prims ..." for the current mode; FinishBanner appends the rest.
static void ComposeBanner() {
    Stats stp = GetStats();
    const auto gpu = prim32_dx12::GetGpuStats();
    if (s_mode == 7) {
        snprintf(s_extraInfo, sizeof(s_extraInfo),
                 "res %dx%d | prims %u | draws %u | streamed %.1f MB/frame | image stress %d/%d @ %.0fx%.0f"
                 " | target %.0f fps | vsync %s",
                 g_width, g_height, stp.prims, gpu.drawCalls,
                 gpu.bytesStreamed / 1048576.0,
                 s_imageLoadedCount, kImageStressCount,
                 s_imageNaturalSize.x, s_imageNaturalSize.y,
                 s_targetFps, s_vsync ? "on" : "off");
    } else if (s_mode == 8) {
        snprintf(s_extraInfo, sizeof(s_extraInfo),
                 "res %dx%d | prims %u | draws %u | streamed %.1f MB/frame | vsync %s | text stress x %u glyphs"
                 " | %s | font %s",
                 g_width, g_height, stp.prims, gpu.drawCalls,
                 gpu.bytesStreamed / 1048576.0,
                 s_vsync ? "on" : "off", StressCount(),
                 s_textWrapped ? "wrap+measure (DrawTextOpt)" : "plain DrawText",
                 s_textAltFont && IsValid(s_textFont) ? "loaded (own atlas page)" : "built-in (slot 0)");
    } else {
        snprintf(s_extraInfo, sizeof(s_extraInfo),
                 "res %dx%d | prims %u | draws %u | streamed %.1f MB/frame | vsync %s | stress mode %d x %u"
                 " | budget %s (cpu %.2f%%, gpu %.2f%%, period %.2f ms)",
                 g_width, g_height, stp.prims, gpu.drawCalls,
                 gpu.bytesStreamed / 1048576.0,
                 s_vsync ? "on" : "off", s_mode, StressCount(),
                 s_budget ? "ON" : "off", s_budgetCpu, s_budgetGpu, s_periodMs);
    }
}

static void BuildUI(Context* c, float time, float fps, float frameMs) {
    {   P32PROF_SCOPE("Stress payload");
        BuildStress(c, time);
    }
    const auto backend = prim32_dx12::GetBackendInfo();
    if (s_bare || s_imageTestOnly) {   // scene only: leave the benchmark UI out of the measurement
        ComposeBanner();
        FinishBanner(backend);
        return;
    }
    P32PROF_SCOPE("Windows");

    Stats st = GetStats();
    prim32_dx12::GpuStats gst = prim32_dx12::GetGpuStats();

    SetNextWindowPos({ 24, 24 });
    if (Begin("Prim32 Benchmark##main", WF_AutoSize)) {
        TextF("%.0f FPS   (%.3f ms)", fps, frameMs);
        TextColored(COL32(140, 200, 160, 255), "GPU pass");
        SameLine(); TextF("%.3f ms", gst.gpuMs);
        TextColored(COL32(140, 170, 220, 255), "CPU build");
        SameLine(); TextF("%.3f ms", st.buildMs);
        TextF("%u prims   %u draws   %.1f MB/frame",
              st.prims, gst.drawCalls, gst.bytesStreamed / (1024.0 * 1024.0));
        TextF("ring: %s | raster caches %u / %.1f MB | staging %.1f MB",
              backend.gpuUploadHeap ? "VRAM (GPU upload heap)" : "system RAM (upload heap)",
              backend.rasterCaches, backend.rasterCacheBytes / 1048576.0, backend.stagingBytes / 1048576.0);
        TextColored(COL32(255, 200, 120, 255), "bound by:");
        SameLine(); TextF("%s", BottleneckVerdict());
        if (st.overflow) TextColored(COL32(255, 90, 90, 255), "PRIM BUFFER FULL — raise maxPrims");
        Separator();

        TextColored(COL32(140, 146, 158, 255), "Stress payload");
        if (s_mode == 7) {
            TextF("images: %d / %d | native size: %.0f x %.0f",
                  s_imageLoadedCount, kImageStressCount,
                  s_imageNaturalSize.x, s_imageNaturalSize.y);
            TextF("load time: %.1f ms | full RGBA source: %.1f MiB",
                  s_imageLoadMs,
                  s_imageLoadedCount * s_imageNaturalSize.x * s_imageNaturalSize.y * 4.0f / 1048576.0f);
            if (s_imageLoadError[0])
                TextColored(COL32(255, 90, 90, 255), s_imageLoadError);
        } else {
            SliderInt("count 1k..2M (log)##cnt", &s_countExp, 0, 100);
            TextF("primitives: %u", StressCount());
        }
        if (Button("Rects##m0"))   { s_mode = 0; } SameLine();
        if (Button("Rounded##m1")) { s_mode = 1; } SameLine();
        if (Button("Circles##m2")) { s_mode = 2; }
        if (Button("Glyphs##m3"))  { s_mode = 3; } SameLine();
        if (Button("Widgets##m4")) { s_mode = 4; } SameLine();
        if (Button("Overdraw##m5")){ s_mode = 5; } SameLine();
        if (Button("Shadows##m6")) { s_mode = 6; }
        if (Button("Images x50##m7")) { s_mode = 7; } SameLine();
        if (Button("Text##m8")) { s_mode = 8; }
        if (Button("Panels##m9"))  { s_mode = 9; }  SameLine();
        if (Button("Charts##m10")) { s_mode = 10; } SameLine();
        if (Button("Stacked##m11")){ s_mode = 11; } SameLine();
        if (Button("Static##m12")) { s_mode = 12; }
        if (Button("Min images##m13")) { s_mode = 13; } SameLine();
        if (Button("Long lists##m14")) { s_mode = 14; }
        Checkbox("animate##an", &s_animate);
        if (s_mode == 8) {
            SameLine(); Checkbox("wrap+measure (DrawTextOpt)##tw", &s_textWrapped);
            SameLine(); Checkbox("loaded font (own atlas page)##tf", &s_textAltFont);
            Text("short strings through the public text API -- what a UI actually emits");
            if (s_textAltFont && s_textFontError[0])
                TextColored(COL32(255, 90, 90, 255), s_textFontError);
        } else if (s_mode == 7) {
            int target = (int)(s_targetFps + 0.5f);
            SameLine();
            if (SliderInt("target fps (0=uncapped)##imagefps", &target, 0, 240))
                s_targetFps = (float)target;
            Text("50 full-quality textures, all visible as small fast sprites; position + pixels animate");
        } else {
            SameLine(); Checkbox("cache stress (bake once, move free)##cs", &s_cacheStress);
            SameLine(); Checkbox("rasterize cache (1 textured quad)##rc", &s_cacheRaster);
            Checkbox("big alpha quads (fill-bound)##bq", &s_bigQuads);
        }
        Checkbox("vsync##vs", &s_vsync);
        SameLine(); Checkbox("extra windows##xw", &s_extraWindows);
        Checkbox("on-demand (render only on input/animation)##od", &s_onDemand);
        Checkbox("profiler##pf", &s_profiler);
        SameLine(); Checkbox("per-window GPU zones##pgz", &s_perWindowGpuZones);
        Checkbox("pixel stats (pixels shaded per window)##px", &s_pixelStats);
        Separator();

        TextColored(COL32(140, 146, 158, 255), "Efficiency budget (max fps within a usage cap)");
        Checkbox("limit CPU/GPU usage##eff", &s_budget);
        if (s_budget) {
            p32prof::ProcStats eps = p32prof::GetProcStats();
            SliderFloat("CPU %% of machine##bc", &s_budgetCpu, 0.25f, 25.0f, "%.2f%%");
            SliderFloat("GPU %%##bg", &s_budgetGpu, 0.25f, 25.0f, "%.2f%%");
            float gfps = s_periodMs > 0.01f ? 1000.0f / s_periodMs : 0.0f;
            TextF("fits in budget: %.1f fps  (period %.2f ms, sleep %.2f ms)", gfps, s_periodMs, s_lastSleepMs);
            TextF("frame cost: CPU %.3f ms | GPU %.3f ms", s_activeMs, s_gpuCostMs);
            TextF("measured: CPU %.2f%% of machine | GPU busy %.2f%% of frame",
                  eps.cpuTotalPct, p32prof::GetGpuBusyPctOfFrame());
            TextColored(COL32(140, 146, 158, 255), "note: at low duty the GPU downclocks, so ms/frame rises");
        }
        Checkbox("child scroll demo##chd", &s_childDemo);
        Separator();

        TextColored(COL32(140, 146, 158, 255), "Widget sanity check");
        static bool cb = true; static float f1 = 0.42f; static int i1 = 7;
        static float prog = 0.0f; prog = fmodf(time * 0.2f, 1.0f);
        Checkbox("works##cb", &cb);
        SliderFloat("float##sf", &f1, 0.0f, 1.0f);
        SliderInt("int##si", &i1, 0, 20);
        ProgressBar(prog);
        if (Button("Click me##bt")) cb = !cb;
        SameLine(); TextF("buffer use: %.1f%%", 100.0f * st.prims / (float)(c->primCap ? c->primCap : 1));
    }
    End();

    if (s_extraWindows) {
        for (int w = 0; w < 6; w++) {
            char name[32]; snprintf(name, 32, "Window %d##xw%d", w, w);
            SetNextWindowPos({ 500.0f + w * 90.0f, 120.0f + w * 70.0f });
            if (Begin(name, WF_AutoSize)) {
                TextF("draggable, z-ordered");
                static float v[6];
                SliderFloat("v##s", &v[w], 0, 1);
                ProgressBar(fmodf(time * (0.1f + w * 0.07f), 1.0f), { 160, 0 });
            }
            End();
        }
    }

    if (!s_imageTestOnly) {
        P32PROF_SCOPE("DrawList demo");
        ShowDrawListDemo(c);
    }
    if (s_childDemo) ShowChildDemo();

    {   // foreground layer: arbitrary drawing above ALL windows
        BeginLayer(LAYER_FOREGROUND);
        Vec2 m = c->io.mousePos;
        Col cc = COL32(255, 220, 120, 150);
        DrawCircleStroke(c, m.x, m.y, 13.0f, cc, 1.5f);
        DrawLine(c, m.x - 22, m.y, m.x - 6, m.y, cc, 1.5f);
        DrawLine(c, m.x + 6, m.y, m.x + 22, m.y, cc, 1.5f);
        DrawLine(c, m.x, m.y - 22, m.x, m.y - 6, cc, 1.5f);
        DrawLine(c, m.x, m.y + 6, m.x, m.y + 22, cc, 1.5f);
        EndLayer();
    }

    {   P32PROF_SCOPE("Profiler window");
        ComposeBanner();
        FinishBanner(backend);
        p32prof::ShowProfiler(c, &s_profiler, s_extraInfo);
    }

    // topmost overlay
    SetNextWindowPos({ (float)g_width - 190.0f, 16.0f }, true);
    if (Begin("overlay##hud", WF_NoTitleBar | WF_AutoSize | WF_Topmost | WF_NoMove)) {
        TextColored(COL32(255, 220, 120, 255), "Prim32");
        TextF("%.0f fps", fps);
        if (s_mode == 7)      TextF("%d images @ %.0f", s_imageLoadedCount, s_targetFps);
        else if (s_mode == 8) TextF("%.2fM glyphs", GetStats().prims / 1000000.0f);
        else                  TextF("%.2fM prims", GetStats().prims / 1000000.0f);
    }
    End();
}

// ------------------------------------------------------------------- win proc
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) Resize(LOWORD(lp), HIWORD(lp));
        g_occluded = wp == SIZE_MINIMIZED;
        return 0;
    case WM_MOUSEWHEEL:
        g_mouseWheel += GET_WHEEL_DELTA_WPARAM(wp) / 120.0f;
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_F9) { s_shotPending = true; s_shotDone = false; }
        if (wp == VK_F10) WriteDump();
        if (wp == VK_F11) {
            static WINDOWPLACEMENT wpPrev = { sizeof(wpPrev) };
            static bool fs = false;
            DWORD style = GetWindowLongW(h, GWL_STYLE);
            if (!fs) {
                MONITORINFO mi = { sizeof(mi) };
                GetWindowPlacement(h, &wpPrev);
                GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY), &mi);
                SetWindowLongW(h, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
                SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                             mi.rcMonitor.right - mi.rcMonitor.left,
                             mi.rcMonitor.bottom - mi.rcMonitor.top,
                             SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
                fs = true;
            } else {
                SetWindowLongW(h, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
                SetWindowPlacement(h, &wpPrev);
                SetWindowPos(h, nullptr, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
                fs = false;
            }
        }
        if (wp == VK_ESCAPE) DestroyWindow(h);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

// ------------------------------------------------------------- command line
// Scripted benchmarking, e.g. compare two builds without touching the UI:
//   Prim32Demo.exe --label baseline --dump ab.txt --append \
//                  --mode 1 --count-exp 60 --warmup 8 --exit-after 9
// Every stress knob is also a checkbox/slider in the demo; these just make a
// run reproducible from a script.
static void ParseArgs() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return;
    auto narrow = [](const wchar_t* w, char* out, int cap) {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, nullptr, nullptr);
    };
    for (int i = 1; i < argc; i++) {
        const wchar_t* a = argv[i];
        const bool hasNext = i + 1 < argc;
        auto nextF = [&]() { return hasNext ? (float)_wtof(argv[++i]) : 0.0f; };
        auto nextI = [&]() { return hasNext ? _wtoi(argv[++i]) : 0; };
        if      (!wcscmp(a, L"--dump")       && hasNext) narrow(argv[++i], s_dumpPath, sizeof(s_dumpPath));
        else if (!wcscmp(a, L"--label")      && hasNext) narrow(argv[++i], s_runLabel, sizeof(s_runLabel));
        else if (!wcscmp(a, L"--append"))               s_dumpAppend = true;
        else if (!wcscmp(a, L"--warmup"))               s_dumpAfter = nextF();
        else if (!wcscmp(a, L"--exit-after"))           s_exitAfter = nextF();
        else if (!wcscmp(a, L"--mode"))                 s_mode = nextI();
        else if (!wcscmp(a, L"--image-test"))           { s_imageTestOnly = true; s_mode = 7; s_profiler = false; }
        else if (!wcscmp(a, L"--image-path") && hasNext) narrow(argv[++i], s_imagePath, sizeof(s_imagePath));
        else if (!wcscmp(a, L"--target-fps"))            s_targetFps = nextF();
        else if (!wcscmp(a, L"--screenshot") && hasNext) narrow(argv[++i], s_shotPath, sizeof(s_shotPath));
        else if (!wcscmp(a, L"--screenshot-after"))     s_shotAfter = nextF();
        else if (!wcscmp(a, L"--text-test"))            s_mode = 8;
        else if (!wcscmp(a, L"--text-wrap"))            s_textWrapped = true;
        else if (!wcscmp(a, L"--text-loaded-font"))     s_textAltFont = true;
        else if (!wcscmp(a, L"--count-exp"))            s_countExp = nextI();
        else if (!wcscmp(a, L"--width"))                g_width = nextI();
        else if (!wcscmp(a, L"--height"))               g_height = nextI();
        else if (!wcscmp(a, L"--no-animate"))           s_animate = false;
        // widget-text payload: both panels are dense TextF/label walls, which is
        // what makes the measure+draw path measurable from a script
        else if (!wcscmp(a, L"--child-demo"))           s_childDemo = true;
        else if (!wcscmp(a, L"--extra-windows"))        s_extraWindows = true;
        else if (!wcscmp(a, L"--big-quads"))            s_bigQuads = true;
        else if (!wcscmp(a, L"--cache-stress"))         s_cacheStress = true;
        else if (!wcscmp(a, L"--cache-raster"))         s_cacheRaster = true;
        else if (!wcscmp(a, L"--on-demand"))            s_onDemand = true;
        else if (!wcscmp(a, L"--idle-hz") && hasNext)   s_idleHz = nextI();
        else if (!wcscmp(a, L"--double-buffer"))        g_frameCount = 2;
        else if (!wcscmp(a, L"--latency") && hasNext)   s_latency = nextI();
        else if (!wcscmp(a, L"--no-gpu-upload-heap"))   s_disableGpuUploadHeap = true;
        else if (!wcscmp(a, L"--markers") && hasNext)   s_markers = nextI();
        else if (!wcscmp(a, L"--coarse-gpu-zones"))     s_perWindowGpuZones = false;
        else if (!wcscmp(a, L"--hitch-ms") && hasNext)  p32prof::SetHitchThreshold(nextF());
        else if (!wcscmp(a, L"--hitch-log") && hasNext) {
            char path[260] = {};
            narrow(argv[++i], path, sizeof(path));
            p32prof::SetHitchLog(path);
        }
        else if (!wcscmp(a, L"--vsync"))                s_vsync = true;
        else if (!wcscmp(a, L"--bare"))                 s_bare = true;
        else if (!wcscmp(a, L"--opaque-windows"))       s_opaqueWindows = true;
        else if (!wcscmp(a, L"--pixel-stats"))          s_pixelStats = true;
        else if (!wcscmp(a, L"--list-clipper"))         s_listClipper = true;
        else if (!wcscmp(a, L"--image-mips"))           s_imageMips = true;
        else if (!wcscmp(a, L"--no-profiler"))          s_profiler = false;
        else if (!wcscmp(a, L"--no-gpu-zones"))         s_gpuZones = false;
        else if (!wcscmp(a, L"--csv") && hasNext) {
            char p[260]; narrow(argv[++i], p, sizeof(p));
            p32prof::SetCsvPath(p); p32prof::SetCsvLog(true);
        }
    }
    if (s_mode < 0) s_mode = 0; else if (s_mode > 14) s_mode = 14;
    if (s_countExp < 0) s_countExp = 0; else if (s_countExp > 100) s_countExp = 100;
    if (s_latency < 1) s_latency = 1; else if (s_latency > (int)g_frameCount) s_latency = (int)g_frameCount;
    if (s_idleHz < 1) s_idleHz = 1;
    if (s_markers < -1) s_markers = -1; else if (s_markers > 1) s_markers = 1;
    if (s_targetFps < 0.0f) s_targetFps = 0.0f;
    if (s_targetFps > 1000.0f) s_targetFps = 1000.0f;
    if (g_width < 320) g_width = 320;
    if (g_height < 240) g_height = 240;
    // --exit-after without --warmup still gets a dump, just before quitting
    if (s_exitAfter > 0 && s_dumpAfter <= 0) s_dumpAfter = s_exitAfter;
    // --screenshot alone captures once the numbers have settled, like the dump
    if (s_shotPath[0] && s_shotAfter < 0.0f)
        s_shotAfter = s_dumpAfter > 0.0f ? s_dumpAfter : 1.0f;
    LocalFree(argv);
}

static bool MouseButtonHeld() {
    return ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) |
             GetAsyncKeyState(VK_MBUTTON) | GetAsyncKeyState(VK_XBUTTON1) |
             GetAsyncKeyState(VK_XBUTTON2)) & 0x8000) != 0;
}

// ----------------------------------------------------------------------- main
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int) {
    ParseArgs();
    { // DPI awareness without requiring newer SDK headers
        typedef BOOL(WINAPI* Fn)(void);
        if (Fn f = (Fn)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDPIAware")) f();
    }

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
    wc.lpszClassName = L"Prim32";
    RegisterClassExW(&wc);

    RECT r = { 0, 0, g_width, g_height };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    g_hwnd = CreateWindowExW(0, L"Prim32", L"Prim32 — D3D12 immediate GUI benchmark",
                             WS_OVERLAPPEDWINDOW, 60, 40,
                             r.right - r.left, r.bottom - r.top,
                             nullptr, nullptr, hInst, nullptr);
    if (!InitD3D()) { MessageBoxW(nullptr, L"D3D12 init failed", L"Prim32", MB_OK); return 1; }

    FontDesc fd = { L"Segoe UI", 17.0f, true };
    Context* ctx = CreateContext(&fd);
    if (s_opaqueWindows) ctx->style.colors[ZC_WindowBg] |= 0xFF000000u;
    p32prof::TrackMem("cpu: Prim32 context", sizeof(Context));

    prim32_dx12::InitDesc bd = {};
    bd.device = g_device; bd.queue = g_queue;
    bd.rtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    bd.framesInFlight = g_frameCount;
    bd.maxPrims = 2u * 1024u * 1024u;      // hard ceiling; demand sizes each slot
    bd.disableGpuUploadHeap = s_disableGpuUploadHeap;
    bd.imageMips = s_imageMips;
    if (!prim32_dx12::Init(ctx, bd)) {
        CloseHandle(g_frameLatencyWaitable);
        MessageBoxW(nullptr, L"Prim32 backend init failed", L"Prim32", MB_OK); return 1;
    }
    prim32_dx12::SetDebugMarkers(s_markers);

    ShowWindow(g_hwnd, SW_SHOWDEFAULT);
    UpdateWindow(g_hwnd);

    LARGE_INTEGER qpf, t0, tPrev;
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&t0);
    tPrev = t0;
    double fpsAccT = 0; int fpsAccN = 0; float fps = 0, frameMs = 0;
    int exitCode = 0;
    bool firstFrame = true;
    LONGLONG lastIdleEnd = 0;
    FrameCap cap;

    for (;;) {
        MSG msg;
        bool quit = false, dispatched = false;
        {
        P32PROF_SCOPE("PumpMessages");
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            dispatched = true;
            if (msg.message == WM_QUIT) quit = true;
        }
        }
        if (quit) break;
        if (g_occluded && !s_onDemand) {
            MsgWaitForMultipleObjectsEx(0, nullptr, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            continue;
        }

        LARGE_INTEGER tNow; QueryPerformanceCounter(&tNow);
        const double elapsed = (tNow.QuadPart - t0.QuadPart) / (double)qpf.QuadPart;
        const double frameSec = (tNow.QuadPart - tPrev.QuadPart) / (double)qpf.QuadPart;
        if (s_onDemand && !s_shotPending && (g_occluded ||
            (!firstFrame && !dispatched && !s_animate && !MouseButtonHeld()))) {
            // Minimized windows have no idle refresh, but scripted captures,
            // dumps and exits must still happen without another window message.
            double delay = g_occluded ? INFINITY : 1.0 / s_idleHz - frameSec;
            if (!s_dumped && s_dumpAfter > 0) delay = fmin(delay, s_dumpAfter - elapsed);
            if (!s_shotDone && s_shotPath[0] && s_shotAfter >= 0) delay = fmin(delay, s_shotAfter - elapsed);
            if (s_exitAfter > 0) delay = fmin(delay, s_exitAfter - elapsed);
            if (delay > 0) {
                P32PROF_SCOPE("OnDemandIdle");
                DWORD timeout = delay == INFINITY ? INFINITE : (DWORD)fmin(ceil(delay * 1000.0), INFINITE - 1.0);
                MsgWaitForMultipleObjectsEx(0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                LARGE_INTEGER end; QueryPerformanceCounter(&end);
                s_lastWaitMs += (float)((end.QuadPart - tNow.QuadPart) * 1000.0 / qpf.QuadPart);
                lastIdleEnd = end.QuadPart;
                continue;
            }
        }
        s_idleRecently = lastIdleEnd && tNow.QuadPart - lastIdleEnd < qpf.QuadPart;
        firstFrame = false;
        const float dt = (float)frameSec, time = (float)elapsed;
        tPrev = tNow;
        frameMs = frameMs * 0.95f + dt * 1000.0f * 0.05f;
        {   // real CPU work = wall minus idle, swapchain, fence and governor waits
            float act = dt * 1000.0f - s_lastWaitMs - s_lastSleepMs;
            if (act < 0.01f) act = 0.01f;
            if (act < 100.0f) s_activeMs += (act - s_activeMs) * 0.1f;
        }
        fpsAccT += dt; fpsAccN++;
        if (fpsAccT >= 0.25) {
            fps = (float)(fpsAccN / fpsAccT); fpsAccT = 0; fpsAccN = 0;
            if (s_imageTestOnly) {
                wchar_t title[192];
                swprintf(title, sizeof(title) / sizeof(title[0]),
                         L"Prim32 image stress | %d/%d sprites | %.0f FPS", s_imageLoadedCount, kImageStressCount, fps);
                SetWindowTextW(g_hwnd, title);
            }
        }

        {
            P32PROF_SCOPE("WaitSwapchain");
            LARGE_INTEGER w0, w1; QueryPerformanceCounter(&w0);
            WaitForSingleObject(g_frameLatencyWaitable, 1000);
            QueryPerformanceCounter(&w1);
            s_lastWaitMs = (float)((w1.QuadPart - w0.QuadPart) * 1000.0 / qpf.QuadPart);
        }
        // pace: wait for this frame slot's previous use (long time here = GPU-bound)
        {
            P32PROF_SCOPE("WaitFrameFence");
            LARGE_INTEGER w0, w1; QueryPerformanceCounter(&w0);
            if (g_slotFence[g_frame] && g_fence->GetCompletedValue() < g_slotFence[g_frame]) {
                g_fence->SetEventOnCompletion(g_slotFence[g_frame], g_fenceEvent);
                WaitForSingleObject(g_fenceEvent, INFINITE);
            }
            QueryPerformanceCounter(&w1);
            s_lastWaitMs += (float)((w1.QuadPart - w0.QuadPart) * 1000.0 / (double)qpf.QuadPart);
        }

        // Timestamp zones cost ~2 queries per zone plus a resolve every frame;
        // only pay for them while something consumes them. The budget governor
        // feeds off GetGpuBusyMs(), so it needs them even with the window closed.
        prim32_dx12::SetGpuZonesEnabled(s_gpuZones && (s_profiler || s_budget || s_bare));
        prim32_dx12::SetGpuPixelStats(s_pixelStats);
        prim32_dx12::SetGpuZoneDetail(s_perWindowGpuZones);

        // backend frame slot (also publishes last GPU zone results)
        FrameMem mem;
        {
            P32PROF_SCOPE("Backend NewFrame");
            mem = prim32_dx12::NewFrame();
        }
        if (!mem.prims || !mem.clips || !mem.primCap || !mem.clipCap) {
            MessageBoxW(g_hwnd, L"Prim32 frame buffer allocation failed", L"Prim32", MB_OK);
            exitCode = 1;
            break; // no command reset, primitive emission, or submission
        }

        UINT bb = g_swap->GetCurrentBackBufferIndex();
        {
            P32PROF_SCOPE("Reset cmdlist");
            g_alloc[g_frame]->Reset();
            g_cl->Reset(g_alloc[g_frame], nullptr);
        }

        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = g_back[bb];
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        prim32_dx12::GpuZoneBegin(g_cl, "Clear+Barrier");
        g_cl->ResourceBarrier(1, &barrier);

        const float clear[4] = { 0.045f, 0.05f, 0.065f, 1.0f };
        g_cl->OMSetRenderTargets(1, &g_rtv[bb], FALSE, nullptr);
        g_cl->ClearRenderTargetView(g_rtv[bb], clear, 0, nullptr);
        prim32_dx12::GpuZoneEnd(g_cl);

        // ---- Prim32 frame
        IO io = PollWin32Input(g_hwnd, { (float)g_width, (float)g_height }, dt);
        if (s_bare) {   // benchmark scenes must not change with wherever the cursor happens to be
            io.mousePos = { -10000.0f, -10000.0f };
            io.mouseDown[0] = io.mouseDown[1] = io.mouseDown[2] = false;
        }
        io.mouseWheel = g_mouseWheel;
        g_mouseWheel = 0;
        {
            P32PROF_SCOPE("Prim32 NewFrame");
            NewFrame(mem, io);
        }
        {
            P32PROF_SCOPE("BuildUI");
            BuildUI(ctx, time, fps, frameMs);
        }
        DrawData* dd;
        {
            P32PROF_SCOPE("Prim32 EndFrame");
            dd = EndFrame();
        }
        {
            P32PROF_SCOPE("Backend Render");
            prim32_dx12::Render(dd, g_cl, &g_rtv[bb]);
        }

        // Capture goes through COPY_SOURCE on the way to PRESENT, so a shot
        // costs one extra barrier and nothing at all on frames without one.
        const bool shooting = ShouldCaptureNow(time) && EnsureShotBuffer();
        if (shooting) {
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            g_cl->ResourceBarrier(1, &barrier);

            D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
            dst.pResource = s_shotBuf;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = s_shotFp;
            src.pResource = g_back[bb];
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.SubresourceIndex = 0;
            g_cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        } else {
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        g_cl->ResourceBarrier(1, &barrier);
        g_cl->Close();

        ID3D12CommandList* lists[] = { g_cl };
        {
            P32PROF_SCOPE("ExecuteCommandLists");
            g_queue->ExecuteCommandLists(1, lists);
            prim32_dx12::NotifyExecuted();
        }
        {
            P32PROF_SCOPE("Present");
            g_swap->Present(s_vsync ? 1 : 0, (!s_vsync && g_tearing) ? DXGI_PRESENT_ALLOW_TEARING : 0);
        }

        g_queue->Signal(g_fence, ++g_fenceCounter);
        g_slotFence[g_frame] = g_fenceCounter;
        if (++g_frame == g_frameCount) g_frame = 0;

        if (shooting) {                 // the copy has to land before we map
            WaitIdle();
            const char* path = s_shotPath[0] ? s_shotPath : "prim32_shot.bmp";
            if (WriteShotBmp(path)) printf("screenshot: %s (%dx%d)\n", path, s_shotW, s_shotH);
            s_shotPending = false;
            s_shotDone = true;
        }

        if (s_budget) {
            P32PROF_SCOPE("BudgetSleep");
            UpdateBudgetPeriod();
            PaceFrame(cap, tNow.QuadPart, qpf.QuadPart, false);
        } else if (s_targetFps > 0.0f) {
            P32PROF_SCOPE("TargetFpsSleep");
            s_periodMs = 1000.0f / s_targetFps;
            PaceFrame(cap, tNow.QuadPart, qpf.QuadPart, true);
        } else {
            cap.lastDeadline = 0;
            s_lastSleepMs = 0; s_periodMs = 0; s_trimCpu = s_trimGpu = 1.0f;
        }

        p32prof::SetGpuSampling(s_profiler || s_budget || s_bare);
        p32prof::SampleProcess();
        p32prof::FrameMark();

        // scripted run: dump once the numbers have settled, then optionally quit
        if (s_dumpAfter > 0 && !s_dumped && time >= s_dumpAfter) { s_dumped = true; WriteDump(); }
        if (s_exitAfter > 0 && time >= s_exitAfter) break;
    }

    WaitIdle();
    prim32_dx12::Shutdown();
    DestroyContext(ctx);
    for (UINT i = 0; i < g_frameCount; i++) { SafeRelease(g_back[i]); SafeRelease(g_alloc[i]); }
    SafeRelease(s_shotBuf);
    CloseHandle(g_frameLatencyWaitable);
    SafeRelease(g_cl); SafeRelease(g_rtvHeap); SafeRelease(g_swap);
    SafeRelease(g_fence); SafeRelease(g_queue); SafeRelease(g_device);
    if (g_fenceEvent) CloseHandle(g_fenceEvent);
    return exitCode;
}
