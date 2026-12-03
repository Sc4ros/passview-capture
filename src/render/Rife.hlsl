// "Qualité IA" generated frames: the D3D11 side of RIFE.
//
// CSRifeDown: shrinks a captured picture to RIFE's work size (about 960x540), averaging 4x4 samples
//             per pixel, straight into the network's input format: red, green and blue planes in
//             half floats, padded with black to multiples of 32. The CPU reads it back and hands it
//             to the RIFE thread as it is.
// CSRifeWarp: builds the full-resolution in-between picture from RIFE's answer: for every pixel, two
//             motion vectors (where it comes from in picture A and in picture B) and a mix weight,
//             all computed at the small size and interpolated here. Same arithmetic as RIFE's own last
//             layers (backward warp, bilinear, then A * m + B * (1 - m)), only at full resolution.

cbuffer RifeParams : register(b0)
{
    float2 OutSize;    // full-resolution picture
    float2 InvOutSize;
    float2 LowSize;    // RIFE work size
    float2 InvLowSize;
    float2 FlowScale;  // full-resolution pixels per work-size pixel
    float2 PadSize;    // RIFE's planes: work size rounded up to multiples of 32
};

SamplerState Linear : register(s0);

Texture2D<float4> ColorA : register(t0);
Texture2D<float4> ColorB : register(t1);
Texture2D<float> Flow : register(t2); // 4 planes stacked vertically: A.x, A.y, B.x, B.y
Texture2D<float> Mask : register(t3); // weight of A, before the sigmoid

RWTexture2D<unorm float4> Output : register(u0);
RWTexture2D<float> Planes : register(u1); // 3 planes stacked vertically: R, G, B

[numthreads(8, 8, 1)]
void CSRifeDown(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)PadSize.x || id.y >= (uint)PadSize.y) return;
    const uint planeH = (uint)PadSize.y;
    if (id.x >= (uint)LowSize.x || id.y >= (uint)LowSize.y) { // padding: black, as rife-ncnn-vulkan
        Planes[id.xy] = 0;
        Planes[uint2(id.x, id.y + planeH)] = 0;
        Planes[uint2(id.x, id.y + 2 * planeH)] = 0;
        return;
    }
    float4 sum = 0;
    [unroll] for (int j = 0; j < 4; ++j) {
        [unroll] for (int i = 0; i < 4; ++i) {
            const float2 p = (float2(id.xy) + (float2(i, j) + 0.5) * 0.25) * FlowScale; // full-resolution position
            sum += ColorA.SampleLevel(Linear, p * InvOutSize, 0);
        }
    }
    sum /= 16.0;
    Planes[id.xy] = sum.r;
    Planes[uint2(id.x, id.y + planeH)] = sum.g;
    Planes[uint2(id.x, id.y + 2 * planeH)] = sum.b;
}

// Bilinear read of a work-size texture at a position in work-size pixels (pixel centres at +0.5),
// with Load so the arithmetic is exact and the same on every GPU.
float PlaneAt(Texture2D<float> tex, int plane, float2 p)
{
    const float2 q = clamp(p - 0.5, 0.0, LowSize - 1.0);
    const int2 i0 = int2(floor(q));
    const int2 i1 = min(i0 + 1, int2(LowSize) - 1);
    const float2 t = q - float2(i0);
    const int dy = plane * int(PadSize.y);
    const float a = lerp(tex.Load(int3(i0.x, i0.y + dy, 0)), tex.Load(int3(i1.x, i0.y + dy, 0)), t.x);
    const float b = lerp(tex.Load(int3(i0.x, i1.y + dy, 0)), tex.Load(int3(i1.x, i1.y + dy, 0)), t.x);
    return lerp(a, b, t.y);
}

float4 FlowAt(float2 p)
{
    return float4(PlaneAt(Flow, 0, p), PlaneAt(Flow, 1, p), PlaneAt(Flow, 2, p), PlaneAt(Flow, 3, p));
}

float MaskAt(float2 p)
{
    return 1.0 / (1.0 + exp(-PlaneAt(Mask, 0, p))); // RIFE's sigmoid
}

[numthreads(8, 8, 1)]
void CSRifeWarp(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)OutSize.x || id.y >= (uint)OutSize.y) return;
    const float2 p = float2(id.xy) + 0.5;        // full-resolution pixel centre
    const float2 low = p / FlowScale;            // same place at the work size
    const float4 f = FlowAt(low) * FlowScale.xyxy;
    const float m = saturate(MaskAt(low));
    const float3 a = ColorA.SampleLevel(Linear, (p + f.xy) * InvOutSize, 0).rgb;
    const float3 b = ColorB.SampleLevel(Linear, (p + f.zw) * InvOutSize, 0).rgb;
    Output[id.xy] = float4(a * m + b * (1.0 - m), 1.0);
}
