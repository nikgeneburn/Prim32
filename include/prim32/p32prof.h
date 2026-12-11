// ============================================================================
// p32prof — hierarchical CPU/GPU/memory profiler for Prim32 apps.
//
//   CPU  : RDTSC scoped zones, unlimited nesting, path-based tree with
//          self/total/min/max/avg per node.  ~20-40 ns per scope pair.
//   GPU  : named timestamp zones pushed by the D3D12 backend (per draw range).
//   RAM  : process working set / private bytes / page faults + an inventory
//          of every tracked allocation ("what uses how much").
//   CPU% : process time vs wall time.   GPU%: this-process + system-wide engine
//          utilization via PDH "GPU Engine" counters (same source Task Manager
//          uses), plus a ranked list of top GPU processes and their dedicated
//          GPU memory so you can see who is driving machine-wide GPU load.
//   VRAM : local/shared usage + budget (DXGI).
//
//   Dump(): the whole thing as text.  CopyToClipboard(): one-click export.
//   Scope names MUST be string literals (pointers are stored, not copied).
// ============================================================================
#pragma once
#include <stdint.h>

namespace p32prof {

// ------------------------------------------------------------- CPU scopes
void Begin(const char* name);
void End();
void FrameMark();                        // call once per frame, at the very end
uint64_t FrameIndex();                   // serial of the frame being recorded

struct Scope { Scope(const char* n) { Begin(n); } ~Scope() { End(); } };
#define P32PROF_CAT2(a,b) a##b
#define P32PROF_CAT(a,b) P32PROF_CAT2(a,b)
#define P32PROF_SCOPE(name) p32prof::Scope P32PROF_CAT(p32prof_scope_, __LINE__)(name)

// --------------------------------------------------------------- CPU tree
// Display snapshot, updated by FrameMark (frozen while paused). Node 0 = frame.
struct NodeView {
    const char* name;
    int         depth;
    uint32_t    calls;                   // last frame
    float       totalMs, selfMs;         // last frame
    float       avgMs, minMs, maxMs;     // smoothed / rolling window
    bool        open;                    // UI collapse state
};
// Statistics window: avg/min/max are exact over the last N frames.
void            SetStatWindow(int frames);      // 60 / 120 / 240 (10..1000)
int             GetStatWindow();

int             NodeCount();
int             NodeFirstChild(int i);   // -1 = none
int             NodeNextSibling(int i);  // -1 = none
const NodeView& NodeGet(int i);
void            NodeSetOpen(int i, bool open);
void            SetPaused(bool p);
bool            IsPaused();

// ----------------------------------------------------------- frame history
int   FrameHistory(const float** outMs); // last N frame times, oldest first
float Fps();
float FrameAvgMs();
float FrameMinMs();
float FrameMaxMs();

struct FramePercentiles {
    float p50, p90, p99, p999, maxMs;    // milliseconds over the last 1024 recorded frames
    float low1Fps;                       // 1000 / mean of the slowest 1%
    int   stutters, frames;
};
FramePercentiles GetFramePercentiles();

static const int kMaxFrameScopes = 48;
struct FrameScope { const char* name; int depth; float selfMs, totalMs; };
struct FrameRecord {
    uint64_t   frameIndex;
    float      timeSec, frameMs, gpuMs;  // gpuMs < 0 until matching timestamps arrive
    int        scopeCount;
    FrameScope scopes[kMaxFrameScopes];  // depth-first, including collapsed nodes
};
int   GetWorstFrames(const FrameRecord** out); // eight slowest since reset, descending
void  ResetWorstFrames();                // also clears hitch count
void  SetHitchThreshold(float thresholdMs); // <= 0: auto after 60 frames of history
float GetHitchThreshold();
void  SetHitchLog(const char* path);     // append; nullptr/"" disables
int   HitchCount();

// -------------------------------------------------------- process metrics
struct ProcStats {
    float    cpuTotalPct, cpuCorePct;    // % of all cores / % of one core
    int      cores;
    uint32_t threads, handles;
    double   wsMB, wsPeakMB, privMB;     // working set, peak, private commit
    float    pageFaultsPerSec;
    float    gpu3D, gpuCopy, gpuCompute, gpuVideo, gpuOther;  // this process %
    bool     gpuValid;
    double   vramMB, vramBudgetMB, sharedMB, sharedBudgetMB;
    bool     vramValid;
};
// Machine-wide GPU load (sum of every process's PDH engine counters).
struct GpuSystemStats {
    float total3D, totalCopy, totalCompute, totalVideo, totalOther;
    float totalAll;                      // sum of the five engine buckets
    int   processCount;                  // processes with any non-zero engine use
    bool  valid;
};
// One row in the ranked "who is using the GPU" table.
struct GpuProcess {
    uint32_t pid;
    char     name[48];                   // exe basename, or "pid_N" if unknown
    float    util3D, utilCopy, utilCompute, utilVideo, utilOther;
    float    utilTotal;                  // sum of engine buckets for this process
    double   dedicatedMB;                // GPU Process Memory dedicated usage
    bool     isSelf;
};
void             SampleProcess();        // call every frame; sampled asynchronously at ~2 Hz
void             SetGpuSampling(bool enabled); // PDH + process snapshot; cheap stats stay active
bool             GetGpuSampling();
// Leak detector: linear drift of private bytes / VRAM over the sample ring.
struct MemDrift {
    float ramMBperMin, vramMBperMin, spanSec;
    bool  valid;
    // one-time allocation steps are NOT leaks; reported separately
    float stepRamMB, stepVramMB, stepAgoSec;
    bool  hasStep;
};
MemDrift              GetMemDrift();
const ProcStats&      GetProcStats();
const GpuSystemStats& GetGpuSystemStats();
int                   GetGpuProcesses(const GpuProcess** out);  // top consumers, util desc

// ------------------------------------------------- pushed by the backend
struct GpuZone {
    const char* name;
    float       ms;
    int         depth;
    uint64_t    pixels;   // pixel-shader invocations in the zone, INCLUDING pixels the shader then discards; 0 = not measured
    uint32_t    prims;    // primitives submitted in the zone; 0 = unknown
};
void        SetGpuZones(const GpuZone* zones, int count);
void        SetGpuZonesForFrame(uint64_t frameIndex, const GpuZone* zones, int count);
int         GetGpuZones(const GpuZone** out);
// width*height of the UI target, pushed by the backend each Render.
void        SetDisplayPixels(uint64_t pixels);
uint64_t    GetDisplayPixels();
struct ZoneStats { float avgMs, minMs, maxMs; double avgPixels; double avgPrims; };
bool        GetGpuZoneWindow(const char* name, ZoneStats* out);  // window stats
// Sum of root-level GPU timestamp zones (Clear + UI pass, etc.). This is the
// real work; PDH process % is an OS estimate and often higher with vsync/downclocks.
float       GetGpuBusyMs();
float       GetGpuBusyPctOfFrame();  // busyMs / frameMs * 100
void        SetVideoMemory(double vramMB, double vramBudgetMB,
                           double sharedMB, double sharedBudgetMB);
void        SetAdapterName(const char* utf8);
const char* GetAdapterName();
// DXGI/D3D adapter LUID so PDH GPU% is taken from THIS GPU only (hybrid iGPU+dGPU).
// Pack as ((uint64_t)HighPart << 32) | (uint32_t)LowPart. 0 = auto (busiest adapter).
void        SetAdapterLuid(uint64_t luid);
uint64_t    GetAdapterLuid();
const char* OtherEngineName();   // label of the biggest unclassified GPU engine

// --------------------------------------------------------- memory inventory
void     TrackMem(const char* name, uint64_t bytes);   // upsert by name
int      MemCount();
void     MemGet(int i, const char** name, uint64_t* bytes);
uint64_t MemTotal();

// ------------------------------------------------------------------ export
int  Dump(char* buf, int cap, const char* extraInfo);  // returns length
bool CopyToClipboard(const char* extraInfo);           // full dump -> clipboard
// Full dump -> text file. append=false truncates, true adds a run to the end
// (handy for A/B runs: one file, two blocks, diffable).
bool DumpToFile(const char* path, const char* extraInfo, bool append = false);
void SetCsvLog(bool enabled);                          // prim32_profile.csv, 1 row/s
bool GetCsvLog();
void SetCsvPath(const char* path);                     // default "prim32_profile.csv"

} // namespace p32prof

// Profiler window (implemented in p32prof_ui.cpp, draws with Prim32 itself).
namespace prim32 { struct Context; }
namespace p32prof {
void ShowProfiler(prim32::Context* ctx, bool* open, const char* extraInfo);
}
