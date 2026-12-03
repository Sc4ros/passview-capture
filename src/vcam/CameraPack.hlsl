// Virtual camera: scales the current picture to the camera size (letterboxed) and packs it
// as tightly packed 24-bit BGR rows, top-down: exactly the layout Softcam's shared memory
// expects. One thread writes one 32-bit word (4 bytes = 1 1/3 pixels), so the CPU side
// only has to memcpy the result. The RGB -> BGR shuffle never touches the CPU.

Texture2D<float4> Src : register(t0);
SamplerState Linear : register(s0);
RWByteAddressBuffer Dst : register(u0);

cbuffer Params : register(b0)
{
    uint DstWidth;
    uint DstHeight;
    uint WordsPerRow; // DstWidth * 3 / 4
    uint Pad0;
    float4 Content;   // picture rectangle inside the camera image: x, y, w, h (pixels)
};

float3 Fetch(uint x, uint y)
{
    float2 uv = (float2(x, y) + 0.5 - Content.xy) / Content.zw;
    if (any(uv < 0.0) || any(uv > 1.0))
        return float3(0, 0, 0); // letterbox bars
    return Src.SampleLevel(Linear, uv, 0).rgb;
}

uint ToByte(float v) { return (uint)(saturate(v) * 255.0 + 0.5); }

[numthreads(16, 8, 1)]
void CSPackBgr(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= WordsPerRow || id.y >= DstHeight)
        return;
    const uint b0 = id.x * 4;
    const uint pA = b0 / 3;
    const uint pB = (b0 + 3) / 3; // the 4 bytes span at most two pixels
    const float3 cA = Fetch(pA, id.y);
    const float3 cB = Fetch(pB, id.y);
    uint word = 0;
    [unroll] for (uint i = 0; i < 4; ++i) {
        const uint b = b0 + i;
        const float3 c = (b / 3 == pA) ? cA : cB;
        const uint ch = b % 3;
        const float v = ch == 0 ? c.b : (ch == 1 ? c.g : c.r);
        word |= ToByte(v) << (8 * i);
    }
    Dst.Store((id.y * WordsPerRow + id.x) * 4, word);
}
