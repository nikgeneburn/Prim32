// ============================================================================
// p32prof_ui — the profiler window, drawn with Prim32 itself.
//   frame-time graph | process CPU/RAM/GPU/VRAM | system GPU top processes
//   collapsible CPU scope tree with self/total/avg/min/max/calls + bars
//   GPU zones | memory inventory
//   [Copy profiler] puts the full text dump on the clipboard.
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
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include <prim32/prim32.h>
#include <prim32/p32prof.h>
#include "prim32_internal.h"

namespace p32prof {

using namespace prim32;

static const float ROW_H = 17.0f;

struct RowVisibility {
    bool enabled;
    float minOffset, maxOffset, windowTop, windowBottom;
    bool Visible(float y) const {
        return !enabled || !(y + maxOffset < windowTop || y + minOffset > windowBottom);
    }
};

static RowVisibility MakeRowVisibility(Context* c) {
    RowVisibility v = {};
    const FontAtlas* fa = Prim32ResolveFont(InvalidFontHandle).atlas;
    if (!fa || !fa->glyphs || !c->curWindow || !_finite(fa->ascent)) return v;
    float minY = 0, maxBottom = 0;
    for (uint32_t cp = 32; cp <= 126; cp++) {
        const uint32_t idx = fa->asciiMap[cp - 32];
        if (!idx || idx >= fa->glyphCount) return v; // never rasterize to enable culling
        const Glyph& g = fa->glyphs[idx];
        const float bottom = g.y0 + g.h;
        if (!_finite(g.y0) || !_finite(bottom)) return v;
        if (cp == 32 || g.y0 < minY) minY = g.y0;
        if (cp == 32 || bottom > maxBottom) maxBottom = bottom;
    }
    // Two pixels conservatively cover both text-origin roundings. The full
    // window rectangle is deliberately wider vertically than its content clip.
    const float top = fa->ascent + minY - 2;
    const float bottom = fa->ascent + maxBottom + 2;
    if (!_finite(top) || !_finite(bottom)) return v;
    v.minOffset = top < 0 ? top : 0;
    v.maxOffset = bottom > ROW_H ? bottom : ROW_H;
    v.windowTop = c->curWindow->pos.y;
    v.windowBottom = v.windowTop + c->curWindow->size.y;
    v.enabled = _finite(v.windowTop) && _finite(v.windowBottom);
    return v;
}

static Col HeatCol(float frac) {   // green -> yellow -> red
    frac = frac < 0 ? 0 : frac > 1 ? 1 : frac;
    float r = frac < 0.5f ? frac * 2 : 1.0f;
    float g = frac < 0.5f ? 1.0f : 2.0f - frac * 2;
    return COL32((uint32_t)(r * 200 + 40), (uint32_t)(g * 180 + 40), 60, 255);
}

// one tree row: bar + toggle + name + numeric columns
static void NodeRow(Context* c, int idx, float frameMs, float x, float w, const RowVisibility& visibility) {
    const NodeView n = NodeGet(idx);   // copy: NodeGet's storage is reused in recursion
    bool hasKids = NodeFirstChild(idx) != -1;
    Vec2 p = GetCursorScreenPos();

    float frac = frameMs > 0 ? n.totalMs / frameMs : 0;
    const bool visible = visibility.Visible(p.y);
    if (visible)
        DrawRect(c, x, p.y, x + w * (frac < 0 ? 0 : frac > 1 ? 1 : frac), p.y + ROW_H - 2,
                 ColA(HeatCol(frac), 46));

    if (hasKids) {
        PushID(idx);
        SetCursorScreenPos({ x + n.depth * 12.0f, p.y });
        if (InvisibleButton("t", { 14, ROW_H - 2 })) NodeSetOpen(idx, !n.open);
        PopID();
    }
    char ind[2] = { hasKids ? (n.open ? '-' : '+') : ' ', 0 };
    DrawText(c, x + n.depth * 12.0f + 2, p.y, c->style.colors[ZC_TextDim], ind);
    DrawText(c, x + n.depth * 12.0f + 14, p.y, c->style.colors[ZC_Text], n.name);

    if (visible) {
        char buf[128];
        Format(buf, sizeof(buf), "%7.3f %7.3f %7.3f %7.3f %7.3f %5u %5.1f%%",
                 n.selfMs, n.totalMs, n.avgMs, n.minMs, n.maxMs, n.calls, frac * 100.0f);
        Vec2 ts = TextSize(c, buf);
        DrawText(c, x + w - ts.x - 4, p.y, c->style.colors[ZC_Text], buf);
    }

    SetCursorScreenPos({ p.x, p.y });
    Dummy({ w, ROW_H });
    if (n.open)
        for (int ch = NodeFirstChild(idx); ch != -1; ch = NodeNextSibling(ch))
            NodeRow(c, ch, frameMs, x, w, visibility);
}

static void SectionLabel(Context* c, const char* s) {
    Spacing();
    TextColored(COL32(255, 210, 120, 255), s);
}

static void SlowestFrames(Context* c, float w, const RowVisibility& visibility) {
    static bool show = false;
    static uint64_t expanded = UINT64_MAX;
    Checkbox("Slowest frames##slowest", &show);
    if (!show) return;
    SameLine();
    if (Button("Reset##slowest-reset")) {
        ResetWorstFrames();
        expanded = UINT64_MAX;
    }
    const FrameRecord* frames;
    const int n = GetWorstFrames(&frames);
    if (!n) TextColored(c->style.colors[ZC_TextDim], "(no frames captured yet)");
    for (int i = 0; i < n; i++) {
        const FrameRecord& r = frames[i];
        Vec2 p = GetCursorScreenPos();
        if (visibility.Visible(p.y)) {
            char row[256], id[48], gpu[24] = "?";
            Format(id, sizeof(id), "##slowest-%llu", r.frameIndex);
            if (InvisibleButton(id, { w, ROW_H })) expanded = expanded == r.frameIndex ? UINT64_MAX : r.frameIndex;
            const FrameScope* a = nullptr;
            const FrameScope* b = nullptr;
            for (int j = 0; j < r.scopeCount; j++) {
                const FrameScope& s = r.scopes[j];
                if (!a || s.selfMs > a->selfMs) { b = a; a = &s; }
                else if (!b || s.selfMs > b->selfMs) b = &s;
            }
            if (r.gpuMs >= 0) Format(gpu, sizeof(gpu), "%.2f ms", r.gpuMs);
            int used = Format(row, sizeof(row), "%c #%llu  t=%.3fs  %.2f ms  GPU %s",
                                expanded == r.frameIndex ? '-' : '+', r.frameIndex, r.timeSec, r.frameMs, gpu);
            if (a && used >= 0 && used < (int)sizeof(row))
                used += Format(row + used, sizeof(row) - used, " | %.2f %.28s", a->selfMs, a->name);
            if (b && used >= 0 && used < (int)sizeof(row))
                Format(row + used, sizeof(row) - used, ", %.2f %.28s", b->selfMs, b->name);
            DrawText(c, p.x, p.y, c->style.colors[ZC_Text], row);
        } else Dummy({ w, ROW_H });

        if (expanded != r.frameIndex) continue;
        for (int j = 0; j < r.scopeCount; j++) {
            p = GetCursorScreenPos();
            if (visibility.Visible(p.y)) {
                const FrameScope& s = r.scopes[j];
                char row[192];
                Format(row, sizeof(row), "%7.3f self / %7.3f total  %s", s.selfMs, s.totalMs, s.name);
                DrawText(c, p.x + (1 + s.depth) * 12, p.y, c->style.colors[ZC_TextDim], row);
            }
            Dummy({ w, ROW_H });
        }
    }
}

void ShowProfiler(Context* c, bool* open, const char* extraInfo) {
    if (!open || !*open) return;

    const float winW = 660.0f, winH = 760.0f;
    SetNextWindowSize({ winW, winH }, true);
    if (!prim32::Begin("Profiler##p32prof", WF_NoShadow)) { prim32::End(); return; }
    const RowVisibility visibility = MakeRowVisibility(c);

    Window* win = c->curWindow;
    const float cx = win->pos.x + c->style.windowPadding.x;
    const float cw = winW - c->style.windowPadding.x * 2;

    // ------- scroll (mouse wheel over this window)
    static float scroll = 0, contentH = 0;
    bool hovered = c->hoveredWindow == win->id;
    if (hovered) scroll -= c->io.mouseWheel * 54.0f;
    float viewH = winH - c->style.titleBarHeight - c->style.windowPadding.y * 2;
    float maxScroll = contentH - viewH; if (maxScroll < 0) maxScroll = 0;
    if (scroll < 0) scroll = 0;
    if (scroll > maxScroll) scroll = maxScroll;
    float topY = GetCursorScreenPos().y;
    SetCursorScreenPos({ cx, topY - scroll });

    // ------- header: buttons
    static double copiedFlash = 0;
    if (Button("Copy profiler##cp", { 130, 0 })) {
        if (CopyToClipboard(extraInfo)) copiedFlash = GetTickCount64() / 1000.0;
    }
    SameLine();
    bool paused = IsPaused();
    if (Checkbox("pause##pp", &paused)) SetPaused(paused);
    SameLine();
    bool csv = GetCsvLog();
    if (Checkbox("csv log##cl", &csv)) SetCsvLog(csv);
    SameLine();
    if (Button("60##w60",  { 36, 0 })) SetStatWindow(60);
    SameLine();
    if (Button("120##w120",{ 42, 0 })) SetStatWindow(120);
    SameLine();
    if (Button("240##w240",{ 42, 0 })) SetStatWindow(240);
    SameLine();
    TextF("stats: last %d frames", GetStatWindow());
    if (GetTickCount64() / 1000.0 - copiedFlash < 1.5) {
        SameLine();
        TextColored(COL32(120, 230, 150, 255), "copied");
    }

    // ------- frame-time graph
    const FramePercentiles pacing = GetFramePercentiles();
    {
        const float* h; int n = FrameHistory(&h);
        Vec2 p = GetCursorScreenPos();
        float gw = cw, gh = 56;
        DrawRect(c, p.x, p.y, p.x + gw, p.y + gh, COL32(12, 13, 17, 255));
        float mx = 0.001f;
        for (int i = 0; i < n; i++) if (h[i] > mx) mx = h[i];
        // A 120-column max-downsample keeps spikes visible while halving the
        // profiler's graph primitives when its 240-frame history is full.
        const int columns = n < 120 ? n : 120;
        float barW = gw / (columns > 0 ? columns : 1);
        const float stutterLimit = fmaxf(2 * pacing.p50, pacing.p50 + 1);
        const float hitchLimit = GetHitchThreshold();
        for (int i = 0; i < columns; i++) {
            int begin = i * n / columns, end = (i + 1) * n / columns;
            float sample = 0;
            for (int j = begin; j < end; j++) if (h[j] > sample) sample = h[j];
            float v = sample / mx;
            DrawRect(c, p.x + i * barW, p.y + gh * (1 - v), p.x + i * barW + barW, p.y + gh,
                     ((pacing.frames && sample > stutterLimit) || (hitchLimit > 0 && sample > hitchLimit))
                         ? COL32(255, 85, 105, 255) : HeatCol(sample / (mx > 33.3f ? mx : 33.3f) * 2.0f));
        }
        DrawRectStroke(c, p.x, p.y, p.x + gw, p.y + gh, c->style.colors[ZC_Border], 0, 1);
        char lbl[64]; Format(lbl, 64, "%.1f ms", mx);
        DrawText(c, p.x + 4, p.y + 2, c->style.colors[ZC_TextDim], lbl);
        Dummy({ gw, gh + 2 });
    }
    TextF("%.0f fps | %.3f ms avg | min %.3f | max %.3f%s",
          Fps(), FrameAvgMs(), FrameMinMs(), FrameMaxMs(), IsPaused() ? "  [PAUSED]" : "");
    TextF("p50 %.2f | p90 %.2f | p99 %.2f | p99.9 %.2f | 1%% low %.0f fps | stutters %d | hitches %d",
          pacing.p50, pacing.p90, pacing.p99, pacing.p999, pacing.low1Fps, pacing.stutters, HitchCount());
    SlowestFrames(c, cw, visibility);

    // ------- process metrics
    const ProcStats& ps = GetProcStats();
    SectionLabel(c, "PROCESS");
    TextF("CPU  %5.1f%% of machine | %6.1f%% of one core | %d cores | %u threads | %u handles",
          ps.cpuTotalPct, ps.cpuCorePct, ps.cores, ps.threads, ps.handles);
    TextF("RAM  working %.1f MB (peak %.1f) | private %.1f MB | %.0f faults/s",
          ps.wsMB, ps.wsPeakMB, ps.privMB, ps.pageFaultsPerSec);
    {
        float busyMs = GetGpuBusyMs(), busyPct = GetGpuBusyPctOfFrame();
        TextF("GPU  busy  %.3f ms = %.1f%% of frame  (GPU timestamps; trust this)", busyMs, busyPct);
    }
    if (ps.gpuValid)
        TextF("GPU  PDH   3D %.1f%% | copy %.1f%% | compute %.1f%% | video %.1f%% | other(%s) %.1f%%  (OS estimate)",
              ps.gpu3D, ps.gpuCopy, ps.gpuCompute, ps.gpuVideo, OtherEngineName(), ps.gpuOther);
    else
        TextColored(c->style.colors[ZC_TextDim], GetGpuSampling() ? "GPU  PDH: warming up / unavailable" : "GPU  PDH: sampling disabled");
    {
        const GpuSystemStats& gs = GetGpuSystemStats();
        if (gs.valid)
            TextF("GPU  sys   3D %.1f%% | copy %.1f%% | compute %.1f%% | video %.1f%% | other %.1f%% | all %.1f%%  (%d procs on this adapter)",
                  gs.total3D, gs.totalCopy, gs.totalCompute, gs.totalVideo, gs.totalOther, gs.totalAll, gs.processCount);
        else
            TextColored(c->style.colors[ZC_TextDim], GetGpuSampling() ? "GPU  system total: warming up / unavailable" : "GPU  system total: sampling disabled");
    }
    if (ps.vramValid)
        TextF("VRAM %.0f MB / %.0f MB budget | shared %.0f / %.0f MB",
              ps.vramMB, ps.vramBudgetMB, ps.sharedMB, ps.sharedBudgetMB);

    // Top processes are optional: the full table is thousands of glyph prims/frame.
    static bool showGpuProcs = false;
    Checkbox("show GPU top processes (PDH)##sgp", &showGpuProcs);
    if (showGpuProcs) {
        SectionLabel(c, "GPU TOP PROCESSES (this adapter)");
        const GpuProcess* gp; int gn = GetGpuProcesses(&gp);
        if (!gn) {
            TextColored(c->style.colors[ZC_TextDim], GetGpuSampling() ? "(waiting for PDH samples)" : "(PDH sampling disabled)");
        } else {
            char hdr[160];
            Format(hdr, sizeof(hdr), "%6s %6s %6s %6s %6s %6s %8s",
                     "total", "3D", "copy", "comp", "video", "other", "dedicMB");
            Vec2 ts = TextSize(c, hdr);
            Vec2 p = GetCursorScreenPos();
            DrawText(c, cx + cw - ts.x - 4, p.y, c->style.colors[ZC_TextDim], hdr);
            DrawText(c, cx, p.y, c->style.colors[ZC_TextDim], "process");
            Dummy({ cw, ROW_H });

            float tmax = 0.001f;
            for (int i = 0; i < gn; i++) if (gp[i].utilTotal > tmax) tmax = gp[i].utilTotal;
            for (int i = 0; i < gn; i++) {
                const GpuProcess& g = gp[i];
                Vec2 rp = GetCursorScreenPos();
                const bool visible = visibility.Visible(rp.y);
                if (visible) {
                    float frac = g.utilTotal / tmax;
                    Col bar = g.isSelf ? COL32(90, 180, 120, 255) : COL32(90, 140, 220, 255);
                    DrawRect(c, cx, rp.y, cx + cw * (frac > 1 ? 1 : frac), rp.y + ROW_H - 2, ColA(bar, 48));
                }
                char name[64];
                if (g.isSelf)
                    Format(name, sizeof(name), "%s  <- this", g.name);
                else
                    Format(name, sizeof(name), "%s", g.name);
                Col nameCol = g.isSelf ? COL32(160, 230, 180, 255) : c->style.colors[ZC_Text];
                DrawText(c, cx + 2, rp.y, nameCol, name);
                if (visible) {
                    char row[128];
                    Format(row, sizeof(row), "%5.1f%% %5.1f%% %5.1f%% %5.1f%% %5.1f%% %5.1f%% %8.1f",
                             g.utilTotal, g.util3D, g.utilCopy, g.utilCompute, g.utilVideo, g.utilOther, g.dedicatedMB);
                    Vec2 rts = TextSize(c, row);
                    DrawText(c, cx + cw - rts.x - 4, rp.y, c->style.colors[ZC_Text], row);
                }
                Dummy({ cw, ROW_H });
            }
        }
    }
    {
        MemDrift md = GetMemDrift();
        if (md.hasStep)
            TextF("STEP %+.0f MB RAM / %+.0f MB VRAM, %.0fs ago (one-time alloc, not a leak)",
                  md.stepRamMB, md.stepVramMB, md.stepAgoSec);
        if (md.valid) {
            bool bad = md.ramMBperMin > 1.0f || md.vramMBperMin > 4.0f;
            TextColored(bad ? COL32(255, 110, 110, 255) : COL32(120, 210, 150, 255), "LEAK");
            SameLine();
            TextF("RAM %+.2f MB/min | VRAM %+.2f MB/min (over %.0fs)%s",
                  md.ramMBperMin, md.vramMBperMin, md.spanSec, bad ? "  <- investigate" : "  steady");
        } else if (md.hasStep) {
            TextColored(c->style.colors[ZC_TextDim], "LEAK verdict pending (collecting post-step samples)");
        } else if (md.spanSec > 0) {
            TextColored(c->style.colors[ZC_TextDim], "LEAK verdict needs a stable 60 s baseline");
        }
    }
    TextColored(c->style.colors[ZC_TextDim], GetAdapterName());

    // ------- CPU tree
    SectionLabel(c, "CPU SCOPES (ms)");
    {
        char hdr[128];
        Format(hdr, sizeof(hdr), "%7s %7s %7s %7s %7s %5s %6s",
                 "self", "total", "avg", "min", "max", "calls", "%frame");
        Vec2 ts = TextSize(c, hdr);
        Vec2 p = GetCursorScreenPos();
        DrawText(c, cx + cw - ts.x - 4, p.y, c->style.colors[ZC_TextDim], hdr);
        DrawText(c, cx, p.y, c->style.colors[ZC_TextDim], "scope");
        Dummy({ cw, ROW_H });
    }
    float frameMs = NodeGet(0).totalMs;
    NodeRow(c, 0, frameMs, cx, cw, visibility);

    // ------- GPU zones
    SectionLabel(c, "GPU ZONES (ms)");
    {
        const GpuZone* z; int n = GetGpuZones(&z);
        float gmax = 0.001f;
        for (int i = 0; i < n; i++) if (z[i].depth == 0 && z[i].ms > gmax) gmax = z[i].ms;
        for (int i = 0; i < n; i++) {
            Vec2 p = GetCursorScreenPos();
            const bool visible = visibility.Visible(p.y);
            if (visible) {
                float frac = z[i].ms / gmax;
                DrawRect(c, cx, p.y, cx + cw * (frac > 1 ? 1 : frac), p.y + ROW_H - 2,
                         ColA(COL32(90, 140, 220, 255), 52));
            }
            DrawText(c, cx + z[i].depth * 14.0f + 2, p.y, c->style.colors[ZC_Text], z[i].name);
            if (visible) {
                ZoneStats zs = {};
                GetGpuZoneWindow(z[i].name, &zs);
                char buf[160];
                int used = Format(buf, sizeof(buf), "%7.3f  avg %7.3f  min %7.3f  max %7.3f",
                                    z[i].ms, zs.avgMs, zs.minMs, zs.maxMs);
                if (z[i].pixels && used > 0 && used < (int)sizeof(buf))
                    Format(buf + used, sizeof(buf) - used, "  %.2f Mpx  %u prims",
                             z[i].pixels / 1e6, z[i].prims);
                Vec2 ts = TextSize(c, buf);
                DrawText(c, cx + cw - ts.x - 4, p.y, c->style.colors[ZC_Text], buf);
            }
            Dummy({ cw, ROW_H });
        }
        if (!n) TextColored(c->style.colors[ZC_TextDim], "(waiting for GPU results)");
        TextColored(c->style.colors[ZC_TextDim], "frames-in-flight latent; low fps => GPU downclocks => ms rises");
        {
            const GpuZone* ui = nullptr;
            for (int i = 0; i < n; i++) if (!strcmp(z[i].name, "UI pass")) { ui = &z[i]; break; }
            const uint64_t dp = GetDisplayPixels();
            if (ui && ui->pixels && dp)
                TextF("shaded %.3f Mpx = %.2fx screen (%.3f Mpx) | %u prims",
                      ui->pixels / 1e6, (double)ui->pixels / (double)dp, dp / 1e6, ui->prims);
        }
    }

    // ------- memory inventory
    SectionLabel(c, "TRACKED MEMORY");
    {
        int n = MemCount();
        uint64_t largest = 1;
        for (int i = 0; i < n; i++) { const char* nm; uint64_t b; MemGet(i, &nm, &b); if (b > largest) largest = b; }
        for (int i = 0; i < n; i++) {
            const char* nm; uint64_t b; MemGet(i, &nm, &b);
            Vec2 p = GetCursorScreenPos();
            const bool visible = visibility.Visible(p.y);
            if (visible)
                DrawRect(c, cx, p.y, cx + cw * ((float)b / (float)largest), p.y + ROW_H - 2,
                         ColA(COL32(120, 200, 160, 255), 42));
            DrawText(c, cx + 2, p.y, c->style.colors[ZC_Text], nm);
            if (visible) {
                char buf[32]; Format(buf, 32, "%10.2f MB", b / (1024.0 * 1024.0));
                Vec2 ts = TextSize(c, buf);
                DrawText(c, cx + cw - ts.x - 4, p.y, c->style.colors[ZC_Text], buf);
            }
            Dummy({ cw, ROW_H });
        }
        TextF("tracked total %.2f MB | process private %.2f MB | untracked (heap/code/driver) %.2f MB",
              MemTotal() / 1048576.0, ps.privMB, ps.privMB - MemTotal() / 1048576.0);
        prim32::ResourceStats rs = prim32::GetResourceStats();
        TextF("resources: %u images | %u fonts | %.2f MB textures | %.2f MB font atlases",
              rs.images, rs.fonts, rs.textureBytes / 1048576.0, rs.atlasBytes / 1048576.0);
    }

    contentH = win->contentMax.y - (win->pos.y + c->style.titleBarHeight) + scroll + 8;
    prim32::End();
}

} // namespace p32prof
