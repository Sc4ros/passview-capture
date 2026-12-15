// PassView shaders. Compiled at build time (fxc, SM 5.0) into C headers.
//
// Pass 1 converts the capture format to RGBA at native resolution (1 output
// pixel = 1 source pixel, integer Loads, no filtering errors).
// Pass 2 scales that RGBA frame into the window (bilinear), sharpened or not.

cbuffer ColorParams : register(b0)
{
    float4 rowR;     // RGB = rowX · (Y', Cb', Cr')
    float4 rowG;
    float4 rowB;
    float4 range;    // x: Y offset, y: Y scale, z: chroma offset, w: chroma scale
    float4 size;     // x: frame width, y: frame height, z: YUY2 macropixel width
};

SamplerState linearClamp : register(s0);

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

// Single triangle covering the viewport: no vertex buffer needed.
VSOut VSFullscreen(uint id : SV_VertexID)
{
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float4 YuvToRgb(float y, float cb, float cr)
{
    float3 yuv = float3((y - range.x) * range.y, (cb - range.z) * range.w, (cr - range.z) * range.w);
    float3 rgb = float3(dot(rowR.xyz, yuv), dot(rowG.xyz, yuv), dot(rowB.xyz, yuv));
    return float4(saturate(rgb), 1.0);
}

// YUY2 uploaded as RGBA8 at half width: r = Y0, g = U, b = Y1, a = V.
Texture2D<float4> texYuy2 : register(t0);

float4 PSYuy2(VSOut i) : SV_Target
{
    int x = (int)i.pos.x;
    int y = (int)i.pos.y;
    int mx = x >> 1;
    float4 p = texYuy2.Load(int3(mx, y, 0));
    float luma = (x & 1) ? p.b : p.r;
    float2 c = p.ga;
    if (x & 1)
    {
        // Odd pixels sit between two chroma samples: interpolate (co-sited chroma).
        int nx = min(mx + 1, (int)size.z - 1);
        c = 0.5 * (c + texYuy2.Load(int3(nx, y, 0)).ga);
    }
    return YuvToRgb(luma, c.x, c.y);
}

// NV12: full-resolution Y plane + half-resolution interleaved CbCr plane.
Texture2D<float>  texY  : register(t0);
Texture2D<float2> texUV : register(t1);

// The card sends colour at half the width and half the height. Read as is (a bilinear read of the 2x2
// colour samples around the pixel), every coloured edge is spread over 2 pixels: red or blue text,
// HUD icons, outlines. Each colour sample covers 2x2 pixels whose brightness is known, though, and
// colour mostly changes where brightness does: over those 4 samples, colour is fitted as a straight
// line of brightness (least squares), then read at the pixel's own brightness. How much of that is
// used: the square of the correlation of colour and brightness over the 4 samples (none where they do
// not follow each other, all where they do), and the result stays within the 4 samples' range, so it
// can sharpen an edge but never add a colour that is not there.
// Measured against full-resolution colour: 1.3 dB closer on 7 frames of a player's game recordings
// (shrunk to a quarter, so that the recording's own colour blur does not count), 7 dB on pictures with
// clean edges, never more than 0.1 dB further on any of them, whether the card samples colour between
// pixels (as assumed here) or on the left one. 0.03 to 0.07 ms more GPU work per picture.
static const float kChromaEps = 7.5e-5; // brightness variance (code values / 255) that counts as flat: about 2 levels

float4 PSNv12(VSOut i) : SV_Target
{
    const int2 p = int2(i.pos.xy);
    const float luma = texY.Load(int3(p, 0));

    // The 2x2 colour samples around the pixel (colour sample k sits between pixels 2k and 2k + 1).
    const int2 last = int2(floor(size.xy * 0.5)) - 1;
    const float2 c = (float2(p) + 0.5) * 0.5 - 0.5;
    const float2 cf = floor(c);
    const float2 t = c - cf;
    const int2 c0 = clamp(int2(cf), int2(0, 0), last), c1 = clamp(int2(cf) + 1, int2(0, 0), last);
    const float2 s00 = texUV.Load(int3(c0.x, c0.y, 0)), s10 = texUV.Load(int3(c1.x, c0.y, 0));
    const float2 s01 = texUV.Load(int3(c0.x, c1.y, 0)), s11 = texUV.Load(int3(c1.x, c1.y, 0));
    const float2 bilinear = lerp(lerp(s00, s10, t.x), lerp(s01, s11, t.x), t.y);

    // Brightness of each sample's 2x2 pixels (Gather between them returns exactly those 4).
    const float2 inv = 1.0 / size.xy;
    const float4 quarter = 0.25;
    const float4 yl = float4(dot(texY.Gather(linearClamp, (float2(c0.x, c0.y) * 2.0 + 1.0) * inv), quarter),
        dot(texY.Gather(linearClamp, (float2(c1.x, c0.y) * 2.0 + 1.0) * inv), quarter),
        dot(texY.Gather(linearClamp, (float2(c0.x, c1.y) * 2.0 + 1.0) * inv), quarter),
        dot(texY.Gather(linearClamp, (float2(c1.x, c1.y) * 2.0 + 1.0) * inv), quarter));

    // Least squares over the 4 samples, Cb and Cr together.
    const float4 cb = float4(s00.x, s10.x, s01.x, s11.x), cr = float4(s00.y, s10.y, s01.y, s11.y);
    const float my = dot(yl, quarter);
    const float vy = dot(yl * yl, quarter) - my * my + kChromaEps;
    const float2 mc = float2(dot(cb, quarter), dot(cr, quarter));
    const float2 vc = float2(dot(cb * cb, quarter), dot(cr * cr, quarter)) - mc * mc + kChromaEps;
    const float2 cov = float2(dot(yl * cb, quarter), dot(yl * cr, quarter)) - my * mc;
    const float2 fitted = mc + cov / vy * (luma - my);
    const float2 trust = saturate(cov * cov / (vy * vc));
    const float2 lo = min(min(s00, s10), min(s01, s11)), hi = max(max(s00, s10), max(s01, s11));
    const float2 chroma = clamp(lerp(bilinear, fitted, trust), lo, hi);
    return YuvToRgb(luma, chroma.x, chroma.y);
}

// Planar Y / Cb / Cr: MJPEG decoded by PassView (8-bit planes) or cleaned by CSDeblock (16-bit float
// planes), any chroma subsampling. Subsampled colour is rebuilt from the pixels' brightness exactly as in
// PSNv12 (same fit over the 2x2 nearest colour samples), each colour sample's brightness being the mean
// of the pixels it covers (2x1 for the 4:2:2 of capture cards, 2x2 for 4:2:0). Full-resolution colour is
// read as is; a grayscale JPEG comes with 1x1 neutral colour planes.
// Measured on pictures through a capture card's JPEG (4:2:2, quality 75), against a bilinear read: 0.1 dB
// closer on game pictures, 0.9 dB on pictures with clean edges, 0.15 dB further on game recordings whose
// own colour was already blurred by their video encoder.
Texture2D<float> texCb : register(t1);
Texture2D<float> texCr : register(t2);

float LumaUnder(int2 c, int2 sub, int2 lumaLast)
{
    float sum = 0.0;
    [loop] for (int dy = 0; dy < sub.y; ++dy)
        [loop] for (int dx = 0; dx < sub.x; ++dx) sum += texY.Load(int3(min(c * sub + int2(dx, dy), lumaLast), 0));
    return sum / float(sub.x * sub.y);
}

float4 PSPlanar(VSOut i) : SV_Target
{
    const int2 p = int2(i.pos.xy);
    const float luma = texY.Load(int3(p, 0));
    uint lw, lh, cw, ch;
    texY.GetDimensions(lw, lh);
    texCb.GetDimensions(cw, ch);
    if (cw == lw && ch == lh) return YuvToRgb(luma, texCb.Load(int3(p, 0)), texCr.Load(int3(p, 0)));
    if (cw <= 1 && ch <= 1) return YuvToRgb(luma, texCb.Load(int3(0, 0, 0)), texCr.Load(int3(0, 0, 0)));

    const int2 sub = int2((lw + cw - 1) / cw, (lh + ch - 1) / ch); // pixels per colour sample
    const int2 last = int2(cw, ch) - 1, lumaLast = int2(lw, lh) - 1;
    const float2 c = (float2(p) + 0.5) / float2(sub) - 0.5;
    const float2 cf = floor(c);
    const float2 t = c - cf;
    const int2 c0 = clamp(int2(cf), int2(0, 0), last), c1 = clamp(int2(cf) + 1, int2(0, 0), last);
    const int2 k10 = int2(c1.x, c0.y), k01 = int2(c0.x, c1.y);
    const float2 s00 = float2(texCb.Load(int3(c0, 0)), texCr.Load(int3(c0, 0)));
    const float2 s10 = float2(texCb.Load(int3(k10, 0)), texCr.Load(int3(k10, 0)));
    const float2 s01 = float2(texCb.Load(int3(k01, 0)), texCr.Load(int3(k01, 0)));
    const float2 s11 = float2(texCb.Load(int3(c1, 0)), texCr.Load(int3(c1, 0)));
    const float2 bilinear = lerp(lerp(s00, s10, t.x), lerp(s01, s11, t.x), t.y);
    const float4 yl = float4(LumaUnder(c0, sub, lumaLast), LumaUnder(k10, sub, lumaLast),
                             LumaUnder(k01, sub, lumaLast), LumaUnder(c1, sub, lumaLast));

    const float4 quarter = 0.25;
    const float4 cb = float4(s00.x, s10.x, s01.x, s11.x), cr = float4(s00.y, s10.y, s01.y, s11.y);
    const float my = dot(yl, quarter);
    const float vy = dot(yl * yl, quarter) - my * my + kChromaEps;
    const float2 mc = float2(dot(cb, quarter), dot(cr, quarter));
    const float2 vc = float2(dot(cb * cb, quarter), dot(cr * cr, quarter)) - mc * mc + kChromaEps;
    const float2 cov = float2(dot(yl * cb, quarter), dot(yl * cr, quarter)) - my * mc;
    const float2 fitted = mc + cov / vy * (luma - my);
    const float2 trust = saturate(cov * cov / (vy * vc));
    const float2 lo = min(min(s00, s10), min(s01, s11)), hi = max(max(s00, s10), max(s01, s11));
    const float2 chroma = clamp(lerp(bilinear, fitted, trust), lo, hi);
    return YuvToRgb(luma, chroma.x, chroma.y);
}

// Pass 2: scale the RGBA frame into the window.
Texture2D<float4> texFrame : register(t0);

float4 PSBlit(VSOut i) : SV_Target
{
    return texFrame.SampleLevel(linearClamp, i.uv, 0);
}

// Pass 2 with "Netteté": AMD FidelityFX CAS (Contrast Adaptive Sharpening, ffx_cas.h 1.20190610,
// MIT), its sharpen-only path in its default form (5-tap cross, green channel weights, no
// CAS_BETTER_DIAGONALS / CAS_SLOW), run on the frame's own pixels; the four around the window
// pixel are then blended bilinearly, like PSBlit. Only drawn when the setting is above 0.
cbuffer SharpenParams : register(b1)
{
    float4 sharpen; // xy: frame size in pixels, z: CAS peak (-1/8 .. -1/5), w: how much of CAS's result
};

float3 CasAt(int2 p)
{
    //   b
    // d e f
    //   h
    const int2 last = int2(sharpen.xy) - 1;
    const float3 b = texFrame.Load(int3(clamp(p + int2(0, -1), int2(0, 0), last), 0)).rgb;
    const float3 d = texFrame.Load(int3(clamp(p + int2(-1, 0), int2(0, 0), last), 0)).rgb;
    const float3 e = texFrame.Load(int3(clamp(p, int2(0, 0), last), 0)).rgb;
    const float3 f = texFrame.Load(int3(clamp(p + int2(1, 0), int2(0, 0), last), 0)).rgb;
    const float3 h = texFrame.Load(int3(clamp(p + int2(0, 1), int2(0, 0), last), 0)).rgb;
    // Soft minimum and maximum of green, distance to the signal limits over the maximum, shaped.
    const float mn = min(min(min(d.g, e.g), min(f.g, b.g)), h.g);
    const float mx = max(max(max(d.g, e.g), max(f.g, b.g)), h.g);
    const float amp = sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 1.0 / 1024.0)));
    // Filter  0 w 0 / w 1 w / 0 w 0, normalised.
    const float w = amp * sharpen.z;
    const float3 cas = saturate((b * w + d * w + f * w + h * w + e) / (1.0 + 4.0 * w));
    return lerp(e, cas, sharpen.w);
}

float4 PSBlitSharp(VSOut i) : SV_Target
{
    const float2 p = i.uv * sharpen.xy - 0.5; // frame pixel coordinates, centres on integers
    const float2 base = floor(p);
    const float2 t = p - base;
    const int2 q = int2(base);
    const float3 top = lerp(CasAt(q), CasAt(q + int2(1, 0)), t.x);
    const float3 bottom = lerp(CasAt(q + int2(0, 1)), CasAt(q + int2(1, 1)), t.x);
    return float4(lerp(top, bottom, t.y), 1.0);
}
