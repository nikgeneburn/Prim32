// ============================================================================
// Prim32 core — context, font baking (GDI), text, widgets.
// The primitive emitters live inline in prim32.h; this file is everything else.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#ifdef DrawText
#undef DrawText
#endif

#include <prim32/prim32.h>
#include "prim32_internal.h"
#include "prim32_state.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include <emmintrin.h>   // SSE2: baseline on x64, and all the text emitter needs
#include <DirectXPackedVector.h>     // decode the packed half used by the vertex shader

namespace prim32 {

static Context* g = nullptr;
Context* GetContext()            { return g; }
void     SetContext(Context* c)  { g = c; }

// Persistent UI state (scroll positions, etc.) shared across frames.
static Prim32StateStore s_uiState;
static bool             s_uiStateReady = false;

// Child region stack (nested BeginChild/EndChild).
struct ChildFrame {
    uint32_t id;
    uint32_t flags;
    float    vx, vy, vw, vh;
    float    originX, originY;
    float    scrollX, scrollY;
    Prim32StateEntry* entry;
    Vec2     parentCursor;
    Vec2     parentContentMax;
    Vec2     parentLineStart;
    float    parentLineH, parentPrevLineH;
    bool     hovered;
};
static ChildFrame s_childStack[16];
static int        s_childTop = -1;

// Active BeginListClip (one at a time; cleared every frame).
static struct { Window* win; float startY, stride; int count; } s_listClip;

static void EnsureUiState() {
    if (s_uiStateReady) return;
    Prim32StateStoreInit(&s_uiState, 64);
    s_uiStateReady = true;
}

IO PollWin32Input(void* hwnd, Vec2 displaySize, float deltaTime) {
    IO io = {};
    io.displaySize = displaySize;
    io.deltaTime = deltaTime > 0 ? deltaTime : 0;
    POINT pt;
    if (GetCursorPos(&pt)) {
        if (hwnd) ScreenToClient((HWND)hwnd, &pt);
        io.mousePos = { (float)pt.x, (float)pt.y };
    }
    io.mouseDown[0] = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    io.mouseDown[1] = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
    io.mouseDown[2] = (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
    return io;
}

// ------------------------------------------------------------------- hashing
static inline uint32_t Hash(const char* s, const char* end, uint32_t seed) {
    uint32_t h = seed ? seed : 2166136261u;
    while (s != end && *s) h = (h ^ (uint8_t)*s++) * 16777619u;
    return h ? h : 1;
}
static uint32_t GetID(const char* label) {
    uint32_t seed = g->idStackTop >= 0 ? g->idStack[g->idStackTop] : 0;
    return Hash(label, nullptr, seed);
}
// "visible##id" — hash the whole string, display only the part before "##"
static const char* LabelEnd(const char* s) {
    const char* p = strstr(s, "##");
    return p ? p : s + strlen(s);
}

void PushID(const char* id) { if (g->idStackTop < 31) g->idStack[++g->idStackTop] = GetID(id); }
void PushID(int id) { char b[16]; snprintf(b, 16, "%d", id); PushID(b); }
void PopID()        { if (g->idStackTop >= 0) g->idStackTop--; }

// --------------------------------------------------------------------- style
void Style::Dark() {
    windowRounding = 7.0f; frameRounding = 4.0f;
    windowPadding = { 10, 8 }; framePadding = { 8, 4 }; itemSpacing = { 8, 5 };
    titleBarHeight = 26.0f; frameHeight = 24.0f; borderSize = 1.0f;
    colors[ZC_WindowBg]        = COL32(21, 23, 28, 245);
    colors[ZC_TitleBar]        = COL32(31, 34, 42, 255);
    colors[ZC_TitleBarActive]  = COL32(46, 62, 92, 255);
    colors[ZC_Border]          = COL32(70, 76, 90, 128);
    colors[ZC_FrameBg]         = COL32(38, 42, 52, 255);
    colors[ZC_FrameBgHovered]  = COL32(50, 56, 70, 255);
    colors[ZC_FrameBgActive]   = COL32(60, 68, 86, 255);
    colors[ZC_Button]          = COL32(52, 84, 138, 255);
    colors[ZC_ButtonHovered]   = COL32(66, 104, 168, 255);
    colors[ZC_ButtonActive]    = COL32(88, 130, 200, 255);
    colors[ZC_SliderGrab]      = COL32(94, 134, 198, 255);
    colors[ZC_SliderGrabActive]= COL32(130, 170, 234, 255);
    colors[ZC_CheckMark]       = COL32(130, 180, 255, 255);
    colors[ZC_Text]            = COL32(226, 229, 235, 255);
    colors[ZC_TextDim]         = COL32(140, 146, 158, 255);
    colors[ZC_ProgressFill]    = COL32(74, 144, 110, 255);
}

// ===== PRIM32_PURE_TEXT_BEGIN (no OS deps; extracted by the native tests) =====
// Round to the pixel grid without calling floorf (this runs per glyph, and the
// glyph-storm path emits ~1M of them per frame). Handles negatives correctly,
// which a plain (int) truncation does not.
static inline float RoundPx(float v) {
    float t = v + 0.5f;
    float f = (float)(int)t;               // truncates toward zero
    return f > t ? f - 1.0f : f;
}

// Kerning, in whole pixels. Printable ASCII (effectively all UI text) hits a
// dense table: one indexed byte load instead of ~11 dependent loads through a
// binary search, on every character pair, in both measure and draw.
static inline float Kern(const FontAtlas* fa, uint32_t a, uint32_t b) {
    if (!fa->kernCount) return 0.0f;
    if (a - 32u < 95u && b - 32u < 95u)
        return fa->kernAscii ? (float)fa->kernAscii[(a - 32u) * 95u + (b - 32u)] : 0.0f;
    uint32_t key = (a << 16) | b, lo = 0, hi = fa->kernCount;
    while (lo < hi) { uint32_t mid = (lo + hi) >> 1; if (fa->kernKeys[mid] < key) lo = mid + 1; else hi = mid; }
    return (lo < fa->kernCount && fa->kernKeys[lo] == key) ? fa->kernVals[lo] : 0.0f;
}

void Prim32BuildAsciiKern(FontAtlas* fa) {
    free(fa->kernAscii);
    fa->kernAscii = nullptr;
    if (!fa->kernCount || !fa->kernKeys || !fa->kernVals) return;
    int8_t* t = (int8_t*)calloc(95 * 95, 1);
    if (!t) return;                                    // ASCII kerning silently off
    bool any = false;
    for (uint32_t i = 0; i < fa->kernCount; i++) {
        uint32_t a = fa->kernKeys[i] >> 16, b = fa->kernKeys[i] & 0xFFFFu;
        if (a - 32u >= 95u || b - 32u >= 95u) continue;
        float v = fa->kernVals[i];
        int k = (int)(v < 0 ? v - 0.5f : v + 0.5f);    // pen stays on the grid
        if (k < -128) k = -128; else if (k > 127) k = 127;
        if (!k) continue;
        t[(a - 32u) * 95u + (b - 32u)] = (int8_t)k;
        any = true;
    }
    if (any) fa->kernAscii = t; else free(t);
}

// UTF-8 decode, one codepoint. Advances *s. Malformed bytes -> U+FFFD.
uint32_t Prim32Utf8Next(const char** s, const char* end) {
    const uint8_t* p = (const uint8_t*)*s;
    uint8_t c = *p;
    if (c < 0x80) { *s += 1; return c; }
    if ((c >> 5) == 0x6 && *s + 1 < end && (p[1] & 0xC0) == 0x80) {
        *s += 2; return ((uint32_t)(c & 0x1F) << 6) | (p[1] & 0x3F);
    }
    if ((c >> 4) == 0xE && *s + 2 < end && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        *s += 3; return ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
    }
    if ((c >> 3) == 0x1E && *s + 3 < end && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
        *s += 4; return ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12)
                      | ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
    }
    *s += 1;
    return 0xFFFD;
}

// cp -> glyph pool index (0 = miss). ASCII takes the direct array.
uint32_t Prim32CacheFind(const FontAtlas* fa, uint32_t cp) {
    if (cp >= 32 && cp < 127) return fa->asciiMap[cp - 32];
    if (!fa->cpCap) return 0;
    uint32_t h = (cp * 2654435761u) & (fa->cpCap - 1);
    for (;;) {
        uint32_t k = fa->cpKeys[h];
        if (k == cp) return fa->cpVals[h];
        if (k == 0xFFFFFFFFu) return 0;
        h = (h + 1) & (fa->cpCap - 1);
    }
}

// insert cp -> pool index (grows + rehashes at 70% load)
bool Prim32CacheInsert(FontAtlas* fa, uint32_t cp, uint32_t glyphIdx) {
    if (cp >= 32 && cp < 127) { fa->asciiMap[cp - 32] = glyphIdx; return true; }
    if (fa->cpCount * 10 >= fa->cpCap * 7) {
        uint32_t newCap = fa->cpCap ? fa->cpCap * 2 : 256;
        uint32_t* nk = (uint32_t*)malloc(newCap * 4);
        uint32_t* nv = (uint32_t*)malloc(newCap * 4);
        if (!nk || !nv) { free(nk); free(nv); return false; }
        memset(nk, 0xFF, newCap * 4);
        for (uint32_t i = 0; i < fa->cpCap; i++) {
            if (fa->cpKeys[i] == 0xFFFFFFFFu) continue;
            uint32_t h = (fa->cpKeys[i] * 2654435761u) & (newCap - 1);
            while (nk[h] != 0xFFFFFFFFu) h = (h + 1) & (newCap - 1);
            nk[h] = fa->cpKeys[i]; nv[h] = fa->cpVals[i];
        }
        free(fa->cpKeys); free(fa->cpVals);
        fa->cpKeys = nk; fa->cpVals = nv; fa->cpCap = newCap;
    }
    uint32_t h = (cp * 2654435761u) & (fa->cpCap - 1);
    while (fa->cpKeys[h] != 0xFFFFFFFFu) {
        if (fa->cpKeys[h] == cp) { fa->cpVals[h] = glyphIdx; return true; }
        h = (h + 1) & (fa->cpCap - 1);
    }
    fa->cpKeys[h] = cp; fa->cpVals[h] = glyphIdx; fa->cpCount++;
    return true;
}

// shelf packer on the CURRENT page. false = page full (caller opens a new one).
bool Prim32PackRect(FontAtlas* fa, int w, int h, int* outX, int* outY) {
    if (w + 4 > fa->pageW || h + 4 > fa->pageH) return false;      // absurd glyph
    if (fa->penX + w + 2 > fa->pageW) {                             // new shelf
        fa->penX = 2;
        fa->penY += fa->shelfH + 2;
        fa->shelfH = 0;
    }
    if (fa->penY + h + 2 > fa->pageH) return false;                 // page full
    *outX = fa->penX; *outY = fa->penY;
    fa->penX += w + 2;
    if (h > fa->shelfH) fa->shelfH = h;
    return true;
}

// breakable before CJK ideographs / kana / fullwidth forms
static inline bool CjkBreakable(uint32_t cp) {
    return (cp >= 0x2E80 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0xFF00 && cp <= 0xFFEF) || (cp >= 0x20000 && cp <= 0x3FFFF);
}

// width of a single line, stopping at \n or `end`
float Prim32LineWidth(FontAtlas* fa, const char* s, const char* end) {
    float w = 0; uint32_t prev = 0;
    while (s < end && *s) {
        const char* at = s;
        uint32_t cp = Prim32Utf8Next(&s, end);
        (void)at;
        if (cp == (uint32_t)'\n') break;
        if (cp < 32) continue;
        Glyph* gl = Prim32GlyphFast(fa, cp);
        if (prev) w += Kern(fa, prev, cp);
        w += gl->advance;
        prev = cp < 0x10000 ? cp : 0;
    }
    return w;
}

// Greedy word wrap: returns the exclusive end of the next line. Breaks at \n
// always; at spaces or before CJK ideographs when wrapW > 0; mid-word as a
// last resort so progress is guaranteed.
const char* Prim32WrapBreak(FontAtlas* fa, const char* s, const char* end, float wrapW, float* outWidth) {
    float w = 0; uint32_t prev = 0;
    const char* lastBreak = nullptr; float wAtBreak = 0;
    const char* p = s;
    while (p < end && *p) {
        const char* at = p;
        uint32_t cp = Prim32Utf8Next(&p, end);
        if (cp == (uint32_t)'\n') { p = at; break; }
        if (cp < 32) continue;
        Glyph* gl = Prim32GlyphFast(fa, cp);
        float adv = (prev ? Kern(fa, prev, cp) : 0.0f) + gl->advance;
        if (wrapW > 0 && CjkBreakable(cp) && at > s) { lastBreak = at; wAtBreak = w; }
        if (wrapW > 0 && w + adv > wrapW && at > s) {
            if (lastBreak) { if (outWidth) *outWidth = wAtBreak; return lastBreak; }
            if (outWidth) *outWidth = w;
            return at;                                  // mid-word break
        }
        w += adv;
        prev = cp < 0x10000 ? cp : 0;
        if (cp == ' ') { lastBreak = at; wAtBreak = w - adv; }
    }
    if (outWidth) *outWidth = w;
    return p;
}

// full measurement: honors \n, optional wrap, line-spacing multiplier
Vec2 Prim32MeasureAtlas(FontAtlas* fa, const char* text, const char* end, float wrapW, float lineSpacing) {
    if (!end) end = text + strlen(text);
    float maxW = 0; int lines = 0;
    const char* s = text;
    while (s < end && *s) {
        float w; const char* brk = Prim32WrapBreak(fa, s, end, wrapW, &w);
        if (w > maxW) maxW = w;
        lines++;
        s = brk;
        if (s < end && *s == '\n') s++;
        else while (s < end && *s == ' ') s++;
    }
    if (lines == 0) lines = 1;
    return { maxW, fa->lineHeight * lineSpacing * lines };
}
// ===== PRIM32_PURE_TEXT_END =====

// ---------------------------------------------------------------------- text
// Printable-ASCII prescan, 16 bytes per iteration. Rejects 0x7F as well as the
// high bit: with DEL excluded, every surviving codepoint that reaches a glyph
// lookup is in 32..126, so the fast path indexes asciiMap (95 entries) and the
// 95x95 kern table with no bounds checks at all.
static inline bool Prim32RunIsPrintableAscii(const char* s, const char* end) {
    const __m128i hi = _mm_set1_epi8(0x7E);
    const char* p = s;
    for (; p + 16 <= end; p += 16) {
        __m128i v = _mm_loadu_si128((const __m128i*)p);
        // movemask picks up the high bit: set for >= 0x80 directly, and for 0x7F
        // through the compare (0x7F is the largest positive signed byte).
        if (_mm_movemask_epi8(_mm_or_si128(v, _mm_cmpgt_epi8(v, hi)))) return false;
    }
    for (; p < end; p++) if ((uint8_t)*p >= 0x7F) return false;
    return true;
}

// Stand-in for a missing ASCII kern table, so the fast path can index
// unconditionally instead of branching on it once per character pair.
static const int8_t s_noKern[95 * 95] = {};

// Hot loop: UTF-8 decode + cache lookup + one 32-byte store per glyph.
// Unseen glyphs rasterize once inside Prim32GetGlyph (any script, any plane).
//
// Returns what TextSize() would report for the same run. The pen walk already
// computes the width, so callers that place text at a position independent of
// its size get the measurement for free instead of walking the string twice.
//
// Templated on the prescan result rather than copied: the two bodies must stay
// in lockstep, and the text emitter has already been subtly wrong once. Emit =
// false compiles the stores out and leaves the pen walk: that is the measure
// path, so a measurement cannot disagree with what the draw reports.
template <bool Ascii, bool Emit, bool Checked = false>
static Vec2 DrawTextRun(Context* c, FontAtlas* fa, float x, float y, Col col,
                        const char* text, const char* end, const ClipRect* clip = nullptr) {
    Prim* const base = Emit ? c->prims : nullptr;
    uint32_t next = Emit ? c->primCount : 0;
    // Glyph bitmaps are stored in the atlas 1:1 with screen pixels, so a quad
    // has to land on whole pixels for the (linear) sampler to return the texel
    // it was given. Half a pixel of offset blends two texel columns into every
    // output pixel. That is the muddy, smeared look. Callers routinely hand us
    // fractional origins (centering is (bh - ts.y) * 0.5f), so snap here; the
    // rasterizers keep bearings, advances and kerning integral from there on.
    const float originX = RoundPx(x);
    float baseline = RoundPx(y + fa->ascent);
    const float lineH = RoundPx(fa->lineHeight);
    const uint32_t metaBase = Emit ? PRIM_GLYPH | (c->curClip << 4) : 0u;
    uint32_t prev = 0;
    const char* s = text;
    // Hoisted out of Kern(): in the ASCII path this is indexed unconditionally.
    const int8_t* const ka = (fa->kernCount && fa->kernAscii) ? fa->kernAscii : s_noKern;

    // The pen lives in a vector register for the whole string. Glyph holds its
    // rect as {x0, y0, w, h} at offset 0, so advancing the pen is one add into
    // lane 0 and the primitive falls out of two loads without a single float
    // ever crossing between register files.
    __m128 pen = _mm_setr_ps(originX, baseline, 0.0f, 0.0f);
    const __m128 half = _mm_setr_ps(0.5f, 0.5f, 0.0f, 0.0f);
    const __m128 one  = _mm_set1_ps(1.0f);
    const __m128 zero = _mm_setzero_ps();
    const __m128 flipX0 = _mm_castsi128_ps(_mm_set_epi32(0, 0, 0, INT32_MIN));
    const __m128 xLimits = Emit ? _mm_setr_ps(-clip->x1, 0, clip->x0, 0) : zero;
    // {color, meta} is invariant inside one call except when a font spills onto
    // a second atlas page, so it is rebuilt on slot change, not per glyph.
    uint32_t curSlot = 0xFFFFFFFFu;
    __m128i  colMeta = _mm_setzero_si128();

    // Measurement, matching Prim32MeasureAtlas exactly: it counts one line per
    // loop iteration, so a trailing '\n' that consumes the last character adds
    // no line ("a\n" is one line, "a\nb" is two). Layout depends on this rule.
    float maxW = 0.0f;
    int   lines = 0;
    bool  atLineStart = true;

    while (s < end && *s) {
        uint32_t cp = Ascii ? (uint32_t)(uint8_t)*s++ : Prim32Utf8Next(&s, end);
        if (atLineStart) { lines++; atLineStart = false; }
        if (cp == (uint32_t)'\n') {
            float w = _mm_cvtss_f32(pen) - originX;
            if (w > maxW) maxW = w;
            baseline += lineH;
            pen = _mm_setr_ps(originX, baseline, 0.0f, 0.0f);
            prev = 0; atLineStart = true; continue;
        }
        if (cp < 32) continue;
        Glyph* gl;
        if (Ascii) {
            // cp is 32..126 by construction (see the prescan), so no range test
            uint32_t gi = fa->asciiMap[cp - 32u];
            gl = gi ? fa->glyphs + gi : Prim32GetGlyph(fa, cp);
            if (prev) pen = _mm_add_ps(pen, _mm_set_ss((float)ka[(prev - 32u) * 95u + (cp - 32u)]));
        } else {
            gl = Prim32GlyphFast(fa, cp);
            if (prev) pen = _mm_add_ps(pen, _mm_set_ss(Kern(fa, prev, cp)));
        }
        if (Emit && gl->w > 0.0f) {
            // Snap the origin exactly as RoundPx does; the integer bitmap size
            // in the other two lanes stays untouched.
            __m128 v = _mm_add_ps(_mm_add_ps(_mm_loadu_ps(&gl->x0), pen), half);
            __m128 f = _mm_cvtepi32_ps(_mm_cvttps_epi32(v));
            f = _mm_sub_ps(f, _mm_and_ps(_mm_cmpgt_ps(f, v), one));
            const __m128 r = _mm_add_ps(_mm_movelh_ps(f, f), _mm_movehl_ps(f, zero));
            // Test the actual quad in-register: x0 >= clip.x1 or x1 <= clip.x0.
            // Negating x0 lets one compare check both edges. A partial glyph
            // keeps its original geometry and UVs; the vertex shader clips it.
            const __m128 outside = _mm_cmple_ps(_mm_xor_ps(r, flipX0), xLimits);
            if (!(_mm_movemask_ps(outside) & 5)) {
                // Only visible glyphs claim capacity. Even a dropped glyph must
                // advance the pen so the returned size covers the whole string.
                Prim* p;
                if constexpr (Checked) p = AddPrims(c, 1);
                else p = base + next++;
                if (p) {
                    if (gl->texSlot != curSlot) {
                        curSlot = gl->texSlot;
                        colMeta = _mm_setr_epi32((int)col, (int)(metaBase | (curSlot << 16)), 0, 0);
                    }
                    // Write-combined upload memory: two non-temporal stores,
                    // retired once in EndFrame (or EndCache for local staging).
                    _mm_stream_si128((__m128i*)p, _mm_castps_si128(r));
                    _mm_stream_si128((__m128i*)p + 1,
                        _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i*)&gl->uv0), colMeta));
                }
            }
        }
        pen = _mm_add_ps(pen, _mm_load_ss(&gl->advance));
        prev = cp < 0x10000 ? cp : 0;
    }
    if constexpr (Emit && !Checked) c->primCount = next;
    float w = _mm_cvtss_f32(pen) - originX;
    if (w > maxW) maxW = w;
    if (lines == 0) lines = 1;
    return Vec2{ maxW, fa->lineHeight * (float)lines };
}

// What the drawing pen walk would return, without emitting anything.
static Vec2 MeasureRun(FontAtlas* fa, const char* text, const char* end, float x = 0.0f) {
    if (!end) end = text + strlen(text);
    return Prim32RunIsPrintableAscii(text, end)
         ? DrawTextRun<true, false>(nullptr, fa, x, 0, 0, text, end)
         : DrawTextRun<false, false>(nullptr, fa, x, 0, 0, text, end);
}

static const ClipRect& GlyphClip(const Context* c);

static Vec2 TextItem(Context* c, FontAtlas* fa, float x, float y, Col col,
                     const char* text, const char* end, bool cullRows = true) {
    const ClipRect& cl = GlyphClip(c);
    if (cl.x1 <= cl.x0 || cl.y1 <= cl.y0) {
        // Hidden layout items were measured at zero; a direct measured draw
        // used its snapped x. Keep both even where float additions lose bits.
        return MeasureRun(fa, text, end, cullRows ? 0.0f : x);
    }
    if (cullRows) {
        // One line of slack each side: accents and descenders can escape the
        // line box. If the run starts above it, later lines may still reach in.
        const float lh = fa->lineHeight;
        if (y - lh >= cl.y1) return MeasureRun(fa, text, end);
        if (y + 2.0f * lh <= cl.y0) {
            const Vec2 sz = MeasureRun(fa, text, end);
            if (y + sz.y + lh <= cl.y0) return sz;
        }
    }
    if (!end) end = text + strlen(text);
    // Byte length bounds the number of glyphs. Even if that reservation fails,
    // whitespace, multibyte or clipped glyphs may let the whole run fit.
    const size_t bytes = (size_t)(end - text);
    const bool reserved = bytes <= UINT32_MAX && ReservePrims(c, (uint32_t)bytes);
    const bool ascii = Prim32RunIsPrintableAscii(text, end);
    if (!reserved)
        return ascii ? DrawTextRun<true, true, true>(c, fa, x, y, col, text, end, &cl)
                     : DrawTextRun<false, true, true>(c, fa, x, y, col, text, end, &cl);
    return ascii ? DrawTextRun<true, true>(c, fa, x, y, col, text, end, &cl)
                 : DrawTextRun<false, true>(c, fa, x, y, col, text, end, &cl);
}

Vec2 Prim32DrawTextMeasured(Context* c, FontAtlas* fa, float x, float y, Col col,
                            const char* text, const char* end) {
    return TextItem(c, fa, x, y, col, text, end, false);
}

void DrawText(Context* c, float x, float y, Col col, const char* text, const char* end) {
    ResolvedFont rf = Prim32ResolveFont(InvalidFontHandle);
    TextItem(c, rf.atlas, x, y, col, text, end);
}
void DrawText(Context* c, FontHandle font, float x, float y, Col col, const char* text, const char* end) {
    ResolvedFont rf = Prim32ResolveFont(font);
    TextItem(c, rf.atlas, x, y, col, text, end);
}

Vec2 TextSize(Context* c, const char* text, const char* end) {
    (void)c;
    ResolvedFont rf = Prim32ResolveFont(InvalidFontHandle);
    return MeasureRun(rf.atlas, text, end);
}

// bounded / aligned / wrapped text
void DrawTextOpt(Context* c, FontHandle font, const char* text, const prim32::Rect& b, const TextOptions& opt) {
    if (!text || !*text) return;
    ResolvedFont rf = Prim32ResolveFont(font);
    Col col = opt.color ? opt.color : c->style.colors[ZC_Text];
    float lh = rf.atlas->lineHeight * opt.lineSpacing;
    float wrapW = opt.wrapWidth;
    float y = b.y;
    // The total height is only needed to shift the block down. Measuring it is a
    // full extra walk of the string -- UTF-8 decode, glyph lookup and kerning for
    // every character, plus the whole wrap search -- so the default VALIGN_TOP
    // used to pay for a result it then discarded. Bounded text spends its time in
    // these walks: at 640k glyphs, skipping this one takes the frame from 11.0 ms
    // to 7.3 ms.
    if (opt.valign != VALIGN_TOP) {
        Vec2 total = Prim32MeasureAtlas(rf.atlas, text, nullptr, wrapW, opt.lineSpacing);
        if (opt.valign == VALIGN_MIDDLE)      y += (b.h - total.y) * 0.5f;
        else if (opt.valign == VALIGN_BOTTOM) y += b.h - total.y;
    }
    if (opt.clip) PushClip(b.x, b.y, b.x + b.w, b.y + b.h, true);
    const char* s = text; const char* end = text + strlen(text);
    while (s < end && *s) {
        float w; const char* brk = Prim32WrapBreak(rf.atlas, s, end, wrapW, &w);
        float x = b.x;
        if (opt.align == ALIGN_CENTER)     x += (b.w - w) * 0.5f;
        else if (opt.align == ALIGN_RIGHT) x += b.w - w;
        Prim32DrawTextMeasured(c, rf.atlas, x, y, col, s, brk);
        y += lh;
        s = brk;
        if (s < end && *s == '\n') s++;
        else while (s < end && *s == ' ') s++;
    }
    if (opt.clip) PopClip();
}

// ------------------------------------------------------- DrawList text/misc
DrawList* GetDrawList() { return &g->drawList; }

void DrawList::Text(const char* t, Vec2 p)                 { prim32::DrawText(ctx, p.x, p.y, ctx->style.colors[ZC_Text], t); }
void DrawList::Text(const char* t, Vec2 p, Col col)        { prim32::DrawText(ctx, p.x, p.y, col, t); }
void DrawList::Text(FontHandle f, const char* t, Vec2 p)   { prim32::DrawText(ctx, f, p.x, p.y, ctx->style.colors[ZC_Text], t); }
void DrawList::Text(FontHandle f, const char* t, Vec2 p, Col col) { prim32::DrawText(ctx, f, p.x, p.y, col, t); }
void DrawList::Text(const char* t, const prim32::Rect& b, const TextOptions& o)               { DrawTextOpt(ctx, InvalidFontHandle, t, b, o); }
void DrawList::Text(FontHandle f, const char* t, const prim32::Rect& b, const TextOptions& o) { DrawTextOpt(ctx, f, t, b, o); }
Vec2 DrawList::MeasureText(const char* t)                  { return prim32::MeasureText(t); }
Vec2 DrawList::MeasureText(FontHandle f, const char* t)    { return prim32::MeasureText(f, t); }

// ------------------------------------------------------------------- clipping
// CPU keeps shadow copies for intersection — the GPU buffer is write-only!
static ClipRect s_clipShadow[32];

static uint32_t AddClip(const ClipRect& r) {
    if (g->clipCount >= g->clipCap) return g->curClip;
    g->clips[g->clipCount] = r;                    // single write to WC memory
    return g->clipCount++;
}
// Begin/End own two clips per window. Any other clip that does not intersect
// its parent, or a pop below the window's content clip, lets later draws land
// outside the window rect, which rules that window out of occlusion culling.
static bool s_windowClip = false;
static int  s_windowClipDepth = 0;

void PushClip(float x0, float y0, float x1, float y1, bool intersect) {
    ClipRect r = { x0, y0, x1, y1 };
    if (intersect && g->clipStackTop >= 0) {
        const ClipRect& c = s_clipShadow[g->clipStackTop];
        if (r.x0 < c.x0) r.x0 = c.x0;
        if (r.y0 < c.y0) r.y0 = c.y0;
        if (r.x1 > c.x1) r.x1 = c.x1;
        if (r.y1 > c.y1) r.y1 = c.y1;
    } else if (g->curWindow && !s_windowClip) g->curWindow->escapesRect = true;
    if (r.x1 < r.x0) r.x1 = r.x0;
    if (r.y1 < r.y0) r.y1 = r.y0;
    uint32_t idx = AddClip(r);
    if (g->clipStackTop < 31) { g->clipStackTop++; s_clipShadow[g->clipStackTop] = r; g->clipStack[g->clipStackTop] = idx; }
    g->curClip = idx;
}
void PopClip() {
    if (g->clipStackTop > 0) g->clipStackTop--;
    g->curClip = g->clipStack[g->clipStackTop];
    if (g->curWindow && !s_windowClip && g->clipStackTop < s_windowClipDepth) g->curWindow->escapesRect = true;
}
static const ClipRect& CurClipRect() { return s_clipShadow[g->clipStackTop]; }

static const ClipRect& GlyphClip(const Context* c) {
    // BeginCache installs a layer-local stack; the display clip would throw
    // away glyphs that can be moved onscreen at replay. Never read c->clips
    // back: in a frame that is write-combined upload memory.
    const uint32_t idx = c->curClip;
    int top = c->clipStackTop;
    if (c != g || top < 0 || idx >= c->clipCount || idx >= 4096 || c->clipStack[top] != idx) {
        // In particular, a push beyond the fixed stack may have reached the
        // GPU table without leaving a shadow. Let the shader clip instead.
        static const ClipRect unbounded = { -FLT_MAX, -FLT_MAX, FLT_MAX, FLT_MAX };
        return unbounded;
    }
    // A full clip table reuses its parent's index. The requested rectangles
    // on those stack entries were never uploaded; use the original shadow.
    while (top > 0 && c->clipStack[top - 1] == idx) --top;
    return s_clipShadow[top];
}

// ------------------------------------------------------------------ lifecycle
Context* CreateContext(const FontDesc* fd) {
    Context* c = (Context*)calloc(1, sizeof(Context));
    c->style.Dark();
    FontDesc def = { L"Segoe UI", 17.0f, true };
    if (!fd) fd = &def;
    if (!Prim32FontInitGDI(&c->font, nullptr, 0, fd->face, fd->sizePx, FW_NORMAL, fd->kerning)) {
        Prim32FontInitGDI(&c->font, nullptr, 0, L"Arial", fd->sizePx, FW_NORMAL, fd->kerning);
    }
    Prim32PrewarmAscii(&c->font);   // first frame never rasterizes basic Latin
    c->drawList.ctx = c;
    c->fontStackTop = -1;
    c->defaultFont = InvalidFontHandle;   // resolves to the built-in font
    Prim32RegisterBuiltinFont(c);
    c->idStackTop = -1;
    EnsureUiState();
    g = c;
    return c;
}
// Prim32FreeFontAtlas lives in prim32_resources.cpp (rasterizer teardown)

void DestroyContext(Context* c) {
    if (!c) return;
    Prim32FreeFontAtlas(&c->font);
    if (g == c) {
        g = nullptr;
        Prim32StateStoreFree(&s_uiState);
        s_uiStateReady = false;
    }
    free(c);
}

static int64_t QPC() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static double  QPFreq() { static double f = 0; if (!f) { LARGE_INTEGER q; QueryPerformanceFrequency(&q); f = (double)q.QuadPart; } return f; }

// ------------------------------------------------------------- frame plumbing
// Non-window draws are collected as ordered items per layer. An item is
// either a dynamic segment of this frame's prim stream or a cached layer.
struct DrawItem { uint32_t start, count; CachedLayer* cache; float ox, oy; uint32_t clipBase; uint8_t layer; };
static DrawItem s_items[96]; static uint32_t s_itemCount; static uint32_t s_segStart;

void NewFrame(const FrameMem& mem, const IO& io) {
    Context* c = g;
    c->curLayer = LAYER_BACKGROUND;
    c->recLayer = nullptr;
    c->frameT0 = QPC();
    c->frameNum++;

    // input edges
    for (int i = 0; i < 3; i++) {
        c->mouseClicked[i]  = io.mouseDown[i] && !c->io.mouseDown[i];
        c->mouseReleased[i] = !io.mouseDown[i] && c->io.mouseDown[i];
    }
    if (c->mouseClicked[0]) c->mouseClickPos = io.mousePos;
    c->io = io;

    // frame memory (mapped GPU upload heap — write-only!)
    c->prims = mem.prims; c->primCap = mem.primCap; c->primCount = 0; c->primPeak = 0;
    c->clips = mem.clips; c->clipCap = mem.clipCap; c->clipCount = 0;
    c->overflow = false;
    c->insideFrame = true;

    // clip 0 = whole display
    c->clipStackTop = -1; c->curClip = 0;
    PushClip(0, 0, io.displaySize.x, io.displaySize.y, false);

    // hovered window: topmost window (from last frame) under the mouse
    c->hoveredWindow = 0;
    int bestZ = -0x7FFFFFFF;
    for (uint32_t i = 0; i < c->windowCount; i++) {
        Window* w = &c->windows[i];
        if (!w->inUse || w->lastFrame + 1 < c->frameNum) continue;
        int z = w->z + ((w->flags & WF_Topmost) ? 0x100000 : 0);
        if (io.mousePos.x >= w->pos.x && io.mousePos.y >= w->pos.y &&
            io.mousePos.x < w->pos.x + w->size.x && io.mousePos.y < w->pos.y + w->size.y &&
            z > bestZ) { bestZ = z; c->hoveredWindow = w->id; }
    }
    c->hotId = 0;

    s_itemCount = 0; s_segStart = 0;
    s_listClip.win = nullptr;
    c->curWindow = nullptr;
    s_childTop = -1;
    EnsureUiState();
    if ((c->frameNum & 127u) == 0u && c->frameNum > 180u)
        Prim32StateStorePrune(&s_uiState, c->frameNum - 180u);
}

bool GrowFrame(Context* c, uint32_t n) {
    if (c->recLayer) return false;   // a cached layer records into its own fixed block
    const Prim32BackendHooks* hooks = Prim32GetBackendHooks();
    return hooks && hooks->growFrame && hooks->growFrame(c->primCount, n, &c->prims, &c->primCap);
}

static void FlushLooseSeg() {
    if (g->recLayer) return;                       // cache recording: no segments
    if (g->primCount > s_segStart && s_itemCount < 96)
        s_items[s_itemCount++] = { s_segStart, g->primCount - s_segStart, nullptr, 0, 0, 0, (uint8_t)g->curLayer };
    s_segStart = g->primCount;
}

// ------------------------------------------------------------------- layers
void BeginLayer(LayerId layer) { FlushLooseSeg(); g->curLayer = layer; }
void EndLayer()                { FlushLooseSeg(); g->curLayer = LAYER_BACKGROUND; }

// ------------------------------------------------------------- cached layers
static bool s_layerUsed[256];

CachedLayer* CreateCachedLayer(uint32_t maxPrims, const char* name, uint32_t flags) {
    uint32_t id = 0;
    while (id < 256 && s_layerUsed[id]) ++id;
    if (!maxPrims || id == 256) return nullptr;
    CachedLayer* l = (CachedLayer*)calloc(1, sizeof(CachedLayer));
    if (!l) return nullptr;
    l->prims = (Prim*)VirtualAlloc(nullptr, (size_t)maxPrims * sizeof(Prim), MEM_RESERVE, PAGE_READWRITE);
    if (!l->prims) { free(l); return nullptr; }
    l->primCap = maxPrims;
    l->id = id; s_layerUsed[id] = true;
    l->name = name ? name : "(cached)";
    l->flags = flags;
    return l;
}
void DestroyCachedLayer(CachedLayer* l) {
    if (!l) return;
    if (g && g->recLayer == l) EndCache();
    // A layer may be destroyed after DrawCached but before submitting that frame.
    uint32_t n = 0;
    for (uint32_t i = 0; i < s_itemCount; ++i)
        if (s_items[i].cache != l) s_items[n++] = s_items[i];
    s_itemCount = n;
    if (g) {
        DrawData& dd = g->drawData;
        n = 0;
        for (uint32_t i = 0; i < dd.rangeCount; ++i)
            if (dd.ranges[i].cache != l) dd.ranges[n++] = dd.ranges[i];
        dd.rangeCount = n;
    }
    const Prim32BackendHooks* hooks = Prim32GetBackendHooks();
    if (hooks && hooks->releaseCache) hooks->releaseCache(l->id);
    s_layerUsed[l->id] = false;
    VirtualFree(l->prims, 0, MEM_RELEASE);
    free(l);
}

void Prim32ReleaseCacheStaging(CachedLayer* l) {
    VirtualFree(l->prims, 0, MEM_DECOMMIT);   // whole reservation, address remains stable
}

static ClipRect CacheBounds(const CachedLayer& l) {
    ClipRect bounds = {};
    bool any = false;
    for (uint32_t i = 0; i < l.primCount; ++i) {
        const Prim& p = l.prims[i];
        const uint32_t type = p.meta & 15u;
        ClipRect r = { p.x0, p.y0, p.x1, p.y1 };
        if (type == PRIM_LINE || type == PRIM_SHADOW) {
            const float pb = DirectX::PackedVector::XMConvertHalfToFloat((uint16_t)(p.uv0 >> 16));
            if (type == PRIM_LINE) {
                const float pad = pb * 0.5f + 1.5f;
                r = { fminf(p.x0, p.x1) - pad, fminf(p.y0, p.y1) - pad,
                      fmaxf(p.x0, p.x1) + pad, fmaxf(p.y0, p.y1) + pad };
            } else {
                const float pad = fmaxf(pb, 0.5f) * 1.70f;
                r.x0 -= pad; r.y0 -= pad; r.x1 += pad; r.y1 += pad;
            }
        }
        uint32_t ci = (p.meta >> 4) & 4095u;
        if (ci >= l.clipCount) continue;
        const ClipRect& c = l.clips[ci];
        r = { fmaxf(r.x0, c.x0), fmaxf(r.y0, c.y0), fminf(r.x1, c.x1), fminf(r.y1, c.y1) };
        if (!(r.x0 < r.x1 && r.y0 < r.y1)) continue;
        if (!any) { bounds = r; any = true; }
        else bounds = { fminf(bounds.x0, r.x0), fminf(bounds.y0, r.y0),
                        fmaxf(bounds.x1, r.x1), fmaxf(bounds.y1, r.y1) };
    }
    return bounds;
}

// Redirect the context's emission into the layer's CPU staging. All draw
// APIs work unchanged; coordinates are layer-local (offset at DrawCached).
static ClipRect s_clipShadowSave[32];
static uint32_t s_clipStackSave[32];

void BeginCache(CachedLayer* l) {
    Context* c = g;
    if (!l || c->recLayer || c->curWindow) return;
    c->recLayer = l;
    l->recording = VirtualAlloc(l->prims, (size_t)l->primCap * sizeof(Prim),
                                MEM_COMMIT, PAGE_READWRITE) != nullptr;
    if (!l->recording) c->overflow = true;  // discard this recording, preserve the previous version
    memcpy(s_clipStackSave, c->clipStack, sizeof(s_clipStackSave));
    memcpy(s_clipShadowSave, s_clipShadow, sizeof(s_clipShadow));
    c->savePrims = c->prims;   c->savePrimCount = c->primCount; c->savePrimCap = c->primCap;
    c->savePrimPeak = c->primPeak;   // reservations made while recording are the layer's, not the frame's
    c->saveClips = c->clips;   c->saveClipCount = c->clipCount; c->saveClipCap = c->clipCap;
    c->saveCurClip = c->curClip; c->saveClipStackTop = c->clipStackTop;
    c->prims = l->prims;  c->primCount = 0; c->primCap = l->recording ? l->primCap : 0;
    c->clips = l->clips;  c->clipCount = 0; c->clipCap = l->recording ? 16 : 0;
    c->clipStackTop = -1;
    PushClip(-1e7f, -1e7f, 1e7f, 1e7f, false);     // clip 0: unbounded
}
void EndCache() {
    Context* c = g;
    CachedLayer* l = c->recLayer;
    if (!l) return;
    if (l->recording) {
        _mm_sfence();   // retire non-temporal emitters before reading bounds or decommitting pages
        l->primCount = c->primCount;
        l->clipCount = c->clipCount;
        l->bounds = (l->flags & CACHE_RASTERIZE) ? CacheBounds(*l) : ClipRect{};
        static const size_t page = [] { SYSTEM_INFO si; GetSystemInfo(&si); return (size_t)si.dwPageSize; }();
        const size_t used = ((size_t)l->primCount * sizeof(Prim) + page - 1) & ~(page - 1);
        const size_t cap = (size_t)l->primCap * sizeof(Prim);
        if (used < cap) VirtualFree((uint8_t*)l->prims + used, cap - used, MEM_DECOMMIT);
        ++l->version;
        if (!l->primCount) {
            const Prim32BackendHooks* hooks = Prim32GetBackendHooks();
            if (hooks && hooks->releaseCache) hooks->releaseCache(l->id);
        }
        l->recording = false;
    }
    c->recLayer = nullptr;
    c->prims = c->savePrims;   c->primCount = c->savePrimCount; c->primCap = c->savePrimCap;
    c->primPeak = c->savePrimPeak;
    c->clips = c->saveClips;   c->clipCount = c->saveClipCount; c->clipCap = c->saveClipCap;
    c->curClip = c->saveCurClip; c->clipStackTop = c->saveClipStackTop;
    memcpy(c->clipStack, s_clipStackSave, sizeof(s_clipStackSave));
    memcpy(s_clipShadow, s_clipShadowSave, sizeof(s_clipShadow));
}

// Enqueue a cached layer at the current point in the current layer's order.
// Cost per frame: copying its few clip rects; the prims never move.
void DrawCached(CachedLayer* l, Vec2 offset) {
    Context* c = g;
    if (!l || c->recLayer || !l->primCount || s_itemCount >= 96) return;
    FlushLooseSeg();
    if (s_itemCount >= 96) return;   // flushing a loose segment can take the last item
    uint32_t base = c->clipCount;
    if (l->clipCount <= c->clipCap - base) {
        for (uint32_t i = 0; i < l->clipCount; i++) {
            ClipRect r = l->clips[i];
            r.x0 += offset.x; r.y0 += offset.y; r.x1 += offset.x; r.y1 += offset.y;
            c->clips[base + i] = r;                    // single WC write each
        }
        c->clipCount += l->clipCount;
    } else base = UINT32_MAX;   // backend uses the block's layer-local clips instead
    s_items[s_itemCount++] = { 0, l->primCount, l, offset.x, offset.y, base, (uint8_t)c->curLayer };
}

DrawData* EndFrame() {
    Context* c = g;
    FlushLooseSeg();
    DrawData* dd = &c->drawData;
    dd->rangeCount = 0; dd->displaySize = c->io.displaySize;

    // background items first, in submission order
    for (uint32_t i = 0; i < s_itemCount && dd->rangeCount < 160; i++) {
        const DrawItem& it = s_items[i];
        if (it.layer != LAYER_BACKGROUND) continue;
        dd->ranges[dd->rangeCount++] = { it.start, it.count,
            it.cache ? it.cache->name : "(background)", it.cache, it.ox, it.oy, it.clipBase };
    }

    // windows sorted by z (insertion sort; window count is small), topmost last
    Window* order[64]; uint32_t n = 0;
    for (uint32_t i = 0; i < c->windowCount; i++) {
        Window* w = &c->windows[i];
        if (w->inUse && w->lastFrame == c->frameNum && w->primEnd > w->primStart) order[n++] = w;
    }
    for (uint32_t a = 1; a < n; a++) {
        Window* w = order[a]; uint32_t b = a;
        auto key = [](Window* x) { return (int64_t)x->z + (((x->flags & WF_Topmost) != 0) ? (1ll << 40) : 0); };
        while (b && key(order[b - 1]) > key(w)) { order[b] = order[b - 1]; b--; }
        order[b] = w;
    }
    // A window whose whole footprint lies under the opaque body of a window
    // above it contributes nothing: drop its draw. (Its primitives are already
    // in the stream; what this saves is their vertex and pixel work.)
    for (uint32_t i = 0; i < n && dd->rangeCount < 160; i++) {
        const Window* lo = order[i];
        bool hidden = false;
        if (!lo->escapesRect) {
            const float pad = lo->shadowDrawn ? 18.0f : 0.0f;   // offset (3,4) + 1.7 x softness 8
            const float fx0 = lo->pos.x - pad, fy0 = lo->pos.y - pad;
            const float fx1 = lo->pos.x + lo->size.x + pad, fy1 = lo->pos.y + lo->size.y + pad;
            for (uint32_t j = i + 1; j < n && !hidden; j++) {
                const Window* hi = order[j];
                const float in = hi->opaqueInset;
                hidden = in > 0.0f && fx0 >= hi->pos.x + in && fy0 >= hi->pos.y + in &&
                         fx1 <= hi->pos.x + hi->size.x - in && fy1 <= hi->pos.y + hi->size.y - in;
            }
        }
        if (hidden) continue;
        dd->ranges[dd->rangeCount++] = { lo->primStart, lo->primEnd - lo->primStart,
                                         lo->name, nullptr, 0, 0, 0 };
    }

    // foreground items last: above every window
    for (uint32_t i = 0; i < s_itemCount && dd->rangeCount < 160; i++) {
        const DrawItem& it = s_items[i];
        if (it.layer != LAYER_FOREGROUND) continue;
        dd->ranges[dd->rangeCount++] = { it.start, it.count,
            it.cache ? it.cache->name : "(foreground)", it.cache, it.ox, it.oy, it.clipBase };
    }

    dd->totalPrims = c->primCount;
    dd->reservedPrims = c->primPeak > c->primCount ? c->primPeak : c->primCount;
    dd->clipCount  = c->clipCount;

    c->stats.prims  = c->primCount;
    c->stats.clips  = c->clipCount;
    c->stats.ranges = dd->rangeCount;
    c->stats.overflow = c->overflow;
    c->stats.buildMs = (float)((QPC() - c->frameT0) * 1000.0 / QPFreq());
    c->insideFrame = false;
    // Primitives were written into write-combined upload memory, and the text
    // emitter uses non-temporal stores. Both are weakly ordered: retire them
    // once here, before the caller records or submits anything that reads them.
    _mm_sfence();
    return dd;
}
Stats GetStats() { return g->stats; }

// ---------------------------------------------------------------- interaction
struct BtnState { bool hovered, held, clicked; };
static BtnState ButtonBehavior(float x0, float y0, float x1, float y1, uint32_t id) {
    Context* c = g;
    BtnState r = { false, false, false };
    const ClipRect& cl = CurClipRect();
    Vec2 m = c->io.mousePos;
    bool inRect = m.x >= x0 && m.y >= y0 && m.x < x1 && m.y < y1 &&
                  m.x >= cl.x0 && m.y >= cl.y0 && m.x < cl.x1 && m.y < cl.y1;
    bool winHovered = c->curWindow && c->curWindow->id == c->hoveredWindow;
    r.hovered = inRect && winHovered && (c->activeId == 0 || c->activeId == id);
    if (r.hovered) {
        c->hotId = id;
        if (c->mouseClicked[0]) { c->activeId = id; c->activeWindow = c->curWindow->id; c->activeGrabOff = { m.x - x0, m.y - y0 }; }
    }
    if (c->activeId == id) {
        r.held = c->io.mouseDown[0];
        if (c->mouseReleased[0]) { if (r.hovered) r.clicked = true; c->activeId = 0; }
    }
    c->lastItem.x0 = x0; c->lastItem.y0 = y0; c->lastItem.x1 = x1; c->lastItem.y1 = y1;
    c->lastItem.id = id; c->lastItem.hovered = r.hovered; c->lastItem.active = r.held; c->lastItem.clicked = r.clicked;
    c->lastItemFromBehavior = true;
    return r;
}
bool IsItemHovered() { return g->lastItem.hovered; }
bool IsItemActive()  { return g->lastItem.active; }

// -------------------------------------------------------------------- layout
static float ContentLineX() {
    if (s_childTop >= 0) return s_childStack[s_childTop].originX;
    return g->curWindow ? g->curWindow->pos.x + g->style.windowPadding.x : 0.0f;
}

static const uint32_t kPrimHeadroom = 4096;   // free prims guaranteed after every window, widget and text call

static void ItemAdd(float w, float h) {
    Window* win = g->curWindow; if (!win) return;
    ReservePrims(g, kPrimHeadroom);
    float x1 = win->cursor.x + w, y1 = win->cursor.y + h;
    if (g->lastItemFromBehavior) {
        g->lastItemFromBehavior = false;      // rect already set by ButtonBehavior
    } else {
        g->lastItem.x0 = win->cursor.x; g->lastItem.y0 = win->cursor.y;
        g->lastItem.x1 = x1;            g->lastItem.y1 = y1;
        g->lastItem.id = 0;
        g->lastItem.hovered = g->lastItem.active = g->lastItem.clicked = false;
    }
    if (x1 > win->contentMax.x) win->contentMax.x = x1;
    if (y1 > win->contentMax.y) win->contentMax.y = y1;
    win->prevLineH = h > win->lineH ? h : win->lineH;
    win->lineStart = { win->cursor.x, win->cursor.y };
    win->cursor.y = y1 + g->style.itemSpacing.y;
    win->cursor.x = ContentLineX();
    win->lineH = 0;
}
void SameLine(float spacing) {
    Window* win = g->curWindow; if (!win) return;
    if (spacing < 0) spacing = g->style.itemSpacing.x;
    win->cursor.x = g->lastItem.x1 + spacing;
    win->cursor.y = win->lineStart.y;
    win->lineH = win->prevLineH;
}
void Spacing() { Window* w = g->curWindow; if (w) w->cursor.y += g->style.itemSpacing.y; }
void Dummy(Vec2 size) { ItemAdd(size.x, size.y); }
Vec2 GetCursorScreenPos() { return g->curWindow ? g->curWindow->cursor : Vec2{ 0, 0 }; }
void SetCursorScreenPos(Vec2 p) { if (g->curWindow) g->curWindow->cursor = p; }
Vec2 GetContentAvail() {
    Window* w = g->curWindow; if (!w) return { 0, 0 };
    if (s_childTop >= 0) {
        const ChildFrame& ch = s_childStack[s_childTop];
        const float pad = g->style.windowPadding.x;
        return { ch.vx + ch.vw - pad - w->cursor.x,
                 ch.vy + ch.vh - pad - w->cursor.y };
    }
    return { w->pos.x + w->size.x - g->style.windowPadding.x - w->cursor.x,
             w->pos.y + w->size.y - g->style.windowPadding.y - w->cursor.y };
}
float GetFrameHeight() { return g->style.frameHeight; }

bool BeginChild(const char* idStr, Vec2 size, uint32_t flags) {
    Context* c = g;
    Window* w = c->curWindow;
    if (!w || s_childTop >= 15) return false;
    EnsureUiState();

    Vec2 avail = GetContentAvail();
    if (size.x <= 0) size.x = avail.x > 1 ? avail.x : 100.0f;
    if (size.y <= 0) size.y = avail.y > 1 ? avail.y : 100.0f;

    uint32_t id = GetID(idStr);
    Prim32StateEntry* entry = Prim32StateStoreFindOrCreate(&s_uiState, id, c->frameNum);
    if (!entry) return false;

    const Style& st = c->style;
    float vx = w->cursor.x, vy = w->cursor.y;
    float vw = size.x, vh = size.y;

    bool winHover = w->id == c->hoveredWindow;
    Vec2 m = c->io.mousePos;
    bool hovered = winHover &&
        m.x >= vx && m.y >= vy && m.x < vx + vw && m.y < vy + vh;

    if (!(flags & CF_NoBackground))
        DrawRect(c, vx, vy, vx + vw, vy + vh, st.colors[ZC_FrameBg]);
    if (flags & CF_Border)
        DrawRectStroke(c, vx, vy, vx + vw, vy + vh, st.colors[ZC_Border], 0, st.borderSize > 0 ? st.borderSize : 1.0f);

    float padX = st.framePadding.x;
    float padY = st.framePadding.y;
    float scrollX = entry->x;
    float scrollY = entry->y;
    float originX = vx + padX - scrollX;
    float originY = vy + padY - scrollY;

    ChildFrame& ch = s_childStack[++s_childTop];
    ch.id = id; ch.flags = flags; ch.entry = entry;
    ch.vx = vx; ch.vy = vy; ch.vw = vw; ch.vh = vh;
    ch.originX = originX; ch.originY = originY;
    ch.scrollX = scrollX; ch.scrollY = scrollY;
    ch.parentCursor = w->cursor;
    ch.parentContentMax = w->contentMax;
    ch.parentLineStart = w->lineStart;
    ch.parentLineH = w->lineH; ch.parentPrevLineH = w->prevLineH;
    ch.hovered = hovered;

    PushClip(vx, vy, vx + vw, vy + vh, true);
    PushID(idStr);
    w->cursor = { originX, originY };
    w->contentMax = w->cursor;
    w->lineH = w->prevLineH = 0;
    w->lineStart = w->cursor;
    return true;
}

void EndChild() {
    Context* c = g;
    Window* w = c->curWindow;
    if (!w || s_childTop < 0) return;
    ChildFrame ch = s_childStack[s_childTop--];

    float padX = c->style.framePadding.x;
    float padY = c->style.framePadding.y;
    float contentW = w->contentMax.x - ch.originX;
    float contentH = w->contentMax.y - ch.originY;
    if (contentW < 0) contentW = 0;
    if (contentH < 0) contentH = 0;
    float innerW = ch.vw - padX * 2;
    float innerH = ch.vh - padY * 2;
    if (innerW < 1) innerW = 1;
    if (innerH < 1) innerH = 1;

    // Deepest child ends first: consume wheel if this region can scroll.
    float maxScrollX = contentW - innerW; if (maxScrollX < 0) maxScrollX = 0;
    float maxScrollY = contentH - innerH; if (maxScrollY < 0) maxScrollY = 0;
    if (ch.hovered && c->io.mouseWheel != 0.0f && maxScrollY > 0.0f) {
        ch.scrollY -= c->io.mouseWheel * 54.0f;
        c->io.mouseWheel = 0.0f;
    }
    if (ch.scrollX < 0) ch.scrollX = 0;
    if (ch.scrollY < 0) ch.scrollY = 0;
    if (ch.scrollX > maxScrollX) ch.scrollX = maxScrollX;
    if (ch.scrollY > maxScrollY) ch.scrollY = maxScrollY;

    if (ch.entry) {
        ch.entry->x = ch.scrollX;
        ch.entry->y = ch.scrollY;
        ch.entry->extentX = contentW;
        ch.entry->extentY = contentH;
        ch.entry->viewportX = ch.vx;
        ch.entry->viewportY = ch.vy;
        ch.entry->viewportW = ch.vw;
        ch.entry->viewportH = ch.vh;
        ch.entry->flags = ch.flags;
        ch.entry->owner = w->id;
        ch.entry->depth = (uint32_t)(s_childTop + 1);
    }

    bool showVBar = (ch.flags & CF_AlwaysVerticalScrollbar) || maxScrollY > 0.5f;
    if (showVBar && ch.vw > 10 && ch.vh > 10) {
        float barW = 6.0f;
        float bx0 = ch.vx + ch.vw - barW - 2.0f;
        float by0 = ch.vy + 2.0f, by1 = ch.vy + ch.vh - 2.0f;
        DrawRect(c, bx0, by0, bx0 + barW, by1, ColA(c->style.colors[ZC_FrameBgActive], 160));
        float track = by1 - by0;
        float thumbH = track * (innerH / (innerH + maxScrollY));
        if (thumbH < 12.0f) thumbH = 12.0f;
        if (thumbH > track) thumbH = track;
        float t = maxScrollY > 0 ? ch.scrollY / maxScrollY : 0;
        float ty = by0 + (track - thumbH) * t;
        DrawRect(c, bx0, ty, bx0 + barW, ty + thumbH, c->style.colors[ZC_SliderGrab]);
    }

    PopID();
    PopClip();

    // Restore parent layout and advance past the child box.
    w->cursor = ch.parentCursor;
    w->contentMax = ch.parentContentMax;
    w->lineStart = ch.parentLineStart;
    w->lineH = ch.parentLineH;
    w->prevLineH = ch.parentPrevLineH;
    ItemAdd(ch.vw, ch.vh);
}

float GetScrollX() { return s_childTop >= 0 ? s_childStack[s_childTop].scrollX : 0.0f; }
float GetScrollY() { return s_childTop >= 0 ? s_childStack[s_childTop].scrollY : 0.0f; }
void  SetScrollX(float x) {
    if (s_childTop < 0) return;
    s_childStack[s_childTop].scrollX = x;
    if (s_childStack[s_childTop].entry) s_childStack[s_childTop].entry->x = x;
}
void  SetScrollY(float y) {
    if (s_childTop < 0) return;
    s_childStack[s_childTop].scrollY = y;
    if (s_childStack[s_childTop].entry) s_childStack[s_childTop].entry->y = y;
}

// ------------------------------------------------------------------- windows
static Vec2 s_nextPos, s_nextSize; static int s_nextPosMode, s_nextSizeMode; // 0=no,1=once,2=always
void SetNextWindowPos(Vec2 p, bool always)  { s_nextPos = p;  s_nextPosMode = always ? 2 : 1; }
void SetNextWindowSize(Vec2 s, bool always) { s_nextSize = s; s_nextSizeMode = always ? 2 : 1; }

static Window* FindOrCreateWindow(uint32_t id, const char* name) {
    Context* c = g;
    for (uint32_t i = 0; i < c->windowCount; i++)
        if (c->windows[i].inUse && c->windows[i].id == id) return &c->windows[i];
    Window* w = nullptr;
    if (c->windowCount < 64) w = &c->windows[c->windowCount++];
    else return nullptr;
    memset(w, 0, sizeof(*w));
    w->inUse = true; w->id = id;
    const char* e = LabelEnd(name);
    size_t n = (size_t)(e - name); if (n > 23) n = 23;
    memcpy(w->name, name, n); w->name[n] = 0;
    if (!w->name[0]) { memcpy(w->name, "(window)", 9); }
    w->pos = { 60.0f + (c->windowCount % 8) * 40.0f, 60.0f + (c->windowCount % 8) * 40.0f };
    w->size = { 320, 240 };
    w->z = c->zNext++;
    return w;
}

bool Begin(const char* name, uint32_t flags) {
    Context* c = g;
    if (c->recLayer) return false;    // no windows inside cache recording
    FlushLooseSeg();
    uint32_t id = Hash(name, nullptr, 0);
    Window* w = FindOrCreateWindow(id, name);
    if (!w) return false;
    c->curWindow = w;
    w->flags = flags;
    bool firstUse = w->lastFrame == 0;
    w->lastFrame = c->frameNum;

    if (s_nextPosMode)  { if (s_nextPosMode == 2 || firstUse) w->pos = s_nextPos; s_nextPosMode = 0; }
    if (s_nextSizeMode) { w->size = s_nextSize; s_nextSizeMode = 0; }
    if (flags & WF_AutoSize) {
        if (w->autoSizeStore.x > 0) w->size = w->autoSizeStore;
    }

    const Style& st = c->style;
    float tbh = (flags & WF_NoTitleBar) ? 0.0f : st.titleBarHeight;

    // focus: click anywhere in the window brings it to front
    if (c->mouseClicked[0] && c->hoveredWindow == id && !(flags & WF_NoBringToFront))
        w->z = c->zNext++;

    // title-bar drag
    if (!(flags & WF_NoMove) && tbh > 0) {
        uint32_t moveId = id ^ 0x9E3779B9u;
        Vec2 m = c->io.mousePos;
        bool overBar = m.x >= w->pos.x && m.x < w->pos.x + w->size.x &&
                       m.y >= w->pos.y && m.y < w->pos.y + tbh;
        if (overBar && c->hoveredWindow == id && c->mouseClicked[0] && c->activeId == 0) {
            c->activeId = moveId; c->activeWindow = id;
            c->activeGrabOff = { m.x - w->pos.x, m.y - w->pos.y };
        }
        if (c->activeId == moveId) {
            if (c->io.mouseDown[0]) w->pos = { m.x - c->activeGrabOff.x, m.y - c->activeGrabOff.y };
            else c->activeId = 0;
        }
    }

    ReservePrims(c, kPrimHeadroom);
    w->primStart = c->primCount;
    w->shadowDrawn = w->escapesRect = false;
    s_windowClipDepth = 0;            // chrome below pushes and pops its own clips
    w->opaqueInset = 0.0f;
    bool focused = (c->activeWindow == id) || (c->hoveredWindow == id);

    if (!(flags & WF_NoBackground)) {
        const float x0 = w->pos.x, y0 = w->pos.y, x1 = x0 + w->size.x, y1 = y0 + w->size.y;
        // Inside the rect shrunk by the corner radius an opaque background covers
        // every pixel completely, including the antialiased edge.
        const float inset = st.windowRounding > 1.0f ? st.windowRounding : 1.0f;
        const bool opaque = (st.colors[ZC_WindowBg] >> 24) == 255u;
        if (opaque) w->opaqueInset = inset;
        // The shadow sits under the window, so with an opaque background only the
        // ring poking out around it is ever seen: draw just that ring (the same
        // shadow four times, each clipped to one side of the covered interior).
        // A translucent background shows the shadow through, so it keeps the
        // whole quad. Large windows have no shadow either way: that is part of
        // the look by now, whatever it costs.
        const bool ring = opaque && x1 - x0 > 2.0f * inset && y1 - y0 > 2.0f * inset &&
                          c->clipCount + 4 <= c->clipCap && c->clipStackTop < 30;
        if (!(flags & WF_NoShadow) && (w->size.x * w->size.y) < 180000.0f) {
            w->shadowDrawn = true;
            const Col sc = COL32(0, 0, 0, 110);
            if (ring) {
                const float hx0 = x0 + inset, hy0 = y0 + inset, hx1 = x1 - inset, hy1 = y1 - inset, big = 1e7f;
                const ClipRect strips[4] = { { -big, -big, big, hy0 }, { -big, hy1, big, big },
                                             { -big, hy0, hx0, hy1 }, { hx1, hy0, big, hy1 } };
                for (const ClipRect& s : strips) {
                    PushClip(s.x0, s.y0, s.x1, s.y1, true);
                    DrawShadow(c, x0 + 3, y0 + 4, x1 + 3, y1 + 4, sc, st.windowRounding, 8.0f);
                    PopClip();
                }
            } else {
                DrawShadow(c, x0 + 3, y0 + 4, x1 + 3, y1 + 4, sc, st.windowRounding, 8.0f);
            }
        }
        DrawRectRounded(c, x0, y0, x1, y1, st.colors[ZC_WindowBg], st.windowRounding);
        if (tbh > 0) {
            s_windowClip = true;
            PushClip(x0, y0, x1, y0 + tbh, false);
            s_windowClip = false;
            DrawRectRounded(c, x0, y0, x1, y0 + tbh + st.windowRounding,
                            st.colors[focused ? ZC_TitleBarActive : ZC_TitleBar], st.windowRounding);
            PopClip();
            // The title is not clipped to the window: a long one runs past its edge.
            ResolvedFont rf = Prim32ResolveFont(InvalidFontHandle);
            const float tx = x0 + st.windowPadding.x;
            const Vec2 ts = Prim32DrawTextMeasured(c, rf.atlas, tx, y0 + (tbh - GetFontLineHeight()) * 0.5f,
                                                   st.colors[ZC_Text], name, LabelEnd(name));
            if (tx + ts.x > x1 - inset) w->escapesRect = true;
        }
        if (st.borderSize > 0)
            DrawRectStroke(c, x0, y0, x1, y1, st.colors[ZC_Border], st.windowRounding, st.borderSize);
    }

    s_windowClip = true;
    PushClip(w->pos.x, w->pos.y + tbh, w->pos.x + w->size.x, w->pos.y + w->size.y, false);
    s_windowClip = false;
    s_windowClipDepth = c->clipStackTop;
    w->cursor = { w->pos.x + st.windowPadding.x, w->pos.y + tbh + st.windowPadding.y };
    w->contentMax = w->cursor;
    w->lineH = w->prevLineH = 0;
    w->clipIdx = c->curClip;
    return true;
}

void End() {
    Context* c = g;
    Window* w = c->curWindow; if (!w) return;
    while (s_childTop >= 0) EndChild();   // tolerate unbalanced BeginChild
    s_windowClip = true;
    PopClip();
    s_windowClip = false;
    w->primEnd = c->primCount;
    if (w->flags & WF_AutoSize)
        w->autoSizeStore = { w->contentMax.x - w->pos.x + c->style.windowPadding.x,
                             w->contentMax.y - w->pos.y + c->style.windowPadding.y };
    c->curWindow = nullptr;
    s_segStart = c->primCount;
}

// ----------------------------------------------------------------- formatting
static const double   kPow10d[10] = { 1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9 };

// printf for the specs UI text is made of, several times faster than the CRT
// (no locale, no state machine). Returns false, possibly after writing a
// prefix, for anything it does not reproduce exactly; the caller then runs
// vsnprintf over the same arguments. *len is the untruncated length.
static bool FastVFormat(char* out, size_t cap, const char* fmt, va_list ap, int* len) {
    size_t n = 0;
    char tmp[24];
    for (const char* f = fmt; *f; ) {
        if (*f != '%') { if (n + 1 < cap) out[n] = *f; n++; f++; continue; }
        f++;
        if (*f == '%') { if (n + 1 < cap) out[n] = '%'; n++; f++; continue; }
        bool zero = false, plus = false;
        for (;; f++) { if (*f == '0') zero = true; else if (*f == '+') plus = true; else break; }
        int width = 0, prec = -1;
        if (*f >= '1' && *f <= '9') { width = *f++ - '0'; if (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0'); }
        if (*f == '.') {
            f++;
            if (*f < '0' || *f > '9') return false;
            prec = *f++ - '0';
        }
        const bool ll = f[0] == 'l' && f[1] == 'l';
        if (ll) f += 2;
        const char conv = *f++;
        int digits = 0;
        bool neg = false;
        switch (conv) {
        case 's': {
            if (zero || plus || width || prec >= 0 || ll) return false;
            const char* s = va_arg(ap, const char*);
            if (!s) return false;
            for (; *s; s++, n++) if (n + 1 < cap) out[n] = *s;
        } continue;
        case 'c':
            if (zero || plus || width || prec >= 0 || ll) return false;
            if (n + 1 < cap) out[n] = (char)va_arg(ap, int); else (void)va_arg(ap, int);
            n++;
            continue;
        case 'd': case 'i': case 'u': {
            if (prec >= 0) return false;
            uint64_t mag;
            if (conv == 'u') {
                mag = ll ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned int);
                plus = false;                       // the sign flag does not apply to unsigned
            } else {
                const long long v = ll ? va_arg(ap, long long) : va_arg(ap, int);
                neg = v < 0;
                mag = neg ? 0ull - (uint64_t)v : (uint64_t)v;
            }
            do { tmp[digits++] = (char)('0' + mag % 10u); mag /= 10u; } while (mag);
        } break;
        case 'f': {
            if (ll) return false;
            if (prec < 0) prec = 6;
            const double v = va_arg(ap, double);
            uint64_t bits; memcpy(&bits, &v, sizeof(bits));
            if (((bits >> 52) & 0x7FFu) == 0x7FFu) return false;      // inf / nan
            neg = (bits >> 63) != 0;                                   // includes -0.0, like printf
            bits &= ~(1ull << 63);
            double a; memcpy(&a, &bits, sizeof(a));
            const double scaled = a * kPow10d[prec];
            if (!(scaled < 4503599627370496.0)) return false;          // 2^52: digits no longer exact
            const double whole = floor(scaled), frac = scaled - whole;
            // printf rounds the exact value. The product above is off by at most
            // half an ulp, which can only flip the decision this close to a tie.
            const double tie = frac - 0.5;
            if ((tie < 0 ? -tie : tie) <= scaled * 4.5e-16) return false;
            uint64_t m = (uint64_t)whole + (frac > 0.5 ? 1u : 0u);
            for (int i = 0; i < prec; i++) { tmp[digits++] = (char)('0' + m % 10u); m /= 10u; }
            if (prec) tmp[digits++] = '.';
            do { tmp[digits++] = (char)('0' + m % 10u); m /= 10u; } while (m);
        } break;
        default: return false;
        }
        const char sign = neg ? '-' : plus ? '+' : 0;
        const int total = digits + (sign ? 1 : 0);
        if (!zero) for (int i = total; i < width; i++, n++) if (n + 1 < cap) out[n] = ' ';
        if (sign) { if (n + 1 < cap) out[n] = sign; n++; }
        if (zero) for (int i = total; i < width; i++, n++) if (n + 1 < cap) out[n] = '0';
        while (digits) { if (n + 1 < cap) out[n] = tmp[digits - 1]; n++; digits--; }
    }
    if (cap) out[n < cap ? n : cap - 1] = 0;
    *len = (int)n;
    return true;
}

static int VFormat(char* out, size_t cap, const char* fmt, va_list ap) {
    va_list retry; va_copy(retry, ap);
    int len = 0;
    if (!FastVFormat(out, cap, fmt, ap, &len)) len = vsnprintf(out, cap, fmt, retry);
    va_end(retry);
    if (len < 0 || !cap) return 0;
    return len < (int)cap ? len : (int)cap - 1;
}

int Format(char* out, size_t cap, const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    const int len = VFormat(out, cap, fmt, ap);
    va_end(ap);
    return len;
}

// ------------------------------------------------------------------- widgets
// Widgets that cannot touch the clip rect keep their layout and interaction
// and emit nothing. Vertical only: that is the direction lists scroll in, and
// labels overhang their item sideways.
static inline bool ItemHiddenY(float y0, float y1) {
    const ClipRect& cl = CurClipRect();
    return cl.x1 <= cl.x0 || cl.y1 <= cl.y0 || y0 >= cl.y1 || y1 <= cl.y0;
}

static void TextLine(Col col, const char* text, const char* end) {
    Context* c = g; Window* w = c->curWindow; if (!w) return;
    // The draw position does not depend on the size, so one walk does both.
    ResolvedFont rf = Prim32ResolveFont(InvalidFontHandle);
    Vec2 sz = TextItem(c, rf.atlas, w->cursor.x, w->cursor.y, col, text, end);
    ItemAdd(sz.x, sz.y);
}
void Text(const char* text) { TextLine(g->style.colors[ZC_Text], text, nullptr); }
void TextColored(Col col, const char* text) { TextLine(col, text, nullptr); }
void TextF(const char* fmt, ...) {
    Context* c = g;
    va_list ap; va_start(ap, fmt);
    const int len = VFormat(c->textScratch, sizeof(c->textScratch), fmt, ap);
    va_end(ap);
    TextLine(c->style.colors[ZC_Text], c->textScratch, c->textScratch + len);
}

bool BeginListClip(int rowCount, float rowHeight, int* first, int* last) {
    Context* c = g; Window* w = c->curWindow;
    *first = *last = 0;
    if (!w || s_listClip.win || rowCount <= 0) return false;
    if (rowHeight <= 0) rowHeight = Prim32ResolveFont(InvalidFontHandle).atlas->lineHeight;
    const float stride = rowHeight + c->style.itemSpacing.y;
    const ClipRect& cl = CurClipRect();
    const float y = w->cursor.y;
    // one row of slack each way, for the same reason TextItem keeps a line
    float a = floorf((cl.y0 - y) / stride) - 1.0f, b = ceilf((cl.y1 - y) / stride) + 1.0f;
    if (cl.x1 <= cl.x0 || cl.y1 <= cl.y0) a = b = 0.0f;
    if (a < 0.0f) a = 0.0f;
    if (b > (float)rowCount) b = (float)rowCount;
    if (b < a) b = a;
    s_listClip = { w, y, stride, rowCount };
    w->cursor.y = y + a * stride;
    *first = (int)a; *last = (int)b;
    return b > a;
}
void EndListClip() {
    Window* w = g->curWindow;
    if (!w || s_listClip.win != w) return;
    const float endY = s_listClip.startY + (float)s_listClip.count * s_listClip.stride;
    const float bottom = endY - g->style.itemSpacing.y;
    if (bottom > w->contentMax.y) w->contentMax.y = bottom;
    w->cursor = { ContentLineX(), endY };
    w->lineH = 0;
    s_listClip.win = nullptr;
}

bool Button(const char* label, Vec2 size) {
    Context* c = g; Window* w = c->curWindow; if (!w) return false;
    const Style& st = c->style;
    const char* lblEnd = LabelEnd(label);
    Vec2 ts = TextSize(c, label, lblEnd);
    float bw = size.x > 0 ? size.x : ts.x + st.framePadding.x * 2;
    float bh = size.y > 0 ? size.y : st.frameHeight;
    float x0 = w->cursor.x, y0 = w->cursor.y;
    uint32_t id = GetID(label);
    BtnState bs = ButtonBehavior(x0, y0, x0 + bw, y0 + bh, id);
    if (!ItemHiddenY(y0 - ts.y, y0 + bh + ts.y)) {
        Col col = st.colors[bs.held ? ZC_ButtonActive : bs.hovered ? ZC_ButtonHovered : ZC_Button];
        DrawRectRounded(c, x0, y0, x0 + bw, y0 + bh, col, st.frameRounding);
        DrawText(c, x0 + (bw - ts.x) * 0.5f, y0 + (bh - ts.y) * 0.5f, st.colors[ZC_Text], label, lblEnd);
    }
    ItemAdd(bw, bh);
    return bs.clicked;
}

bool InvisibleButton(const char* idStr, Vec2 size) {
    Context* c = g; Window* w = c->curWindow; if (!w) return false;
    uint32_t id = GetID(idStr);
    float x0 = w->cursor.x, y0 = w->cursor.y;
    BtnState bs = ButtonBehavior(x0, y0, x0 + size.x, y0 + size.y, id);
    ItemAdd(size.x, size.y);
    return bs.clicked;
}

bool Checkbox(const char* label, bool* v) {
    Context* c = g; Window* w = c->curWindow; if (!w) return false;
    const Style& st = c->style;
    const char* lblEnd = LabelEnd(label);
    float sz = st.frameHeight - 4;
    float x0 = w->cursor.x, y0 = w->cursor.y + 2;
    uint32_t id = GetID(label);
    Vec2 ts = TextSize(c, label, lblEnd);
    BtnState bs = ButtonBehavior(x0, y0, x0 + sz + st.itemSpacing.x + ts.x, y0 + sz, id);
    if (bs.clicked) *v = !*v;
    if (!ItemHiddenY(y0 - ts.y, y0 + sz + ts.y)) {
        Col bg = st.colors[bs.held ? ZC_FrameBgActive : bs.hovered ? ZC_FrameBgHovered : ZC_FrameBg];
        DrawRectRounded(c, x0, y0, x0 + sz, y0 + sz, bg, 3.0f);
        if (*v) {
            float p = sz * 0.22f;
            DrawLine(c, x0 + p, y0 + sz * 0.55f, x0 + sz * 0.42f, y0 + sz - p, st.colors[ZC_CheckMark], 2.2f);
            DrawLine(c, x0 + sz * 0.42f, y0 + sz - p, x0 + sz - p, y0 + p, st.colors[ZC_CheckMark], 2.2f);
        }
        DrawText(c, x0 + sz + st.itemSpacing.x, y0 + (sz - ts.y) * 0.5f, st.colors[ZC_Text], label, lblEnd);
    }
    ItemAdd(sz + st.itemSpacing.x + ts.x, st.frameHeight - 2);
    return bs.clicked;
}

static bool SliderScalar(const char* label, float* v, float vMin, float vMax, const char* valText) {
    Context* c = g; Window* w = c->curWindow; if (!w) return false;
    const Style& st = c->style;
    const char* lblEnd = LabelEnd(label);
    float availW = GetContentAvail().x;
    float sw = availW * 0.60f; if (sw < 60) sw = 60;
    float x0 = w->cursor.x, y0 = w->cursor.y, x1 = x0 + sw, y1 = y0 + st.frameHeight;
    uint32_t id = GetID(label);
    BtnState bs = ButtonBehavior(x0, y0, x1, y1, id);
    bool changed = false;
    if (c->activeId == id && c->io.mouseDown[0]) {
        float t = (c->io.mousePos.x - x0 - 6) / (sw - 12);
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        float nv = vMin + t * (vMax - vMin);
        if (nv != *v) { *v = nv; changed = true; }
    }
    ResolvedFont rf = Prim32ResolveFont(InvalidFontHandle);
    Vec2 lts;
    if (ItemHiddenY(y0 - rf.atlas->lineHeight, y1 + rf.atlas->lineHeight)) {
        lts = MeasureRun(rf.atlas, label, lblEnd);
    } else {
        Col bg = st.colors[bs.held ? ZC_FrameBgActive : bs.hovered ? ZC_FrameBgHovered : ZC_FrameBg];
        DrawRectRounded(c, x0, y0, x1, y1, bg, st.frameRounding);
        float t = (vMax > vMin) ? (*v - vMin) / (vMax - vMin) : 0;
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        float gx = x0 + 6 + t * (sw - 12);
        DrawRectRounded(c, gx - 5, y0 + 3, gx + 5, y1 - 3,
                        st.colors[bs.held ? ZC_SliderGrabActive : ZC_SliderGrab], 3.0f);
        Vec2 vts = TextSize(c, valText);
        DrawText(c, x0 + (sw - vts.x) * 0.5f, y0 + (st.frameHeight - vts.y) * 0.5f, st.colors[ZC_Text], valText);
        // The label's position never depends on its width, so the draw returns it.
        lts = Prim32DrawTextMeasured(c, rf.atlas, x1 + st.itemSpacing.x,
                                     y0 + (st.frameHeight - rf.atlas->lineHeight) * 0.5f,
                                     st.colors[ZC_Text], label, lblEnd);
    }
    ItemAdd(sw + st.itemSpacing.x + lts.x, st.frameHeight);
    return changed;
}
bool SliderFloat(const char* label, float* v, float vMin, float vMax, const char* fmt) {
    char buf[64]; Format(buf, 64, fmt, *v);
    return SliderScalar(label, v, vMin, vMax, buf);
}
bool SliderInt(const char* label, int* v, int vMin, int vMax) {
    float f = (float)*v;
    char buf[64]; Format(buf, 64, "%d", *v);
    bool ch = SliderScalar(label, &f, (float)vMin, (float)vMax, buf);
    if (ch) *v = (int)(f + (f >= 0 ? 0.5f : -0.5f));
    return ch;
}

void ProgressBar(float frac, Vec2 size) {
    Context* c = g; Window* w = c->curWindow; if (!w) return;
    const Style& st = c->style;
    float bw = size.x > 0 ? size.x : GetContentAvail().x;
    float bh = size.y > 0 ? size.y : st.frameHeight * 0.6f;
    float x0 = w->cursor.x, y0 = w->cursor.y;
    frac = frac < 0 ? 0 : frac > 1 ? 1 : frac;
    if (!ItemHiddenY(y0, y0 + bh)) {
        DrawRectRounded(c, x0, y0, x0 + bw, y0 + bh, st.colors[ZC_FrameBg], st.frameRounding);
        if (frac > 0.001f)
            DrawRectRounded(c, x0, y0, x0 + bw * frac, y0 + bh, st.colors[ZC_ProgressFill], st.frameRounding);
    }
    ItemAdd(bw, bh);
}

void Separator() {
    Context* c = g; Window* w = c->curWindow; if (!w) return;
    float x0 = w->pos.x + c->style.windowPadding.x;
    float x1 = w->pos.x + w->size.x - c->style.windowPadding.x;
    if (!ItemHiddenY(w->cursor.y, w->cursor.y + 7))
        DrawLine(c, x0, w->cursor.y + 3, x1, w->cursor.y + 3, c->style.colors[ZC_Border], 1.0f);
    w->cursor.y += 7;
}

} // namespace prim32
