struct Prim { float4 rect; uint uv0; uint uv1; uint color; uint meta; };
cbuffer CB : register(b0) {
    float2 uScale; float2 uOffset; uint uBase; uint uClipBase; float2 uClipOffset;
    Prim uInlinePrim; float4 uInlineClip; // only when GPU allocation failed and the ring is full
};
StructuredBuffer<Prim>   Prims : register(t0);
StructuredBuffer<float4> Clips : register(t1);
Texture2D    Tex[256] : register(t0, space1);
SamplerState SLin    : register(s0);

#define T_RECT      0
#define T_GLYPH     1
#define T_RRECT     2
#define T_RSTROKE   3
#define T_CIRCLE    4
#define T_CSTROKE   5
#define T_LINE      6
#define T_IMAGE     7
#define T_SHADOW    8
#define T_IMAGE_PREMUL 9

// What crosses from VS to PS is the expensive part of this pipeline, more than
// the instructions on either side: every attribute register is set up per
// triangle and fetched per pixel. So the prim's four packed words travel as ONE
// flat register and the PS decodes the few fields its primitive type needs.
// Measured against separate color / gradient / param / meta attributes (five
// registers), identical pixels: shadows 5.45 -> 3.59 ms, overdraw 1.52 -> 1.29,
// 935K glyphs 0.97 -> 0.74, a 24-window UI 0.25 -> 0.20.
struct V2P {
    float4 pos  : SV_Position;
    float2 uv   : TEXCOORD0;
    nointerpolation uint4  raw  : RAW;    // Prim uv0, uv1, color, meta
    nointerpolation float4 geo  : GEO;    // center.xy, half.xy (LINE: endpoints)
};

float4 UnpackColor(uint c) {
    return float4(c & 0xff, (c >> 8) & 0xff, (c >> 16) & 0xff, c >> 24) * (1.0 / 255.0);
}

// One instance per primitive, 4 vertices as a triangle strip. Six vertices per
// quad would run the whole prim decode (a 32-byte structured load from the
// upload heap, plus the clip fetch) 50% more often for the same two triangles.
V2P VSMain(uint vid : SV_VertexID, uint pi : SV_InstanceID) {
    Prim p;
    float4 cl;
    [branch] if (uBase == 0xffffffffu) {
        p = uInlinePrim; cl = uInlineClip;
    } else {
        p = Prims[uBase + pi];
        cl = Clips[((p.meta >> 4) & 4095u) + uClipBase];
    }
    cl += uClipOffset.xyxy;

    uint type = p.meta & 15u;
    float pa = f16tof32(p.uv0);
    float pb = f16tof32(p.uv0 >> 16);

    float4 rect = p.rect + uOffset.xyxy;   // cached layers move for free

    float2 cw = float2(vid & 1u, (vid >> 1) & 1u);     // strip corners: 00 10 01 11

    // quad AABB (lines & shadows extend beyond their rect)
    float4 r = rect;
    bool oriented = false;
    float2 opos = 0;
    if (type == T_LINE) {
        float pad = pb * 0.5 + 1.5;
        r = float4(min(rect.xy, rect.zw) - pad, max(rect.xy, rect.zw) + pad);
        // A diagonal line covers a sliver of its bounding box, and every pixel
        // of the box still runs the pixel shader. When nothing needs clipping,
        // hug the capsule with a rotated quad instead. A clipped line keeps the
        // box: clamping rotated corners per vertex would cut covered pixels.
        if (all(r.xy >= cl.xy) && all(r.zw <= cl.zw)) {
            float2 d = rect.zw - rect.xy;
            float len = length(d);
            float2 dir = len > 1e-4 ? d / len : float2(1.0, 0.0);
            opos = rect.xy + dir * lerp(-pad, len + pad, cw.x)
                           + float2(-dir.y, dir.x) * lerp(-pad, pad, cw.y);
            oriented = true;
        }
    } else if (type == T_SHADOW) {
        // Inflate by exactly as far as the falloff can still be seen. The PS
        // uses exp2(-2.885*q*q) with q = max(d,0)/s, which drops under the
        // 0.0035 discard threshold at q = 1.68 even at full alpha, so 2.0 was
        // rasterizing a ring of guaranteed-discarded pixels. Clamp s the same
        // way the PS does: with pb < 0.5 the old form inflated by less than the
        // falloff the PS then drew, clipping small-softness shadows.
        float s = max(pb, 0.5);
        r += float4(-s, -s, s, s) * 1.70;
    } else if (type == T_RSTROKE) {
        // A border emitted as four prims (prim32.h, DrawRectStroke): each one
        // rasterizes a single edge strip of the same stroke, so the interior
        // of the rectangle is never shaded. part 0 = the whole rect.
        uint part = (p.meta >> 24) & 7u;
        if (part != 0u) {
            float2 half = (rect.zw - rect.xy) * 0.5;
            float inset = max(min(pa, min(half.x, half.y)), pb) + 1.0;
            if (part == 1u)      r.w = rect.y + inset;                  // top
            else if (part == 2u) r.y = rect.w - inset;                  // bottom
            else {
                r.y = rect.y + inset; r.w = rect.w - inset;
                if (part == 3u) r.z = rect.x + pb + 1.0;                // left
                else            r.x = rect.z - pb - 1.0;                // right
            }
        }
    }

    // vertex-shader clipping: clamp the quad, zero scissor changes ever
    float4 rc = float4(max(r.xy, cl.xy), min(r.zw, cl.zw));
    if (rc.z <= rc.x || rc.w <= rc.y) rc = 0;          // culled: zero-area

    float2 pos = oriented ? opos : lerp(rc.xy, rc.zw, cw);

    // uv remap through the ORIGINAL rect so clamping keeps texture registration
    float2 t = (pos - rect.xy) / max(rect.zw - rect.xy, 1e-6);
    float2 uvA = float2(p.uv0 & 0xffff, p.uv0 >> 16) * (1.0 / 65535.0);
    float2 uvB = float2(p.uv1 & 0xffff, p.uv1 >> 16) * (1.0 / 65535.0);

    // Per-prim invariants (clamped radius, half stroke, 1/softness, gradient t)
    // are deliberately NOT precomputed here and passed down: each would be one
    // more attribute, and moving them into flat attributes made the fill-bound
    // overdraw pass slower (1.45 -> 1.61 ms) despite fewer PS instructions.
    // geo is the exception: the PS cannot rebuild it from the packed words.
    V2P o;
    o.pos  = float4(pos.x * uScale.x - 1.0, 1.0 - pos.y * uScale.y, 0.5, 1.0);
    o.uv   = lerp(uvA, uvB, t);
    o.raw  = uint4(p.uv0, p.uv1, p.color, p.meta);
    o.geo  = (type == T_LINE) ? rect
           : float4((rect.xy + rect.zw) * 0.5, (rect.zw - rect.xy) * 0.5);
    return o;
}

float SdRoundBox(float2 p, float2 h, float r) {
    float2 q = abs(p) - h + r;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

float4 PSMain(V2P i) : SV_Target {
    uint type = i.raw.w & 15u;
    uint tex = (i.raw.w >> 16) & 255u;
    float2 px = i.pos.xy;                 // pixel center, screen space
    float4 col = UnpackColor(i.raw.z);
    float a = 1.0;

    [branch]
    if (type == T_RECT) {
        // solid: fastest possible path
    } else if (type == T_GLYPH) {
        // The coverage gamma is baked into the atlas at rasterization time
        // (PRIM32_GLYPH_GAMMA), so this is a plain fetch -- it used to be a
        // pow() on every text pixel of every frame for a curve that only ever
        // depended on the glyph bitmap.
        // Built-in atlas is almost always slot 0; avoid NonUniform on the hot path.
        if (tex == 0) a = Tex[0].Sample(SLin, i.uv).r;
        else a = Tex[NonUniformResourceIndex(tex)].Sample(SLin, i.uv).r;
    } else if (type == T_IMAGE || type == T_IMAGE_PREMUL) {
        float4 c;
        if (tex == 0) c = Tex[0].Sample(SLin, i.uv);
        else c = Tex[NonUniformResourceIndex(tex)].Sample(SLin, i.uv);
        // Rasterizing onto transparent black already multiplied RGB by alpha.
        // Undo it exactly once before the existing straight-alpha blend.
        if (type == T_IMAGE_PREMUL) c.rgb /= max(c.a, 1e-6);
        col *= c;
    } else if (type == T_LINE) {
        float2 pa2 = px - i.geo.xy, ba = i.geo.zw - i.geo.xy;
        float h = saturate(dot(pa2, ba) / max(dot(ba, ba), 1e-6));
        float d = length(pa2 - ba * h) - f16tof32(i.raw.x >> 16) * 0.5;
        a = saturate(0.5 - d);
    } else {
        // SDF family — distances in pixels, 1px analytic AA
        float pa = f16tof32(i.raw.x), pb = f16tof32(i.raw.x >> 16);   // radius, thickness/softness
        float d;
        if (type == T_CIRCLE || type == T_CSTROKE) {
            float r = min(i.geo.z, i.geo.w);
            d = length(px - i.geo.xy) - r;
        } else {
            d = SdRoundBox(px - i.geo.xy, i.geo.zw, min(pa, min(i.geo.z, i.geo.w)));
        }
        if (i.raw.y >= 0x01000000u) {   // vertical gradient: uv1 is the bottom color (packed alpha > 0)
            float t = saturate((px.y - (i.geo.y - i.geo.w)) / max(i.geo.w * 2.0, 1e-6));
            col = lerp(col, UnpackColor(i.raw.y), t);
        }
        if (type == T_RSTROKE || type == T_CSTROKE)
            d = abs(d + pb * 0.5) - pb * 0.5;   // stroke kept inside bounds
        if (type == T_SHADOW) {
            float s = max(pb, 0.5);
            float q = max(d, 0.0) / s;
            a = exp2(-2.885 * q * q);        // gaussian-ish falloff, a=1 inside
        } else {
            a = saturate(0.5 - d);
        }
    }
    float4 o = float4(col.rgb, col.a * a);
    // Measured neutral on Ampere (identical UI pass with and without, in fill-
    // bound and primitive-bound modes alike) -- the ROP blends a near-zero alpha
    // as fast as it kills the pixel. Kept for tile-based GPUs, where skipping
    // the framebuffer traffic is not free.
    if (o.a < 0.0035) discard;
    return o;
}
