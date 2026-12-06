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

float4 PSNv12(VSOut i) : SV_Target
{
    float luma = texY.Load(int3((int)i.pos.x, (int)i.pos.y, 0));
    float2 c = texUV.SampleLevel(linearClamp, i.uv, 0);
    return YuvToRgb(luma, c.x, c.y);
}

// Planar Y / Cb / Cr (decoded MJPEG, any chroma subsampling).
Texture2D<float> texCb : register(t1);
Texture2D<float> texCr : register(t2);

float4 PSPlanar(VSOut i) : SV_Target
{
    float luma = texY.Load(int3((int)i.pos.x, (int)i.pos.y, 0));
    float cb = texCb.SampleLevel(linearClamp, i.uv, 0);
    float cr = texCr.SampleLevel(linearClamp, i.uv, 0);
    return YuvToRgb(luma, cb, cr);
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
