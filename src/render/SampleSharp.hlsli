// Shared by Rife.hlsl and Predict.hlsl. Needs: SamplerState Linear, float2 OutSize, float2 InvOutSize.

// Catmull-Rom (bicubic) read of a full-resolution picture at a position in pixels (pixel centres at
// +0.5): 4x4 pixels in 9 bilinear reads. Kept within the 2x2 pixels around the position, so sharp
// edges get no halo.
float3 SampleSharp(Texture2D<float4> tex, float2 p)
{
    const float2 s = p - 0.5; // in pixel indices
    const float2 t = floor(s);
    const float2 f = s - t;
    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    const float2 w3 = f * f * (-0.5 + 0.5 * f);
    const float2 w12 = w1 + w2;
    const float2 u0 = (t - 0.5) * InvOutSize;              // pixel t - 1
    const float2 u12 = (t + 0.5 + w2 / w12) * InvOutSize;  // between pixels t and t + 1
    const float2 u3 = (t + 2.5) * InvOutSize;              // pixel t + 2
    float3 c = tex.SampleLevel(Linear, float2(u0.x, u0.y), 0).rgb * (w0.x * w0.y);
    c += tex.SampleLevel(Linear, float2(u12.x, u0.y), 0).rgb * (w12.x * w0.y);
    c += tex.SampleLevel(Linear, float2(u3.x, u0.y), 0).rgb * (w3.x * w0.y);
    c += tex.SampleLevel(Linear, float2(u0.x, u12.y), 0).rgb * (w0.x * w12.y);
    c += tex.SampleLevel(Linear, float2(u12.x, u12.y), 0).rgb * (w12.x * w12.y);
    c += tex.SampleLevel(Linear, float2(u3.x, u12.y), 0).rgb * (w3.x * w12.y);
    c += tex.SampleLevel(Linear, float2(u0.x, u3.y), 0).rgb * (w0.x * w3.y);
    c += tex.SampleLevel(Linear, float2(u12.x, u3.y), 0).rgb * (w12.x * w3.y);
    c += tex.SampleLevel(Linear, float2(u3.x, u3.y), 0).rgb * (w3.x * w3.y);
    const int2 last = int2(OutSize) - 1;
    const int2 i0 = clamp(int2(t), int2(0, 0), last), i1 = clamp(int2(t) + 1, int2(0, 0), last);
    const float3 q00 = tex.Load(int3(i0, 0)).rgb, q10 = tex.Load(int3(i1.x, i0.y, 0)).rgb;
    const float3 q01 = tex.Load(int3(i0.x, i1.y, 0)).rgb, q11 = tex.Load(int3(i1, 0)).rgb;
    return clamp(c, min(min(q00, q10), min(q01, q11)), max(max(q00, q10), max(q01, q11)));
}
