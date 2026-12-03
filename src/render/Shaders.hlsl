// PassView shaders. Compiled at build time (fxc, SM 5.0) into C headers.
//
// Pass 1 converts the capture format to RGBA at native resolution (1 output
// pixel = 1 source pixel, integer Loads, no filtering errors).
// Pass 2 scales that RGBA frame into the window (bilinear).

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
