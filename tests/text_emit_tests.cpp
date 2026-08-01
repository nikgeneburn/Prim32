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
int BuildOracle(prim32::FontAtlas* fa, float x, float y, prim32::Col col, uint32_t clip,
                const char* text, const char* end, Expected* out, int cap, prim32::Vec2* size) {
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
        if (gl->w > 0.0f && n < cap) {
            Expected& e = out[n++];
            e.x0 = OracleSnap(penX + gl->x0);
            e.y0 = OracleSnap(baseline + gl->y0);
            e.x1 = e.x0 + gl->w;
            e.y1 = e.y0 + gl->h;
            e.uv0 = gl->uv0; e.uv1 = gl->uv1;
            e.color = col;
            e.meta = PackMeta(PRIM_GLYPH, clip, gl->texSlot);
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

// ------------------------------------------------------------------ fixtures
struct Case { float x, y; const char* text; const char* end; const char* what; };

const char kLabelled[] = "Slider label##hiddenid";

const Case kCases[] = {
    { 10.0f,   20.0f,   "The quick brown fox jumps over the lazy dog", nullptr, "plain ascii" },
    { 10.25f,  20.75f,  "Fractional origin 1234567890",               nullptr, "fractional origin" },
    { -3.5f,   -1.5f,   "negative origin",                            nullptr, "negative origin" },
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
        const int wantN = BuildOracle(&ctx->font, c.x, c.y, COL32(226, 229, 235, 255), clip,
                                      c.text, c.end, exp, 4096, &wantSize);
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
            const bool ok = SameBits(p.x0, e.x0) && SameBits(p.y0, e.y0) &&
                            SameBits(p.x1, e.x1) && SameBits(p.y1, e.y1) &&
                            p.uv0 == e.uv0 && p.uv1 == e.uv1 &&
                            p.color == e.color && p.meta == e.meta;
            if (!ok) {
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

    _aligned_free(g_mem.prims);
    _aligned_free(g_mem.clips);
    DestroyContext(ctx);

    if (failures == 0) std::printf("text emit tests passed\n");
    else               std::fprintf(stderr, "%d text emit check(s) failed\n", failures);
    return failures == 0 ? 0 : 1;
}
