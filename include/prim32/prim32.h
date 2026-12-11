// ============================================================================
// Prim32 — extreme-throughput immediate-mode GUI for Direct3D 12
// ----------------------------------------------------------------------------
// Design for maximum primitives/frame at minimum cost:
//
//   * Every drawable (rect, rounded rect, circle, line, glyph, image, shadow)
//     is ONE 32-byte GPU primitive. No CPU tessellation, no vertex/index
//     buffers. A rounded rect that costs Dear ImGui ~40 vertices (~1.3 KB)
//     costs Prim32 32 bytes.
//   * Widgets write primitives DIRECTLY into persistently-mapped GPU upload
//     memory (write-combined). Zero intermediate draw lists, zero copies.
//   * The GPU expands primitives in the vertex shader (vertex pulling from a
//     StructuredBuffer via SV_VertexID). One PSO, one root signature, ~one
//     DrawInstanced for the whole UI (one per overlapping window range).
//   * Rounded corners / circles / lines / borders / shadows are analytic
//     signed-distance fields evaluated in the pixel shader: perfect AA,
//     no MSAA, no geometry cost.
//   * Clipping happens in the vertex shader by clamping quads against a clip
//     table — zero scissor changes, the draw never breaks.
//
// Threading: one context = one thread (like Dear ImGui).
// ============================================================================
#pragma once
#include <stdint.h>
#include <stddef.h>

// windows.h #defines DrawText — we want the name. Include windows.h BEFORE
// this header (or use ::DrawTextW explicitly for the Win32 one).
#ifdef DrawText
#undef DrawText
#endif

#ifndef PRIM32_API
#define PRIM32_API
#endif

namespace prim32 {

// ---------------------------------------------------------------- basic types
struct Vec2 { float x, y; };
static inline Vec2 V2(float x, float y) { return Vec2{ x, y }; }

// Color: 0xAABBGGRR in memory => byte order R,G,B,A (same as IM_COL32).
typedef uint32_t Col;
static inline Col COL32(uint32_t r, uint32_t g, uint32_t b, uint32_t a = 255) {
    return (a << 24) | (b << 16) | (g << 8) | r;
}
static inline Col ColA(Col c, uint32_t a) { return (c & 0x00FFFFFFu) | (a << 24); }

// ------------------------------------------------------------- GPU primitive
// The unit of everything. 32 bytes, written once, read by the vertex shader.
enum PrimType : uint32_t {
    PRIM_RECT          = 0,  // solid rect                (no params)
    PRIM_GLYPH         = 1,  // font-atlas alpha * color  (uv0/uv1 = atlas uvs)
    PRIM_RECT_ROUNDED  = 2,  // SDF fill                  (pa=radius, color2=gradient bottom)
    PRIM_RECT_STROKE   = 3,  // SDF border                (pa=radius, pb=thickness)
    PRIM_CIRCLE        = 4,  // SDF fill, r=min half-ext  (color2=gradient bottom)
    PRIM_CIRCLE_STROKE = 5,  // SDF ring                  (pb=thickness)
    PRIM_LINE          = 6,  // capsule x0y0->x1y1        (pb=thickness)
    PRIM_IMAGE         = 7,  // rgba texture * color      (uv0/uv1 = uvs, tex=slot)
    PRIM_SHADOW        = 8,  // rounded-box gaussian falloff (pa=radius, pb=softness)
    PRIM_IMAGE_PREMUL  = 9,  // premultiplied RGBA texture (rasterized layer)
};

// meta word: [0:4]=type  [4:16]=clip index (4096)  [16:24]=texture slot
//            [24:27]=quad part (PRIM_RECT_STROKE only, see DrawRectStroke)  [27:32]=reserved
struct Prim {
    float    x0, y0, x1, y1;   // dest rect in pixels (line: the two endpoints)
    uint32_t uv0, uv1;         // textured: unorm16x2 uv min/max
                               // SDF:      uv0 = f16 pa | f16 pb, uv1 = color2
    Col      color;
    uint32_t meta;
};
static_assert(sizeof(Prim) == 32, "Prim must be exactly 32 bytes");

struct ClipRect { float x0, y0, x1, y1; };
struct Rect { float x, y, w, h; };      // position + size

// ------------------------------------------------------- resource handles
// Generational: cheap to copy/compare, safe to hold across Destroy calls
// ({index,gen} mismatch simply resolves to invalid).  {0,0} = invalid.
struct ImageHandle { uint32_t index, gen; };
struct FontHandle  { uint32_t index, gen; };
constexpr ImageHandle InvalidImageHandle = { 0, 0 };
constexpr FontHandle  InvalidFontHandle  = { 0, 0 };
inline bool operator==(ImageHandle a, ImageHandle b) { return a.index == b.index && a.gen == b.gen; }
inline bool operator!=(ImageHandle a, ImageHandle b) { return !(a == b); }
inline bool operator==(FontHandle a, FontHandle b)   { return a.index == b.index && a.gen == b.gen; }
inline bool operator!=(FontHandle a, FontHandle b)   { return !(a == b); }

// ----------------------------------------------------------- text options
enum TextAlign  : uint8_t { ALIGN_LEFT, ALIGN_CENTER, ALIGN_RIGHT };
enum TextVAlign : uint8_t { VALIGN_TOP, VALIGN_MIDDLE, VALIGN_BOTTOM };
struct TextOptions {
    Col        color       = 0;            // 0 = style text color
    TextAlign  align       = ALIGN_LEFT;
    TextVAlign valign      = VALIGN_TOP;
    float      wrapWidth   = 0;            // 0 = no wrap (\n still honored)
    bool       clip        = false;        // clip to the bounds rect
    float      lineSpacing = 1.0f;         // multiplier on font line height
    // TODO: bool ellipsis — planned, see README
};

static inline uint32_t PackMeta(uint32_t type, uint32_t clip, uint32_t tex) {
    return type | (clip << 4) | (tex << 16);
}
static inline uint32_t PackMetaPart(uint32_t type, uint32_t clip, uint32_t tex, uint32_t part) {
    return type | (clip << 4) | (tex << 16) | (part << 24);
}
// fast f32->f16 (values are small positive pixel counts; no inf/nan handling needed)
static inline uint32_t F16(float f) {
    union { float f; uint32_t u; } v; v.f = f * 1.0f;
    uint32_t u = v.u, s = (u >> 16) & 0x8000u;
    int32_t  e = (int32_t)((u >> 23) & 0xFF) - 127 + 15;
    if (e <= 0) return s;
    if (e >= 31) return s | 0x7BFFu;
    return s | (uint32_t)(e << 10) | ((u >> 13) & 0x3FFu);
}
static inline uint32_t PackF16x2(float a, float b) { return F16(a) | (F16(b) << 16); }
static inline uint32_t PackUV(float u, float v) {   // unorm16x2
    return (uint32_t)(u * 65535.0f + 0.5f) | ((uint32_t)(v * 65535.0f + 0.5f) << 16);
}

// ------------------------------------------------------------------ font data
// Layout is load-bearing. The text emitter builds the 32-byte primitive with two
// SSE loads and two non-temporal stores, so the draw rect must sit at offset 0
// as origin + SIZE (the origin snaps to the pixel grid, the size is then added
// untouched — storing the far corner instead would cost a subtract per glyph),
// and the uv pair must be the 8 bytes directly after it.
struct Glyph {
    float    x0, y0, w, h;   // draw rect relative to pen (x, baseline): origin + size
    uint32_t uv0, uv1;       // pre-packed atlas uvs (unorm16x2)
    float    advance;
    uint32_t texSlot;        // atlas page this glyph lives on
};
static_assert(sizeof(Glyph) == 32, "Glyph layout feeds the SIMD text emitter");

// Dynamic Unicode glyph cache. All text APIs take UTF-8; glyphs of ANY script
// (Latin, Cyrillic, CJK, icon fonts in the Private Use Area, ...) rasterize on
// first use, pack into atlas pages, and upload incrementally — no atlas
// rebuilds, no pre-baking 20k CJK glyphs. Rasterizers: GDI by default
// (zero dependencies, full BMP coverage), FreeType when the library is built
// with PRIM32_HAS_FREETYPE (all planes).
struct FontAtlas {
    // glyph pool ([0] = notdef box) + lookup
    Glyph*    glyphs;
    uint32_t  glyphCount, glyphCap;
    uint32_t  asciiMap[95];          // cp 32..126 -> pool index (0 = not cached)
    uint32_t* cpKeys;                // open-addressed cp -> pool index (+1)
    uint32_t* cpVals;
    uint32_t  cpCap, cpCount;
    // current atlas page (CPU copy kept for incremental region uploads)
    uint8_t*  pagePixels;
    int       pageW, pageH;
    int       penX, penY, shelfH;
    uint32_t  pageSlot;              // texture slot of the page being filled
    int       pageCount;
    uint32_t  pageSlots[8];          // every page's slot (destroy/inspection)
    // metrics, whole pixels: glyph bitmaps are stored 1:1 with screen pixels,
    // so fractional metrics would push the pen off the grid (see the text emitter).
    float ascent, descent, lineHeight, size;
    // kerning (BMP pairs, sorted), in whole pixels
    uint32_t kernCount;
    uint32_t* kernKeys;              // (a<<16)|b
    float*    kernVals;
    int8_t*   kernAscii;             // dense 95x95 table for cp 32..126; null = no ASCII pairs
    // rasterizer binding (GDI: dc/font/memHandle — FreeType: library/face/data)
    void* rasterA; void* rasterB; void* rasterC;
    int   rasterKind;                // 0 = GDI, 1 = FreeType
    int   rasterScale;               // always 1 (glyphs rasterize at their final size)
};

// Encode one codepoint as UTF-8 (for icon fonts: EncodeUtf8(0xE700, buf)).
// Returns byte count; out must hold 5 bytes (NUL-terminated).
static inline int EncodeUtf8(uint32_t cp, char out[5]) {
    int n = 0;
    if (cp < 0x80)        { out[n++] = (char)cp; }
    else if (cp < 0x800)  { out[n++] = (char)(0xC0 | (cp >> 6));  out[n++] = (char)(0x80 | (cp & 63)); }
    else if (cp < 0x10000){ out[n++] = (char)(0xE0 | (cp >> 12)); out[n++] = (char)(0x80 | ((cp >> 6) & 63)); out[n++] = (char)(0x80 | (cp & 63)); }
    else                  { out[n++] = (char)(0xF0 | (cp >> 18)); out[n++] = (char)(0x80 | ((cp >> 12) & 63)); out[n++] = (char)(0x80 | ((cp >> 6) & 63)); out[n++] = (char)(0x80 | (cp & 63)); }
    out[n] = 0;
    return n;
}

// ------------------------------------------------------------------------ IO
struct IO {
    Vec2  displaySize;
    Vec2  mousePos;
    bool  mouseDown[3];
    float mouseWheel;
    float deltaTime;
};

// Poll mouse buttons/position via GetAsyncKeyState / GetCursorPos.
// hwnd may be null (screen coords); otherwise pointer is converted to client space.
// Mouse wheel is event-based on Win32: accumulate WM_MOUSEWHEEL into io.mouseWheel yourself.
PRIM32_API IO PollWin32Input(void* hwnd, Vec2 displaySize, float deltaTime);

// --------------------------------------------------------------------- style
enum ColorId : int {
    ZC_WindowBg, ZC_TitleBar, ZC_TitleBarActive, ZC_Border,
    ZC_FrameBg, ZC_FrameBgHovered, ZC_FrameBgActive,
    ZC_Button, ZC_ButtonHovered, ZC_ButtonActive,
    ZC_SliderGrab, ZC_SliderGrabActive, ZC_CheckMark,
    ZC_Text, ZC_TextDim, ZC_ProgressFill, ZC_COUNT
};
struct Style {
    Col   colors[ZC_COUNT];
    float windowRounding, frameRounding;
    Vec2  windowPadding, framePadding, itemSpacing;
    float titleBarHeight, frameHeight, borderSize;
    PRIM32_API void Dark();   // default dark theme
};

// ------------------------------------------------------------------- windows
enum WindowFlags : uint32_t {
    WF_None        = 0,
    WF_NoTitleBar  = 1 << 0,
    WF_NoMove      = 1 << 1,
    WF_NoBackground= 1 << 2,
    WF_AutoSize    = 1 << 3,
    WF_Topmost     = 1 << 4,    // always drawn last (overlays)
    WF_NoBringToFront = 1 << 5,
    WF_NoShadow    = 1 << 6,    // skip soft drop shadow (big windows: large fill cost)
};

struct Window {
    uint32_t id;
    char     name[24];          // visible label (for GPU zones / debugging)
    Vec2     pos, size;
    Vec2     cursor, lineStart;  // layout
    float    lineH, prevLineH;
    Vec2     contentMax;         // for autosize
    Vec2     autoSizeStore;
    uint32_t flags;
    uint32_t primStart, primEnd; // contiguous range in this frame's prim stream
    uint32_t clipIdx;
    int      z;                  // draw order, higher = on top
    uint32_t lastFrame;
    bool     inUse;
    // Set while the window is built; EndFrame uses them to decide whether an
    // opaque window above can hide this one completely.
    bool     shadowDrawn;        // footprint extends past the rect by the soft shadow
    bool     escapesRect;        // a title or a non-intersecting clip can draw outside the rect
    float    opaqueInset;        // > 0: the background is opaque inside the rect shrunk by this
};

// ------------------------------------------------------------------- layers
// Draw order: BACKGROUND items -> windows (z-sorted) -> FOREGROUND items.
enum LayerId : uint8_t { LAYER_BACKGROUND = 0, LAYER_FOREGROUND = 1 };

enum CacheFlags : uint32_t {
    CACHE_NONE      = 0,
    CACHE_RASTERIZE = 1u << 0,  // composite one textured quad, snapped to whole pixels
};

// Record in layer-local coordinates with BeginCache/EndCache. By default the
// GPU retains the prims; CACHE_RASTERIZE flattens them once per version. CPU
// staging is reserved for the lifetime of the layer, committed by BeginCache,
// trimmed by EndCache and decommitted once the backend has copied the version.
struct CachedLayer {
    Prim*     prims;          // writable during recording; not a persistent CPU copy
    uint32_t  primCount, primCap;
    ClipRect  clips[16];      // layer-local clip rects captured at bake
    uint32_t  clipCount;
    uint32_t  id;             // backend slot
    uint32_t  version;        // bumped by EndCache -> backend re-uploads
    const char* name;         // for GPU zones
    bool      recording;
    uint32_t  flags;          // CacheFlags; re-record after changing
    ClipRect  bounds;         // clipped, layer-local AABB for rasterization
};

// ------------------------------------------------------------------ draw data
struct DrawRange {
    uint32_t start, count;
    const char* label;
    const CachedLayer* cache;   // null = dynamic (this frame's ring)
    float ox, oy;               // offset applied in the vertex shader
    uint32_t clipBase;          // added to prim clip indices (cache rebase)
};
struct DrawData {
    DrawRange ranges[160];
    uint32_t  rangeCount;
    uint32_t  totalPrims;
    uint32_t  reservedPrims;   // most room the frame asked for (>= totalPrims): sizes the next frame's buffer
    uint32_t  clipCount;
    Vec2      displaySize;
};

struct Stats {
    uint32_t prims, clips, ranges;
    float    buildMs;         // CPU time NewFrame..Render this frame
    bool     overflow;        // prim buffer ran out (increase backend capacity)
};

// ------------------------------------------------------------------ DrawList
// The immediate drawing interface:  auto* draw = prim32::GetDrawList();
// Primitive methods are zero-cost inline forwards to the 32-byte emitters.
// Image/Text resolve generational handles (array index + gen check, ~2 ns)
// and NEVER load, decode, or create GPU resources — that is the resource
// layer's job (LoadImageFromFile / LoadFontFromMemory / ...).
struct Context;
struct DrawList {
    Context* ctx;

    // ---- primitives (inline, defined after the emitters below)
    void FilledRect(const prim32::Rect& r, Col col, float rounding = 0.0f);
    void Rect(const prim32::Rect& r, Col col, float thickness = 1.0f, float rounding = 0.0f);
    void Line(Vec2 a, Vec2 b, Col col, float thickness = 1.0f);
    void Circle(Vec2 center, float radius, Col col, float thickness = 1.0f);
    void FilledCircle(Vec2 center, float radius, Col col);
    void Shadow(const prim32::Rect& r, Col col, float rounding, float softness);
    // NOTE: Triangle is intentionally absent — arbitrary triangles do not fit
    // the 32-byte quad-primitive model (see README).

    // ---- images (resolve handle -> texture slot -> one PRIM_IMAGE)
    PRIM32_API void Image(ImageHandle img, const prim32::Rect& r);
    PRIM32_API void Image(ImageHandle img, const prim32::Rect& r, Col tint);
    PRIM32_API void Image(ImageHandle img, const prim32::Rect& r, Vec2 uv0, Vec2 uv1, Col tint = 0xFFFFFFFFu);
    PRIM32_API void Image(ImageHandle img, Vec2 pos);                 // natural size
    PRIM32_API void Image(ImageHandle img, Vec2 pos, Vec2 size, Col tint = 0xFFFFFFFFu);

    // ---- text. Without a font: font stack top > default font > built-in.
    // Without a color: the style's text color.
    PRIM32_API void Text(const char* text, Vec2 pos);
    PRIM32_API void Text(const char* text, Vec2 pos, Col color);
    PRIM32_API void Text(FontHandle font, const char* text, Vec2 pos);
    PRIM32_API void Text(FontHandle font, const char* text, Vec2 pos, Col color);
    PRIM32_API void Text(const char* text, const prim32::Rect& bounds, const TextOptions& opt);
    PRIM32_API void Text(FontHandle font, const char* text, const prim32::Rect& bounds, const TextOptions& opt);

    // ---- measurement (matches rendering: same font resolution)
    PRIM32_API Vec2 MeasureText(const char* text);
    PRIM32_API Vec2 MeasureText(FontHandle font, const char* text);

    // ---- clipping (forwards to the clip stack; VS-clipped, no draw breaks)
    void PushClipRect(const prim32::Rect& r, bool intersect = true);
    void PopClipRect();
};

// -------------------------------------------------------------------- context
// Fully public: hot-path emitters are inlined below and need the fields.
struct Context {
    // ---- frame memory (points into the backend's mapped GPU upload buffer)
    Prim*     prims;      uint32_t primCount, primCap;
    uint32_t  primPeak;   // highest primCount + reservation this frame
    ClipRect* clips;      uint32_t clipCount, clipCap;
    uint32_t  curClip;
    bool      overflow;

    IO        io;
    Style     style;
    FontAtlas font;

    // ---- interaction
    uint32_t hotId, activeId, activeWindow, hoveredWindow;
    Vec2     activeGrabOff;       // drag anchor
    bool     mouseClicked[3], mouseReleased[3];
    Vec2     mouseClickPos;

    // ---- windows
    Window   windows[64];
    uint32_t windowCount;
    Window*  curWindow;
    int      zNext;
    uint32_t frameNum;

    // ---- fonts (resource system)
    FontHandle defaultFont;
    FontHandle fontStack[16];
    int        fontStackTop;      // -1 = empty

    // ---- layers / cache recording
    LayerId      curLayer;
    CachedLayer* recLayer;
    Prim*        savePrims;  uint32_t savePrimCount, savePrimCap, savePrimPeak;
    ClipRect*    saveClips;  uint32_t saveClipCount, saveClipCap, saveCurClip;
    int          saveClipStackTop;

    // ---- id stack
    uint32_t idStack[32]; int idStackTop;

    // ---- clip stack
    uint32_t clipStack[32]; int clipStackTop;

    // ---- last item
    struct { float x0, y0, x1, y1; uint32_t id; bool hovered, active, clicked; } lastItem;
    bool lastItemFromBehavior;   // set by ButtonBehavior, consumed by ItemAdd

    // ---- misc
    char      textScratch[4096];
    DrawList  drawList;           // returned by GetDrawList()
    DrawData  drawData;
    Stats     stats;
    int64_t   frameT0;
    bool      insideFrame;
};

// ============================================================ lifecycle / frame
struct FontDesc { const wchar_t* face; float sizePx; bool kerning; };

PRIM32_API Context* CreateContext(const FontDesc* font = nullptr); // bakes atlas (GDI)
PRIM32_API void     DestroyContext(Context* ctx);
PRIM32_API Context* GetContext();
PRIM32_API void     SetContext(Context* ctx);

// Backend hands the context raw mapped GPU memory for this frame:
struct FrameMem { Prim* prims; uint32_t primCap; ClipRect* clips; uint32_t clipCap; };
PRIM32_API void      NewFrame(const FrameMem& mem, const IO& io);
PRIM32_API DrawData* EndFrame();   // sorts window ranges by z; returns draw data
PRIM32_API Stats     GetStats();

// ============================================================== immediate draw
// The hot path. These compile to ~a dozen instructions each: pack fields and
// do one 32-byte store into write-combined GPU memory. NEVER read *p back.
// Pointers already returned stay valid for the frame; c->prims itself moves
// when the frame outgrows its buffer, so index from it only at emit time.
//
// AddPrims never grows the buffer itself: a call in it, even on the path that
// is never taken, cost every emitter it is inlined into 35-45% (text 0.23 ->
// 0.32 ms per 95K glyphs). Room is made at the places that can afford a call
// instead: window and widget layout request headroom, and text reserves for
// its own glyphs. Reserve before a batch of inline draws; these draws do not
// grow the buffer. Excess primitives are dropped and Stats::overflow is set.
PRIM32_API bool GrowFrame(Context* c, uint32_t n);   // ReservePrims' cold path: a larger frame buffer from the backend
static inline bool ReservePrims(Context* c, uint32_t n) {
    const uint64_t need = (uint64_t)c->primCount + n;
    // The backend sizes the next frame from the peak, so it need not grow again.
    if (need > c->primPeak) c->primPeak = need > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)need;
    return need <= c->primCap || GrowFrame(c, n);
}
static inline Prim* AddPrims(Context* c, uint32_t n) {
    uint32_t i = c->primCount;
    if (n > c->primCap - i) { c->overflow = true; return nullptr; }
    c->primCount = i + n;
    return c->prims + i;
}
static inline void DrawRect(Context* c, float x0, float y0, float x1, float y1, Col col) {
    Prim* p = AddPrims(c, 1); if (!p) return;
    p->x0 = x0; p->y0 = y0; p->x1 = x1; p->y1 = y1;
    p->uv0 = 0; p->uv1 = 0; p->color = col;
    p->meta = PackMeta(PRIM_RECT, c->curClip, 0);
}
static inline void DrawRectRounded(Context* c, float x0, float y0, float x1, float y1,
                                   Col col, float radius, Col gradBottom = 0) {
    Prim* p = AddPrims(c, 1); if (!p) return;
    p->x0 = x0; p->y0 = y0; p->x1 = x1; p->y1 = y1;
    p->uv0 = PackF16x2(radius, 0.0f); p->uv1 = gradBottom; p->color = col;
    p->meta = PackMeta(PRIM_RECT_ROUNDED, c->curClip, 0);
}
// A border only touches the edge of its rectangle, but one quad over the whole
// rect runs the pixel shader on every interior pixel just to discard it: a
// 720x860 window shaded 619,000 pixels to draw about 3,000. When the interior
// is worth skipping, the same stroke is emitted as four prims that differ only
// in the part field; the vertex shader shrinks each quad to one edge strip
// (top, bottom, left, right). Geometry fields are identical in all four, so the
// pixel shader computes exactly what it did for the single quad.
static inline void DrawRectStroke(Context* c, float x0, float y0, float x1, float y1,
                                  Col col, float radius, float thickness) {
    const float hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;
    float r = radius < hw ? radius : hw; if (r > hh) r = hh;
    const float inset = (r > thickness ? r : thickness) + 1.0f;
    const float holeW = (x1 - x0) - 2.0f * (thickness + 1.0f), holeH = (y1 - y0) - 2.0f * inset;
    const uint32_t n = (holeW > 0.0f && holeH > 0.0f && holeW * holeH >= 1024.0f) ? 4u : 1u;
    Prim* p = AddPrims(c, n); if (!p) return;
    const uint32_t uv0 = PackF16x2(radius, thickness);
    for (uint32_t part = n == 4u ? 1u : 0u, end = part + n; part < end; part++, p++) {
        p->x0 = x0; p->y0 = y0; p->x1 = x1; p->y1 = y1;
        p->uv0 = uv0; p->uv1 = 0; p->color = col;
        p->meta = PackMetaPart(PRIM_RECT_STROKE, c->curClip, 0, part);
    }
}
static inline void DrawCircle(Context* c, float cx, float cy, float r, Col col, Col gradBottom = 0) {
    Prim* p = AddPrims(c, 1); if (!p) return;
    p->x0 = cx - r; p->y0 = cy - r; p->x1 = cx + r; p->y1 = cy + r;
    p->uv0 = 0; p->uv1 = gradBottom; p->color = col;
    p->meta = PackMeta(PRIM_CIRCLE, c->curClip, 0);
}
static inline void DrawCircleStroke(Context* c, float cx, float cy, float r, Col col, float thickness) {
    Prim* p = AddPrims(c, 1); if (!p) return;
    p->x0 = cx - r; p->y0 = cy - r; p->x1 = cx + r; p->y1 = cy + r;
    p->uv0 = PackF16x2(0.0f, thickness); p->uv1 = 0; p->color = col;
    p->meta = PackMeta(PRIM_CIRCLE_STROKE, c->curClip, 0);
}
static inline void DrawLine(Context* c, float x0, float y0, float x1, float y1, Col col, float thickness) {
    Prim* p = AddPrims(c, 1); if (!p) return;
    p->x0 = x0; p->y0 = y0; p->x1 = x1; p->y1 = y1;   // endpoints; VS builds the AABB
    p->uv0 = PackF16x2(0.0f, thickness); p->uv1 = 0; p->color = col;
    p->meta = PackMeta(PRIM_LINE, c->curClip, 0);
}
static inline void DrawShadow(Context* c, float x0, float y0, float x1, float y1,
                              Col col, float radius, float softness) {
    Prim* p = AddPrims(c, 1); if (!p) return;
    p->x0 = x0; p->y0 = y0; p->x1 = x1; p->y1 = y1;
    p->uv0 = PackF16x2(radius, softness); p->uv1 = 0; p->color = col;
    p->meta = PackMeta(PRIM_SHADOW, c->curClip, 0);
}
static inline void DrawImage(Context* c, float x0, float y0, float x1, float y1,
                             uint32_t texSlot, Col tint = 0xFFFFFFFFu,
                             float u0 = 0, float v0 = 0, float u1 = 1, float v1 = 1) {
    Prim* p = AddPrims(c, 1); if (!p) return;
    p->x0 = x0; p->y0 = y0; p->x1 = x1; p->y1 = y1;
    p->uv0 = PackUV(u0, v0); p->uv1 = PackUV(u1, v1); p->color = tint;
    p->meta = PackMeta(PRIM_IMAGE, c->curClip, texSlot);
}

PRIM32_API void  DrawText(Context* c, float x, float y, Col col, const char* text, const char* end = nullptr);
PRIM32_API void  DrawText(Context* c, FontHandle font, float x, float y, Col col, const char* text, const char* end = nullptr);
PRIM32_API Vec2  TextSize(Context* c, const char* text, const char* end = nullptr);

// ---- DrawList inline primitive bodies (zero-cost forwards)
inline void DrawList::FilledRect(const prim32::Rect& r, Col col, float rounding) {
    if (rounding > 0) DrawRectRounded(ctx, r.x, r.y, r.x + r.w, r.y + r.h, col, rounding);
    else              DrawRect(ctx, r.x, r.y, r.x + r.w, r.y + r.h, col);
}
inline void DrawList::Rect(const prim32::Rect& r, Col col, float thickness, float rounding) {
    DrawRectStroke(ctx, r.x, r.y, r.x + r.w, r.y + r.h, col, rounding, thickness);
}
inline void DrawList::Line(Vec2 a, Vec2 b, Col col, float thickness) {
    DrawLine(ctx, a.x, a.y, b.x, b.y, col, thickness);
}
inline void DrawList::Circle(Vec2 c, float radius, Col col, float thickness) {
    DrawCircleStroke(ctx, c.x, c.y, radius, col, thickness);
}
inline void DrawList::FilledCircle(Vec2 c, float radius, Col col) {
    DrawCircle(ctx, c.x, c.y, radius, col);
}
inline void DrawList::Shadow(const prim32::Rect& r, Col col, float rounding, float softness) {
    DrawShadow(ctx, r.x, r.y, r.x + r.w, r.y + r.h, col, rounding, softness);
}

PRIM32_API DrawList* GetDrawList();   // the current context's draw list

PRIM32_API void  PushClip(float x0, float y0, float x1, float y1, bool intersect = true);
PRIM32_API void  PopClip();

inline void DrawList::PushClipRect(const prim32::Rect& r, bool intersect) { PushClip(r.x, r.y, r.x + r.w, r.y + r.h, intersect); }
inline void DrawList::PopClipRect() { PopClip(); }

// Bounded/aligned/wrapped text (namespace form; DrawList::Text wraps this)
PRIM32_API void DrawTextOpt(Context* c, FontHandle font, const char* text, const prim32::Rect& bounds, const TextOptions& opt);

// ---- layers: arbitrary drawing under / above all windows
PRIM32_API void  BeginLayer(LayerId layer);   // FOREGROUND draws above everything
PRIM32_API void  EndLayer();                  // back to BACKGROUND

// ---- cached (retained) layers
PRIM32_API CachedLayer* CreateCachedLayer(uint32_t maxPrims, const char* name, uint32_t flags = CACHE_NONE);
PRIM32_API void  DestroyCachedLayer(CachedLayer* layer);
PRIM32_API void  BeginCache(CachedLayer* layer);  // redirect all draws into the layer
PRIM32_API void  EndCache();                      // bump version (re-upload once)
PRIM32_API void  DrawCached(CachedLayer* layer, Vec2 offset);  // free per frame

// ==================================================================== widgets
PRIM32_API bool  Begin(const char* name, uint32_t flags = 0);
PRIM32_API void  End();
PRIM32_API void  SetNextWindowPos(Vec2 pos, bool always = false);
PRIM32_API void  SetNextWindowSize(Vec2 size, bool always = false);

// Nested clipped regions with persistent scroll (by id). Zero width/height fills
// the remaining parent content area on that axis.
enum ChildFlags : uint32_t {
    CF_None                    = 0,
    CF_Border                  = 1 << 0,
    CF_NoBackground            = 1 << 1,
    CF_AlwaysVerticalScrollbar = 1 << 2,
};
PRIM32_API bool  BeginChild(const char* id, Vec2 size, uint32_t flags = 0);
PRIM32_API void  EndChild();
PRIM32_API float GetScrollX();
PRIM32_API float GetScrollY();
PRIM32_API void  SetScrollX(float x);
PRIM32_API void  SetScrollY(float y);

PRIM32_API void  Text(const char* text);
PRIM32_API void  TextColored(Col col, const char* text);
PRIM32_API void  TextF(const char* fmt, ...);
PRIM32_API bool  Button(const char* label, Vec2 size = { 0, 0 });
PRIM32_API bool  Checkbox(const char* label, bool* v);
PRIM32_API bool  SliderFloat(const char* label, float* v, float vMin, float vMax, const char* fmt = "%.2f");
PRIM32_API bool  SliderInt(const char* label, int* v, int vMin, int vMax);
PRIM32_API void  ProgressBar(float frac, Vec2 size = { 0, 0 });
PRIM32_API void  Separator();
PRIM32_API void  SameLine(float spacing = -1.0f);
PRIM32_API void  Spacing();
PRIM32_API bool  InvisibleButton(const char* id, Vec2 size);
PRIM32_API void  Dummy(Vec2 size);

// Rows that are entirely outside the current clip rect are skipped by the
// widgets themselves (layout is unchanged, nothing is emitted). A list clipper
// goes further and lets the application skip building hidden rows at all:
//   int first, last;
//   if (BeginListClip(rowCount, 0, &first, &last))
//       for (int i = first; i < last; i++) TextF("row %d", i);
//   EndListClip();
// rowHeight 0 = one line of the current font. Rows must all be that height.
// Only visible rows contribute to the content width. Not nestable.
PRIM32_API bool  BeginListClip(int rowCount, float rowHeight, int* first, int* last);
PRIM32_API void  EndListClip();

// snprintf-compatible formatting with a fast path for the specs UI text is made
// of (%d %i %u %lld %llu %s %c %% and %f with a precision, with optional '0'/'+'
// flags and a width). Anything else takes vsnprintf, so output is always what
// snprintf would produce. Returns the length written (truncated to cap - 1).
PRIM32_API int   Format(char* out, size_t cap, const char* fmt, ...);

PRIM32_API bool  IsItemHovered();
PRIM32_API bool  IsItemActive();
PRIM32_API Vec2  GetCursorScreenPos();
PRIM32_API void  SetCursorScreenPos(Vec2 p);
PRIM32_API Vec2  GetContentAvail();
PRIM32_API float GetFrameHeight();

PRIM32_API void  PushID(const char* id);
PRIM32_API void  PushID(int id);
PRIM32_API void  PopID();

// ================================================================ resources
// Loading happens HERE, never in draw calls: decode once, upload once, then
// draw with the handle every frame for free. All loaders copy what they
// need — the caller may free `data` as soon as the call returns.
// On failure they return the Invalid handle; see GetLastResourceError().
PRIM32_API ImageHandle LoadImageFromFile(const char* path);                     // PNG/JPG/BMP/GIF/TIFF (WIC)
PRIM32_API ImageHandle LoadImageFromMemory(const void* data, size_t size);      // encoded bytes
PRIM32_API ImageHandle LoadImageFromRgba(const void* pixels, int width, int height);
PRIM32_API void        DestroyImage(ImageHandle image);
PRIM32_API bool        IsValid(ImageHandle image);
PRIM32_API Vec2        GetImageSize(ImageHandle image);

PRIM32_API FontHandle  LoadFontFromFile(const char* path, float sizePixels);    // TTF/OTF/TTC
PRIM32_API FontHandle  LoadFontFromMemory(const void* data, size_t size, float sizePixels, int weight = 400);
PRIM32_API void        DestroyFont(FontHandle font);
PRIM32_API bool        IsValid(FontHandle font);
PRIM32_API int         GetFontRasterizer(FontHandle font); // 0 = GDI, 1 = FreeType, -1 = invalid

// Font selection for draw->Text(...) without an explicit font:
//   1. explicit font argument   2. PushFont stack top
//   3. SetDefaultFont           4. built-in font (baked at CreateContext)
PRIM32_API void        SetDefaultFont(FontHandle font);
PRIM32_API FontHandle  GetDefaultFont();
PRIM32_API void        PushFont(FontHandle font);   // invalid handles rejected
PRIM32_API void        PopFont();                   // underflow-safe

PRIM32_API Vec2        MeasureText(const char* text, const char* end = nullptr);            // current font
PRIM32_API Vec2        MeasureText(FontHandle font, const char* text, const char* end = nullptr);
PRIM32_API float       GetFontLineHeight(FontHandle font = InvalidFontHandle);

PRIM32_API const char* GetLastResourceError();      // "" when none; static storage
struct ResourceStats { uint32_t images, fonts; uint64_t textureBytes, atlasBytes; };
PRIM32_API ResourceStats GetResourceStats();

} // namespace prim32
