// ============================================================================
// Text emitter regression tests.
//
// The text hot path is hand-vectorized (two non-temporal stores per glyph, pen
// kept in a vector register) and gets edited for speed regularly. These tests
// pin the OUTPUT so that stays a pure optimization: an independent scalar
// oracle recomputes every primitive from the glyph table and compares raw float
// bits, so a one-ulp drift in the pixel snapping fails.
//
// The oracle is deliberately a separate implementation rather than a frozen
// golden file: a golden would bake in whichever Segoe UI ships with the local
// Windows and fail on any other machine. Recomputing from FontAtlas makes the
// tests font-independent while still checking the exact arithmetic.
//
// Runs headless: the resource layer's backend hooks are optional, so the glyph
// cache rasterizes and packs without a window, a device or a swapchain.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#ifdef DrawText
#undef DrawText
#endif

#include <prim32/prim32.h>
#include "prim32_internal.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <malloc.h>

namespace {

int failures = 0;

void Check(bool condition, const char* expression, int line) {
    if (!condition) {
        std::fprintf(stderr, "text emit test failed at line %d: %s\n", line, expression);
        ++failures;
    }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

// ---------------------------------------------------------------- the oracle
// Independent re-derivation of Kern(): reads only public FontAtlas fields.
float OracleKern(const prim32::FontAtlas* fa, uint32_t a, uint32_t b) {
    if (!fa->kernCount) return 0.0f;
    if (a - 32u < 95u && b - 32u < 95u)
        return fa->kernAscii ? (float)fa->kernAscii[(a - 32u) * 95u + (b - 32u)] : 0.0f;
    const uint32_t key = (a << 16) | b;
    for (uint32_t i = 0; i < fa->kernCount; i++)          // linear on purpose:
        if (fa->kernKeys[i] == key) return fa->kernVals[i];   // not the same search
    return 0.0f;
}

// floor(v + 0.5), matching RoundPx. Written the long way so it does not share
// an implementation with the code under test.
float OracleSnap(float v) {
    float t = v + 0.5f;
    float f = (float)(int)t;
    return f > t ? f - 1.0f : f;
}

struct Expected {
    float    x0, y0, x1, y1;
    uint32_t uv0, uv1, color, meta;
};

// Recomputes the primitives DrawText should emit, plus the size TextSize should
// report, straight from the glyph metrics.
int BuildOracle(prim32::FontAtlas* fa, float x, float y, prim32::Col col, uint32_t clipIndex,
                const prim32::ClipRect& clip, const char* text, const char* end,
                Expected* out, int cap, prim32::Vec2* size) {
    using namespace prim32;
    if (!end) end = text + strlen(text);
    const float originX = OracleSnap(x);
    const float lineH   = OracleSnap(fa->lineHeight);
    float penX = originX;
    float baseline = OracleSnap(y + fa->ascent);
    float maxW = 0.0f;
    int   lines = 0, n = 0;
    uint32_t prev = 0;
    const char* s = text;
    // Line counting mirrors Prim32MeasureAtlas, which counts one line per loop
    // iteration: a trailing '\n' that consumes the last character therefore adds
    // no line ("a\n" is one line, "a\nb" is two). Layout depends on this exact
    // rule, so the oracle reproduces it rather than picking its own convention.
    bool atLineStart = true;
    while (s < end && *s) {
        uint32_t cp = Prim32Utf8Next(&s, end);
        if (atLineStart) { lines++; atLineStart = false; }
        if (cp == (uint32_t)'\n') {
            if (penX - originX > maxW) maxW = penX - originX;
            penX = originX; baseline += lineH; prev = 0;
            atLineStart = true;
            continue;
        }
        if (cp < 32) continue;
        Glyph* gl = Prim32GlyphFast(fa, cp);
        if (prev) penX += OracleKern(fa, prev, cp);
        const float left = OracleSnap(penX + gl->x0);
        if (gl->w > 0.0f && n < cap && clip.x0 < clip.x1 && clip.y0 < clip.y1 &&
            left < clip.x1 && left + gl->w > clip.x0) {
            Expected& e = out[n++];
            e.x0 = left;
            e.y0 = OracleSnap(baseline + gl->y0);
            e.x1 = e.x0 + gl->w;
            e.y1 = e.y0 + gl->h;
            e.uv0 = gl->uv0; e.uv1 = gl->uv1;
            e.color = col;
            e.meta = PackMeta(PRIM_GLYPH, clipIndex, gl->texSlot);
        }
        penX += gl->advance;
        prev = cp < 0x10000 ? cp : 0;
    }
    if (penX - originX > maxW) maxW = penX - originX;
    if (lines == 0) lines = 1;
    if (size) *size = Vec2{ maxW, fa->lineHeight * (float)lines };
    return n;
}

bool SameBits(float a, float b) {
    uint32_t ua, ub;
    memcpy(&ua, &a, 4); memcpy(&ub, &b, 4);
    return ua == ub;
}

bool Matches(const prim32::Prim& p, const Expected& e) {
    return SameBits(p.x0, e.x0) && SameBits(p.y0, e.y0) &&
           SameBits(p.x1, e.x1) && SameBits(p.y1, e.y1) &&
           p.uv0 == e.uv0 && p.uv1 == e.uv1 && p.color == e.color && p.meta == e.meta;
}

// ------------------------------------------------------------------ fixtures
struct Case { float x, y; const char* text; const char* end; const char* what; };

const char kLabelled[] = "Slider label##hiddenid";

const Case kCases[] = {
    { 10.0f,   20.0f,   "The quick brown fox jumps over the lazy dog", nullptr, "plain ascii" },
    { 10.25f,  20.75f,  "Fractional origin 1234567890",               nullptr, "fractional origin" },
    { -3.5f,   -1.5f,   "negative origin",                            nullptr, "negative origin" },
    { -35.75f,  5.0f,   "offscreen prefix",                           nullptr, "starts off display" },
    { 1258.5f,  5.0f,   "offscreen suffix",                           nullptr, "ends off display" },
    { 100.5f,  50.5f,   "multi\nline\ntext",                          nullptr, "multi-line" },
    { 0.0f,    0.0f,    "AV Ta We Yo P. F, LT rt",                    nullptr, "kerning pairs" },
    { 7.125f,  33.875f, "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82 mixed", nullptr, "non-ascii (hash path)" },
    { 4.0f,    9.0f,    "trailing newline\n",                         nullptr, "trailing newline" },
    { 4.0f,    9.0f,    "",                                           nullptr, "empty string" },
    { 12.0f,   40.0f,   kLabelled, kLabelled + 12,                    "explicit end (## suffix)" },
};

prim32::FrameMem g_mem;

void FrameBegin(prim32::Context* ctx) {
    (void)ctx;
    prim32::IO io = {};
    io.displaySize = { 1280, 720 };
    prim32::NewFrame(g_mem, io);
}

// Every emitted primitive matches the oracle bit for bit, and TextSize agrees
// with the oracle's measurement.
void TestEmitMatchesOracle(prim32::Context* ctx) {
    using namespace prim32;
    static Expected exp[4096];
    for (const Case& c : kCases) {
        FrameBegin(ctx);
        const uint32_t clip = ctx->curClip;
        Vec2 wantSize;
        const ClipRect screen = { 0, 0, ctx->io.displaySize.x, ctx->io.displaySize.y };
        const int wantN = BuildOracle(&ctx->font, c.x, c.y, COL32(226, 229, 235, 255), clip,
                                      screen, c.text, c.end, exp, 4096, &wantSize);
        ResolvedFont rf = Prim32ResolveFont(InvalidFontHandle);
        const Vec2 fused = Prim32DrawTextMeasured(ctx, rf.atlas, c.x, c.y,
                                                  COL32(226, 229, 235, 255), c.text, c.end);
        const uint32_t gotN = ctx->primCount;
        EndFrame();

        if ((int)gotN != wantN) {
            std::fprintf(stderr, "  [%s] prim count %u, expected %d\n", c.what, gotN, wantN);
            ++failures;
            continue;
        }
        for (int i = 0; i < wantN; i++) {
            const Prim& p = g_mem.prims[i];
            const Expected& e = exp[i];
            if (!Matches(p, e)) {
                std::fprintf(stderr,
                    "  [%s] prim %d mismatch: got (%.4f %.4f %.4f %.4f) meta %08x"
                    " want (%.4f %.4f %.4f %.4f) meta %08x\n",
                    c.what, i, p.x0, p.y0, p.x1, p.y1, p.meta,
                    e.x0, e.y0, e.x1, e.y1, e.meta);
                ++failures;
                break;
            }
        }

        const Vec2 measured = MeasureText(c.text, c.end);
        if (!SameBits(measured.x, wantSize.x) || !SameBits(measured.y, wantSize.y)) {
            std::fprintf(stderr, "  [%s] MeasureText (%.4f, %.4f) != oracle (%.4f, %.4f)\n",
                         c.what, measured.x, measured.y, wantSize.x, wantSize.y);
            ++failures;
        }
        // The whole point of the fusion: widgets take their layout size from the
        // draw. If this ever drifts from MeasureText, every Text/TextF in the UI
        // silently shifts.
        if (!SameBits(fused.x, measured.x) || !SameBits(fused.y, measured.y)) {
            std::fprintf(stderr, "  [%s] fused draw size (%.4f, %.4f) != MeasureText (%.4f, %.4f)\n",
                         c.what, fused.x, fused.y, measured.x, measured.y);
            ++failures;
        }
    }
}

// Glyph quads must land on whole pixels: the atlas is 1:1 with screen pixels,
// so a fractional quad blends two texel columns into every output pixel. That
// is the blur b864a63 removed, and it is easy to reintroduce.
void TestWholePixelSnapping(prim32::Context* ctx) {
    using namespace prim32;
    const float offsets[] = { 0.0f, 0.25f, 0.5f, 0.75f, 0.999f, -0.4f };
    for (float off : offsets) {
        FrameBegin(ctx);
        DrawText(ctx, 40.0f + off, 60.0f + off, COL32(255, 255, 255, 255),
                 "Snapping WAVE joy 019");
        const uint32_t n = ctx->primCount;
        EndFrame();
        CHECK(n > 0);
        for (uint32_t i = 0; i < n; i++) {
            const Prim& p = g_mem.prims[i];
            CHECK(p.x0 == (float)(int)p.x0);
            CHECK(p.y0 == (float)(int)p.y0);
            // the extent stays exactly the bitmap size, so the quad never scales
            CHECK(p.x1 - p.x0 == (float)(int)(p.x1 - p.x0));
            CHECK(p.y1 - p.y0 == (float)(int)(p.y1 - p.y0));
            CHECK(p.x1 > p.x0 && p.y1 > p.y0);
            CHECK((p.meta & 15u) == PRIM_GLYPH);
        }
    }
}

// Moving the origin by a whole pixel must move every quad by exactly that much.
void TestWholePixelTranslation(prim32::Context* ctx) {
    using namespace prim32;
    static Prim first[2048];
    const char* s = "Translation invariance 42";

    FrameBegin(ctx);
    DrawText(ctx, 30.0f, 70.0f, COL32(200, 210, 220, 255), s);
    const uint32_t n0 = ctx->primCount;
    EndFrame();
    CHECK(n0 > 0 && n0 <= 2048);
    memcpy(first, g_mem.prims, sizeof(Prim) * (n0 < 2048 ? n0 : 2048));

    FrameBegin(ctx);
    DrawText(ctx, 47.0f, 82.0f, COL32(200, 210, 220, 255), s);
    const uint32_t n1 = ctx->primCount;
    EndFrame();
    CHECK(n1 == n0);
    for (uint32_t i = 0; i < n0 && i < n1; i++) {
        CHECK(g_mem.prims[i].x0 - first[i].x0 == 17.0f);
        CHECK(g_mem.prims[i].y0 - first[i].y0 == 12.0f);
        CHECK(g_mem.prims[i].uv0 == first[i].uv0);
        CHECK(g_mem.prims[i].uv1 == first[i].uv1);
    }
}

// Consecutive lines sit exactly one line height apart, and a '\n' resets the pen.
void TestLineAdvance(prim32::Context* ctx) {
    using namespace prim32;
    FrameBegin(ctx);
    const uint32_t clip = ctx->curClip;
    (void)clip;
    DrawText(ctx, 25.0f, 25.0f, COL32(255, 255, 255, 255), "Ax\nAx");
    const uint32_t n = ctx->primCount;
    EndFrame();
    CHECK(n == 4);
    if (n == 4) {
        const float lineH = (float)(int)(ctx->font.lineHeight + 0.5f);
        CHECK(g_mem.prims[2].x0 == g_mem.prims[0].x0);         // pen reset
        CHECK(g_mem.prims[2].y0 - g_mem.prims[0].y0 == lineH); // exactly one line
        CHECK(g_mem.prims[3].x0 == g_mem.prims[1].x0);
    }
}

// Same input, same output -- guards against state leaking between calls (the
// cached {color, meta} pair and the atlas-slot latch in particular).
void TestDeterminism(prim32::Context* ctx) {
    using namespace prim32;
    static Prim a[2048];
    const char* s = "Determinism check, twice over. 0123456789";

    FrameBegin(ctx);
    DrawText(ctx, 11.5f, 13.5f, COL32(1, 2, 3, 255), s);
    const uint32_t n0 = ctx->primCount;
    EndFrame();
    memcpy(a, g_mem.prims, sizeof(Prim) * (n0 < 2048 ? n0 : 2048));

    FrameBegin(ctx);
    DrawText(ctx, 11.5f, 13.5f, COL32(1, 2, 3, 255), s);
    const uint32_t n1 = ctx->primCount;
    EndFrame();
    CHECK(n1 == n0);
    CHECK(memcmp(a, g_mem.prims, sizeof(Prim) * (n0 < 2048 ? n0 : 2048)) == 0);
}

// Kerning has to actually reach the pen, not just exist in the table.
void TestKerningApplied(prim32::Context* ctx) {
    using namespace prim32;
    FontAtlas* fa = &ctx->font;
    if (!fa->kernCount || !fa->kernAscii) return;      // font has no ASCII pairs
    uint32_t a = 0, b = 0;
    for (uint32_t i = 32; i < 127 && !a; i++)
        for (uint32_t j = 32; j < 127; j++)
            if (fa->kernAscii[(i - 32) * 95 + (j - 32)] != 0) { a = i; b = j; break; }
    if (!a) return;
    const float kern = (float)fa->kernAscii[(a - 32) * 95 + (b - 32)];
    char pair[3] = { (char)a, (char)b, 0 };
    char one[2]  = { (char)a, 0 };
    char two[2]  = { (char)b, 0 };
    const float wPair = MeasureText(pair).x;
    const float wSum  = MeasureText(one).x + MeasureText(two).x;
    CHECK(wPair == wSum + kern);
}

// Format() promises snprintf's exact output: its fast path must either produce
// the same bytes or decline. Values include ties, negatives that round to zero,
// and magnitudes on both sides of the fast path's range.
void TestFormatMatchesSnprintf() {
    using namespace prim32;
    char got[96], want[96];
    auto same = [&](const char* fmt, int wantLen, int gotLen) {
        if (wantLen >= (int)sizeof(want)) wantLen = (int)sizeof(want) - 1;   // Format reports what it wrote
        if (wantLen != gotLen || strcmp(got, want) != 0) {
            std::fprintf(stderr, "  Format(\"%s\") = \"%s\" (%d), snprintf = \"%s\" (%d)\n", fmt, got, gotLen, want, wantLen);
            ++failures;
        }
    };
    static const char* const kFloatFmts[] = { "%.0f", "%.1f", "%.2f", "%.3f", "%7.3f", "%5.1f%%", "%+.2f", "%06.2f",
                                              "%f", "%.1f px", "v=%.9f", "%.6f", "%10.4f" };
    static const double kSpecial[] = { 0.0, -0.0, 0.5, 1.5, 2.5, -0.5, 0.125, 0.375, 1e-9, -1e-9, 0.05, 0.15, 0.25, 0.35,
                                       1.005, 2.675, 999.9995, 123456789.125, 1e15, 4.5e15, 1e22, -1e22, 1e300,
                                       0.1, 0.2, 0.3, 0.7, 99.995, -99.995, 4503599627370495.0 };
    uint32_t seed = 0x9E3779B9u;
    auto rnd = [&]() { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
    for (const char* fmt : kFloatFmts) {
        for (double v : kSpecial) same(fmt, snprintf(want, sizeof(want), fmt, v), Format(got, sizeof(got), fmt, v));
        for (int i = 0; i < 20000; i++) {
            // spread over many magnitudes, plus values sitting exactly on decimal ties
            double v = (double)(int32_t)rnd() / (double)(1u << (rnd() % 31));
            if ((i & 7) == 0) v = (double)((int32_t)rnd() % 2000001) / 2000.0;
            same(fmt, snprintf(want, sizeof(want), fmt, v), Format(got, sizeof(got), fmt, v));
        }
    }
    static const char* const kIntFmts[] = { "%d", "%i", "%5d", "%05d", "%+d", "%02d", "%04d", "n=%d!", "%12d" };
    static const int kInts[] = { 0, 1, -1, 9, 10, -10, 99999, 100000, 2147483647, (-2147483647 - 1) };
    for (const char* fmt : kIntFmts) {
        for (int v : kInts) same(fmt, snprintf(want, sizeof(want), fmt, v), Format(got, sizeof(got), fmt, v));
        for (int i = 0; i < 2000; i++) { int v = (int)rnd(); same(fmt, snprintf(want, sizeof(want), fmt, v), Format(got, sizeof(got), fmt, v)); }
    }
    static const unsigned long long kBig[] = { 0ull, 1ull, 18446744073709551615ull, 9223372036854775808ull, 1234567890123ull };
    for (unsigned long long v : kBig) {
        same("%llu", snprintf(want, sizeof(want), "%llu", v), Format(got, sizeof(got), "%llu", v));
        same("%lld", snprintf(want, sizeof(want), "%lld", (long long)v), Format(got, sizeof(got), "%lld", (long long)v));
        same("%u", snprintf(want, sizeof(want), "%u", (unsigned)v), Format(got, sizeof(got), "%u", (unsigned)v));
        same("%+u", snprintf(want, sizeof(want), "%+u", (unsigned)v), Format(got, sizeof(got), "%+u", (unsigned)v));
    }
    // mixed specs, and specs the fast path must hand to the CRT untouched
    same("mix", snprintf(want, sizeof(want), "row %04d  value %.3f  %s %c%%", 42, 5.754, "idle", 'x'),
                Format(got, sizeof(got), "row %04d  value %.3f  %s %c%%", 42, 5.754, "idle", 'x'));
    same("fallback", snprintf(want, sizeof(want), "%-8s|%6s|%x|%e|%.12f|%3c", "ab", "cd", 255, 1.5, 0.1, 'q'),
                     Format(got, sizeof(got), "%-8s|%6s|%x|%e|%.12f|%3c", "ab", "cd", 255, 1.5, 0.1, 'q'));
    // truncation: same bytes, and the length that was actually written
    char small[8], smallWant[8];
    const int n = Format(small, sizeof(small), "%d-%s", 123456, "abcdef");
    snprintf(smallWant, sizeof(smallWant), "%d-%s", 123456, "abcdef");
    CHECK(n == 7 && strcmp(small, smallWant) == 0);
}

// TextSize runs the emitter's own loop with the stores compiled out. It has to
// agree with the resource layer's MeasureText, which is a separate walk.
void TestTextSizeMatchesMeasureText(prim32::Context* ctx) {
    using namespace prim32;
    for (const Case& c : kCases) {
        const Vec2 a = TextSize(ctx, c.text, c.end), b = MeasureText(c.text, c.end);
        if (!SameBits(a.x, b.x) || !SameBits(a.y, b.y)) {
            std::fprintf(stderr, "  [%s] TextSize (%.4f, %.4f) != MeasureText (%.4f, %.4f)\n", c.what, a.x, a.y, b.x, b.y);
            ++failures;
        }
    }
}

// Text that cannot touch the clip rect emits nothing; text that can, emits
// exactly what it did unclipped. The risk is culling something visible.
void TestClipCulling(prim32::Context* ctx) {
    using namespace prim32;
    const float lh = ctx->font.lineHeight;
    const char* one = "culling probe";
    const char* multi = "line one\nline two\nline three\nline four";
    FrameBegin(ctx);
    DrawText(ctx, 10.0f, 100.0f, 0xFFFFFFFFu, one);
    const uint32_t full = ctx->primCount;
    EndFrame();
    CHECK(full > 0);
    struct Probe { float y; const char* text; bool visible; };
    const Probe probes[] = {
        { 300.0f + lh + 1.0f,       one,   false },   // starts more than a line below the clip
        { 300.0f + lh - 1.0f,       one,   true  },   // within the slack: must still draw
        { 200.0f - 2.0f * lh - 1.0f, one,  false },   // ends more than a line above
        { 200.0f - 2.0f * lh + 1.0f, one,  true  },
        { 200.0f - 3.0f * lh,       multi, true  },   // starts above, later lines reach in
        { 200.0f - 6.0f * lh,       multi, false },   // every line above
        { 250.0f,                   one,   true  },
    };
    for (const Probe& p : probes) {
        FrameBegin(ctx);
        PushClip(0.0f, 200.0f, 1280.0f, 300.0f, true);
        DrawText(ctx, 10.0f, p.y, 0xFFFFFFFFu, p.text);
        const uint32_t n = ctx->primCount;
        PopClip();
        EndFrame();
        if ((n > 0) != p.visible) {
            std::fprintf(stderr, "  clip culling: y=%.1f emitted %u prims, expected %s\n", p.y, n, p.visible ? "some" : "none");
            ++failures;
        }
    }
}

// Deliberate overhangs and fractional metrics: the pen can pass the clip and a
// later bitmap can still reach back into it. Neither advances nor line widths
// are bounds. Use the real emitter with a small deterministic glyph table.
void TestHorizontalGlyphClip(prim32::Context* ctx) {
    using namespace prim32;
    Glyph glyphs[] = { {},
        { -1.75f, -6, 7, 8, 10, 11, 6.5f, 1 },   // A
        {  2.25f, -6, 4, 8, 20, 21, 5,    2 },   // B
        {-10.75f, -7, 8, 9, 30, 31, 4,    3 },   // é
        {  0,      0, 0, 0,  0,  0, 3,    0 }    // space
    };
    FontAtlas fa = {};
    fa.glyphs = glyphs; fa.glyphCount = fa.glyphCap = 5;
    fa.ascent = 8; fa.lineHeight = 12;
    fa.asciiMap['A' - 32] = 1; fa.asciiMap['B' - 32] = 2; fa.asciiMap[0] = 4;
    uint32_t keys[2] = { UINT32_MAX, UINT32_MAX }, vals[2] = {};
    fa.cpKeys = keys; fa.cpVals = vals; fa.cpCap = 2;
    CHECK(Prim32CacheInsert(&fa, 0xE9u, 3));
    const char* utf = "A  BB\xC3\xA9\nBB A";
    const char* ascii = "A  BBA\nBB A";
    // At x=-3.65 the UTF-8 quads span [-6,1], [11,15], [16,20], [8,16];
    // after the newline: [-2,2], [3,7], [7,14]. Exact edge touches have no area.
    struct Probe { const char* text; ClipRect clip; uint32_t cap; int visible; };
    const Probe probes[] = {
        { utf,   {7, 0, 11, 100},        32, 2 },
        { utf,   {7, 0, 11, 100},         2, 2 }, // both visible glyphs fit a tight buffer
        { utf,   {7, 0, 11, 100},         1, 2 }, // drop only the second, still measure the suffix
        { ascii, {7, 0, 11, 100},         1, 1 },
        { ascii, {1.25f, 0, 1.75f, 100}, 32, 1 }, // a partial glyph keeps its original quad and UV
        { ascii, {8, 0, 8, 100},          1, 0 },
        { utf,   {7, 9, 11, 9},           1, 0 },
    };
    const uint32_t savedCap = g_mem.primCap;
    for (const Probe& p : probes) {
        g_mem.primCap = p.cap;
        FrameBegin(ctx);
        PushClip(p.clip.x0, p.clip.y0, p.clip.x1, p.clip.y1);
        const Col col = 0xFF876543u;
        Expected exp[8]; Vec2 size;
        const int visible = BuildOracle(&fa, -3.65f, 8.25f, col, ctx->curClip, p.clip,
                                        p.text, nullptr, exp, 8, &size);
        CHECK(visible == p.visible);
        const Vec2 got = Prim32DrawTextMeasured(ctx, &fa, -3.65f, 8.25f, col, p.text, nullptr);
        PopClip();
        const uint32_t n = EndFrame()->totalPrims;
        const uint32_t kept = (uint32_t)visible < p.cap ? (uint32_t)visible : p.cap;
        CHECK(n == kept && GetStats().overflow == ((uint32_t)visible > p.cap));
        CHECK(SameBits(got.x, size.x) && SameBits(got.y, size.y));
        for (uint32_t i = 0; i < kept && i < n; ++i) CHECK(Matches(g_mem.prims[i], exp[i]));
    }
    g_mem.primCap = savedCap;
}

// Culling must use the clip referenced by the submitted primitive, not an
// unsuccessful push or an active frame's screen clip while recording a cache.
void TestGlyphClipSource(prim32::Context* ctx) {
    using namespace prim32;
    const uint32_t savedCap = g_mem.clipCap;
    g_mem.clipCap = 2;
    FrameBegin(ctx);
    PushClip(10, 0, 100, 100);
    PushClip(200, 0, 250, 100, false);                // table full: GPU still uses [10,100)
    PushClip(220, 0, 240, 100, false);
    DrawText(ctx, 30, 10, 0xFFFFFFFFu, "A");
    DrawText(ctx, 225, 10, 0xFFFFFFFFu, "B");
    PopClip(); PopClip(); PopClip();
    const uint32_t n = EndFrame()->totalPrims;
    CHECK(n == 1);
    if (n == 1) CHECK(g_mem.prims[0].x0 >= 10 && g_mem.prims[0].x1 <= 100);
    g_mem.clipCap = savedCap;

    FrameBegin(ctx);
    for (int i = 0; i < 31; ++i) PushClip(0, 0, 5, 100, false);
    PushClip(20, 0, 100, 100, false);                // allocated, but not in the depth-limited shadow stack
    DrawText(ctx, 40, 10, 0xFFFFFFFFu, "A");
    CHECK(EndFrame()->totalPrims == 1);

    CachedLayer* layer = CreateCachedLayer(4, "local glyph clip");
    CHECK(layer != nullptr);
    if (!layer) return;
    FrameBegin(ctx);
    PushClip(40, 0, 50, 100);
    BeginCache(layer);
    DrawText(ctx, 2050, 10, 0xFF112233u, "A");        // outside both display and saved frame clip
    PushClip(2000, 0, 2100, 100);
    DrawText(ctx, 2010, 10, 0xFF445566u, "B");
    DrawText(ctx, 2120, 10, 0xFFFFFFFFu, "C");        // outside the actual local clip
    PopClip();
    EndCache();
    DrawText(ctx, 20, 10, 0xFFFFFFFFu, "A");          // the frame clip must be restored
    PopClip();
    DrawCached(layer, { -2000, 0 });
    const DrawData* dd = EndFrame();
    CHECK(dd->totalPrims == 0 && layer->primCount == 2 && dd->rangeCount == 1);
    if (layer->primCount == 2)
        CHECK(layer->prims[0].color == 0xFF112233u && layer->prims[1].color == 0xFF445566u);
    if (dd->rangeCount == 1)
        CHECK(dd->ranges[0].cache == layer && dd->ranges[0].count == 2 && dd->ranges[0].ox == -2000);
    DestroyCachedLayer(layer);
}

// A border split into edge strips has to cover every pixel the single quad
// shaded visibly. The strip rectangles below restate the vertex shader's rule
// (prim32_dx12.cpp, T_RSTROKE parts); the alpha is the pixel shader's.
void TestStrokeStripsCoverStroke(prim32::Context* ctx) {
    using namespace prim32;
    struct R { float x0, y0, x1, y1, radius, thick; };
    const R rects[] = { { 10, 10, 400, 300, 7, 1 }, { 3.5f, 2.25f, 97.75f, 81.5f, 0, 1 }, { 0, 0, 64, 64, 30, 2.5f },
                        { 5, 5, 205, 45, 12, 4 }, { 20, 20, 60, 400, 3, 1.5f }, { 1, 1, 500, 500, 250, 6 } };
    for (const R& rc : rects) {
        FrameBegin(ctx);
        DrawRectStroke(ctx, rc.x0, rc.y0, rc.x1, rc.y1, 0xFFFFFFFFu, rc.radius, rc.thick);
        const uint32_t n = ctx->primCount;
        uint32_t parts = 0;
        for (uint32_t i = 0; i < n; i++) parts |= 1u << ((g_mem.prims[i].meta >> 24) & 7u);
        EndFrame();
        if (n == 1) { CHECK(parts == 1u); continue; }           // not split: the whole quad
        CHECK(n == 4 && parts == 0x1Eu);
        const float hw = (rc.x1 - rc.x0) * 0.5f, hh = (rc.y1 - rc.y0) * 0.5f;
        const float r = rc.radius < (hw < hh ? hw : hh) ? rc.radius : (hw < hh ? hw : hh);
        const float inset = (r > rc.thick ? r : rc.thick) + 1.0f;
        const float cx = (rc.x0 + rc.x1) * 0.5f, cy = (rc.y0 + rc.y1) * 0.5f;
        int missed = 0;
        for (float py = floorf(rc.y0) + 0.5f; py < rc.y1; py += 1.0f)
            for (float px = floorf(rc.x0) + 0.5f; px < rc.x1; px += 1.0f) {
                if (px < rc.x0 || py < rc.y0) continue;         // outside the quad either way
                const float qx = fabsf(px - cx) - hw + r, qy = fabsf(py - cy) - hh + r;
                const float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
                float d = sqrtf(ox * ox + oy * oy) + ((qx > qy ? qx : qy) < 0 ? (qx > qy ? qx : qy) : 0) - r;
                d = fabsf(d + rc.thick * 0.5f) - rc.thick * 0.5f;
                if (0.5f - d < 0.0035f) continue;               // the shader discards this pixel
                const bool top = py <= rc.y0 + inset, bottom = py >= rc.y1 - inset;
                const bool left = px <= rc.x0 + rc.thick + 1.0f, right = px >= rc.x1 - rc.thick - 1.0f;
                if (!(top || bottom || left || right)) missed++;
            }
        if (missed) {
            std::fprintf(stderr, "  stroke %.0fx%.0f r=%.1f t=%.1f: %d visible pixels outside the strips\n",
                         rc.x1 - rc.x0, rc.y1 - rc.y0, rc.radius, rc.thick, missed);
            ++failures;
        }
    }
}

// Identical images share one texture through a reference count. What can go
// wrong is the lifecycle: a texture destroyed while a handle still uses it, or
// one that outlives its last handle.
int g_texCreated = 0, g_texDestroyed = 0;
uint32_t FakeCreateTexture(const void*, int, int, int, const char*) { return 100u + (uint32_t)g_texCreated++; }
void FakeDestroyTexture(uint32_t) { g_texDestroyed++; }
void FakeUpdateTexture(uint32_t, int, int, int, int, const uint8_t*, int) {}
void FakeReleaseCache(uint32_t) {}

void TestImageSharing() {
    using namespace prim32;
    static const Prim32BackendHooks hooks = { FakeCreateTexture, FakeDestroyTexture, FakeUpdateTexture, FakeReleaseCache };
    Prim32SetBackendHooks(&hooks);
    uint32_t a[64], b[64];
    for (uint32_t i = 0; i < 64; i++) { a[i] = 0xFF000000u | (i * 2654435761u); b[i] = a[i]; }
    b[63] ^= 1u;                                            // one bit apart: a different image
    g_texCreated = g_texDestroyed = 0;
    const ImageHandle h1 = LoadImageFromRgba(a, 8, 8), h2 = LoadImageFromRgba(a, 8, 8);
    const ImageHandle h3 = LoadImageFromRgba(b, 8, 8), h4 = LoadImageFromRgba(a, 16, 4);   // same bytes, other shape
    CHECK(IsValid(h1) && IsValid(h2) && IsValid(h3) && IsValid(h4));
    CHECK(h1 != h2);                                        // handles stay distinct
    CHECK(g_texCreated == 3);                               // a, b, and a reshaped
    CHECK(GetResourceStats().images == 4 && GetResourceStats().textureBytes == 3u * 8u * 8u * 4u);
    DestroyImage(h1);
    CHECK(g_texDestroyed == 0 && !IsValid(h1) && IsValid(h2));     // h2 still holds the texture
    const ImageHandle h5 = LoadImageFromRgba(a, 8, 8);
    CHECK(g_texCreated == 3);                               // rejoined the live texture
    DestroyImage(h2); DestroyImage(h1);                     // a stale handle must not release anything
    CHECK(g_texDestroyed == 0);
    DestroyImage(h5);
    CHECK(g_texDestroyed == 1);                             // last handle gone
    const ImageHandle h6 = LoadImageFromRgba(a, 8, 8);
    CHECK(g_texCreated == 4);                               // nothing left to share with
    DestroyImage(h3); DestroyImage(h4); DestroyImage(h6);
    CHECK(g_texDestroyed == 4 && GetResourceStats().images == 0 && GetResourceStats().textureBytes == 0);
    Prim32SetBackendHooks(nullptr);
}

// A frame that outgrows its buffer continues in a second one addressed by the
// same prim indices. Nothing may be lost or written twice across the switch,
// text must never be cut off at the end of a buffer, and a cached layer (which
// has its own fixed block) must never be redirected into frame memory.
prim32::Prim g_growBuf[64];
int g_growCalls = 0;
bool g_growAllowed = true;
bool FakeGrowFrame(uint32_t used, uint32_t more, prim32::Prim** prims, uint32_t* primCap) {
    g_growCalls++;
    if (!g_growAllowed || used + more > 64) return false;
    *prims = g_growBuf; *primCap = 64;
    return true;
}

void TestFrameGrowth(prim32::Context* ctx) {
    using namespace prim32;
    static const Prim32BackendHooks hooks = { FakeCreateTexture, FakeDestroyTexture, FakeUpdateTexture,
                                              FakeReleaseCache, FakeGrowFrame };
    Prim32SetBackendHooks(&hooks);
    static Prim first[8];
    const FrameMem saved = g_mem;
    g_mem.prims = first; g_mem.primCap = 8;
    auto reset = [] {
        std::memset(first, 0xEE, sizeof(first)); std::memset(g_growBuf, 0xEE, sizeof(g_growBuf));
        g_growCalls = 0;
    };
    auto untouched = [](const Prim& p) { uint32_t w; std::memcpy(&w, &p.color, 4); return w == 0xEEEEEEEEu; };

    reset(); g_growAllowed = true;
    FrameBegin(ctx);
    for (int i = 0; i < 6; i++) DrawRect(ctx, (float)i, 0, (float)i + 1, 1, 0xFF000000u | (uint32_t)i);
    CHECK(AddPrims(ctx, UINT32_MAX) == nullptr && ctx->overflow && ctx->primCount == 6);
    ctx->overflow = false;
    CHECK(ReservePrims(ctx, 5) && g_growCalls == 1);      // 6 + 5 > 8
    Prim* run = AddPrims(ctx, 5);
    CHECK(run == g_growBuf + 6 && !ctx->overflow);
    if (run) for (int i = 0; i < 5; i++) { run[i] = {}; run[i].color = 0xFF000000u | (uint32_t)(6 + i); }
    for (int i = 11; i < 20; i++) DrawRect(ctx, (float)i, 0, (float)i + 1, 1, 0xFF000000u | (uint32_t)i);
    DrawData* dd = EndFrame();
    CHECK(dd->totalPrims == 20 && g_growCalls == 1 && !GetStats().overflow);
    for (uint32_t i = 0; i < 20; i++) {
        const Prim& p = i < 6 ? first[i] : g_growBuf[i];
        CHECK(p.color == (0xFF000000u | i));
    }
    CHECK(untouched(first[6]) && untouched(first[7]));          // nothing landed in the old tail
    for (int i = 0; i < 6; i++) CHECK(untouched(g_growBuf[i])); // nor twice in the new head

    reset();                                         // text makes its own room: 20 glyphs into a buffer of 8
    FrameBegin(ctx);
    DrawText(ctx, 10.0f, 10.0f, 0xFF112233u, "abcdefghijklmnopqrst");
    dd = EndFrame();
    CHECK(dd->totalPrims == 20 && g_growCalls == 1 && !GetStats().overflow);
    for (int i = 0; i < 20; i++) CHECK(g_growBuf[i].color == 0xFF112233u);
    for (int i = 0; i < 8; i++) CHECK(untouched(first[i]));

    reset();
    const uint32_t white = 0xFFFFFFFFu;
    ImageHandle image = LoadImageFromRgba(&white, 1, 1);
    CHECK(IsValid(image));
    FrameBegin(ctx);
    DrawList draw = {ctx};
    for (int i = 0; i < 8; ++i) draw.Image(image, Vec2{float(i), 10});
    draw.Image(image, prim32::Rect{8, 10, 4, 5}, 0xFF112233u);
    dd = EndFrame();
    CHECK(dd->totalPrims == 9 && !GetStats().overflow && g_growCalls == 1);
    CHECK(first[7].x0 == 7 && g_growBuf[8].x1 == 12 && g_growBuf[8].color == 0xFF112233u);
    DestroyImage(image);

    reset();                                         // the inline draws alone never grow: drop and flag
    FrameBegin(ctx);
    for (int i = 0; i < 12; i++) DrawRect(ctx, 0, 0, 1, 1, 0xFF000000u);
    dd = EndFrame();
    CHECK(dd->totalPrims == 8 && GetStats().overflow && g_growCalls == 0);

    // A byte reservation can fail even if the visible glyphs fit. Only a
    // dropped glyph signals overflow, and measurement still covers the suffix.
    const char* const tightRuns[] = { "A  B", "A  B\nC", "A \xD0\x91\nC" };
    for (const char* text : tightRuns) {
        reset(); g_growAllowed = false;
        FrameBegin(ctx);
        for (int i = 0; i < 6; ++i) DrawRect(ctx, 0, 0, 1, 1, 0xFFFFFFFFu);
        Vec2 want = MeasureText(text);
        Vec2 got = Prim32DrawTextMeasured(ctx, &ctx->font, 0, 0, 0xFF112233u, text, nullptr);
        dd = EndFrame();
        CHECK(dd->totalPrims == 8 && GetStats().overflow == (strchr(text, '\n') != nullptr));
        CHECK(SameBits(want.x, got.x) && SameBits(want.y, got.y));
        CHECK(first[5].color == 0xFFFFFFFFu && first[6].color == 0xFF112233u && first[7].color == first[6].color);
    }
    reset(); g_growAllowed = false;                  // backend at its ceiling: the reservation says so
    FrameBegin(ctx);
    CHECK(!ReservePrims(ctx, 40) && !ctx->overflow);
    dd = EndFrame();
    CHECK(dd->totalPrims == 0 && dd->reservedPrims == 40);     // and the next frame is sized for the request

    reset(); g_growAllowed = true;
    CachedLayer* layer = CreateCachedLayer(4, "growth test");
    CHECK(layer != nullptr);
    FrameBegin(ctx);
    if (layer) {
        BeginCache(layer);
        CHECK(!ReservePrims(ctx, 30));
        for (int i = 0; i < 6; i++) DrawRect(ctx, 0, 0, 1, 1, 0xFF000000u);
        EndCache();
        CHECK(g_growCalls == 0 && layer->primCount == 4);
        for (int i = 0; i < 12; i++) CHECK(untouched(g_growBuf[i]));
    }
    dd = EndFrame();
    CHECK(dd->reservedPrims == 0);                   // a layer's reservations do not size the frame buffer
    if (layer) DestroyCachedLayer(layer);

    g_mem = saved;
    Prim32SetBackendHooks(nullptr);
}

} // namespace

int main() {
    using namespace prim32;
    FontDesc fd = { L"Segoe UI", 17.0f, true };
    Context* ctx = CreateContext(&fd);
    if (!ctx) { std::fprintf(stderr, "CreateContext failed\n"); return 1; }

    // The emitter uses non-temporal 16-byte stores; the real frame memory is a
    // mapped upload heap, so alignment is a precondition, not a nicety.
    g_mem.primCap = 8192;
    g_mem.clipCap = 64;
    g_mem.prims = (Prim*)_aligned_malloc(sizeof(Prim) * g_mem.primCap, 64);
    g_mem.clips = (ClipRect*)_aligned_malloc(sizeof(ClipRect) * g_mem.clipCap, 64);
    if (!g_mem.prims || !g_mem.clips) { std::fprintf(stderr, "alloc failed\n"); return 1; }

    TestEmitMatchesOracle(ctx);
    TestWholePixelSnapping(ctx);
    TestWholePixelTranslation(ctx);
    TestLineAdvance(ctx);
    TestDeterminism(ctx);
    TestKerningApplied(ctx);
    TestFormatMatchesSnprintf();
    TestTextSizeMatchesMeasureText(ctx);
    TestClipCulling(ctx);
    TestHorizontalGlyphClip(ctx);
    TestGlyphClipSource(ctx);
    TestStrokeStripsCoverStroke(ctx);
    TestImageSharing();
    TestFrameGrowth(ctx);

    _aligned_free(g_mem.prims);
    _aligned_free(g_mem.clips);
    DestroyContext(ctx);

    if (failures == 0) std::printf("text emit tests passed\n");
    else               std::fprintf(stderr, "%d text emit check(s) failed\n", failures);
    return failures == 0 ? 0 : 1;
}
