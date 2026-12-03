// Frame generation (30 -> 60 images/s): builds the picture halfway between two real frames
// A (older) and B (newer) of a game running at 30 fps.
//
// 1. Luma pyramids (1/2, 1/4, 1/8, 1/16 of the frame), built once per real frame.
// 2. Symmetric block matching, coarse to fine: for each 8x8 block of the MIDDLE frame, find v
//    such that A(p - v/2) matches B(p + v/2). Working from the middle frame gives every output
//    pixel a vector (no holes, no overlaps). Coarse level: full search; finer levels: the
//    parent vectors of the 3x3 neighbourhood (+ zero) refined by +-1 then +-0.5 pixel, with a
//    small smoothness penalty towards their median.
// 3. 3x3 median of the finest field + count of badly matched blocks (scene cut detection).
// 4. Per pixel (half resolution): pick the best of the 4 nearest block vectors, their bilinear
//    blend and the zero vector (keeps a static HUD sharp) by comparing 3x3 neighbourhoods.
// 5. Full resolution: average of A and B warped halfway. Where nothing matches well, fade to a
//    plain cross-fade; on a scene cut, show B.
//
// All motion vectors are in pixels of the level they belong to, A -> B.

Texture2D<float4> TexA : register(t0);
Texture2D<float4> TexB : register(t1);
Texture2D<float4> TexField : register(t2);
ByteAddressBuffer CounterIn : register(t3);
Texture2D<float> LumaA : register(t4);
Texture2D<float> LumaB : register(t5);

RWTexture2D<float> OutLuma : register(u0);
RWTexture2D<float4> OutField : register(u1);
RWTexture2D<unorm float4> OutColor : register(u2);
RWByteAddressBuffer Counter : register(u3);

SamplerState Linear : register(s0);

cbuffer Params : register(b0)
{
    float2 SrcSize;     // size of the level being read, in pixels
    float2 InvSrcSize;
    uint2 GridSize;     // vector grid written by this pass
    uint2 ParentSize;   // vector grid of the coarser level (refine pass)
    uint2 OutSize;      // pixels written by this pass (luma, dense field, colour)
    float Lambda;       // smoothness penalty, per pixel of deviation from the predicted vector
    float Radius;       // full-search radius in pixels of this level (refine: 0 = none)
    float BadCost;      // a block whose mean error is above this counts as unmatched
    float CutBlocks;    // scene cut when more blocks than this are unmatched
    float FadeLo;       // per-pixel error where the fallback cross-fade starts...
    float FadeHi;       // ...and where it takes over completely
};

static const float3 kLumaWeights = float3(0.2126, 0.7152, 0.0722);

// ---------------------------------------------------------------------------------------------
// 1. Pyramids

[numthreads(8, 8, 1)]
void CSLumaFromColor(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= OutSize)) return;
    // Centre of the 2x2 source block: the bilinear sampler averages the four pixels.
    const float2 uv = (float2(id.xy) * 2.0 + 1.0) * InvSrcSize;
    OutLuma[id.xy] = dot(TexA.SampleLevel(Linear, uv, 0).rgb, kLumaWeights);
}

[numthreads(8, 8, 1)]
void CSLumaDown(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= OutSize)) return;
    const float2 uv = (float2(id.xy) * 2.0 + 1.0) * InvSrcSize;
    OutLuma[id.xy] = LumaA.SampleLevel(Linear, uv, 0);
}

// ---------------------------------------------------------------------------------------------
// 2. Block matching

groupshared float gsCost[64];
groupshared float2 gsVec[64];
groupshared float gsSad[64];
groupshared float2 gsPred[10];
groupshared float2 gsMedian;

float BlockSad(uint2 block, float2 v)
{
    const float2 base = float2(block * 8) + 0.5;
    const float2 h = v * 0.5;
    float sum = 0.0;
    [unroll] for (uint y = 0; y < 8; ++y) {
        [unroll] for (uint x = 0; x < 8; ++x) {
            const float2 p = base + float2(x, y);
            sum += abs(LumaA.SampleLevel(Linear, (p - h) * InvSrcSize, 0) - LumaB.SampleLevel(Linear, (p + h) * InvSrcSize, 0));
        }
    }
    return sum * (1.0 / 64.0);
}

// Keeps the cheapest candidate of the 64 threads in slot 0.
void ReduceMin(uint tid)
{
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 32; s > 0; s >>= 1) {
        if (tid < s && gsCost[tid + s] < gsCost[tid]) {
            gsCost[tid] = gsCost[tid + s];
            gsVec[tid] = gsVec[tid + s];
            gsSad[tid] = gsSad[tid + s];
        }
        GroupMemoryBarrierWithGroupSync();
    }
}

[numthreads(64, 1, 1)]
void CSSearchCoarse(uint3 gid : SV_GroupID, uint tid : SV_GroupIndex)
{
    const uint r = (uint)Radius;
    const uint d = 2 * r + 1;
    float best = 1e9, bestSad = 1e9;
    float2 bestV = 0;
    for (uint c = tid; c < d * d; c += 64) {
        const float2 v = float2(float(c % d) - float(r), float(c / d) - float(r));
        const float sad = BlockSad(gid.xy, v);
        // Slight preference for small motions: flat areas stay still instead of drifting.
        const float cost = sad + Lambda * 0.5 * (abs(v.x) + abs(v.y));
        if (cost < best) { best = cost; bestSad = sad; bestV = v; }
    }
    gsCost[tid] = best;
    gsVec[tid] = bestV;
    gsSad[tid] = bestSad;
    ReduceMin(tid);
    if (tid == 0) OutField[gid.xy] = float4(gsVec[0], gsSad[0], 0);
}

float Median3(float a, float b, float c) { return max(min(a, b), min(max(a, b), c)); }

// Median of 9: sort each row of 3 conceptually, then med3(max of row minima,
// med of row medians, min of row maxima) (the anti-diagonal after sorting rows and columns).
float Median9(float v[9])
{
    float m0 = Median3(v[0], v[1], v[2]);
    float m1 = Median3(v[3], v[4], v[5]);
    float m2 = Median3(v[6], v[7], v[8]);
    float lo0 = min(min(v[0], v[1]), v[2]), lo1 = min(min(v[3], v[4]), v[5]), lo2 = min(min(v[6], v[7]), v[8]);
    float hi0 = max(max(v[0], v[1]), v[2]), hi1 = max(max(v[3], v[4]), v[5]), hi2 = max(max(v[6], v[7]), v[8]);
    return Median3(max(max(lo0, lo1), lo2), Median3(m0, m1, m2), min(min(hi0, hi1), hi2));
}

[numthreads(64, 1, 1)]
void CSSearchRefine(uint3 gid : SV_GroupID, uint tid : SV_GroupIndex)
{
    // Predictors: parent vectors of the 3x3 neighbourhood (scaled to this level) + zero.
    if (tid < 9) {
        const int2 p = clamp(int2(gid.xy / 2) + int2(tid % 3, tid / 3) - 1, int2(0, 0), int2(ParentSize) - 1);
        gsPred[tid] = TexField.Load(int3(p, 0)).xy * 2.0;
    }
    if (tid == 9) gsPred[9] = float2(0, 0);
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0) {
        float xs[9], ys[9];
        [unroll] for (uint i = 0; i < 9; ++i) { xs[i] = gsPred[i].x; ys[i] = gsPred[i].y; }
        gsMedian = float2(Median9(xs), Median9(ys));
    }
    GroupMemoryBarrierWithGroupSync();
    const float2 med = gsMedian;

    // Stage 1: each predictor +-1 pixel (90 candidates), plus an optional full search that
    // catches small fast objects the coarser level could not see.
    const uint r = (uint)Radius;
    const uint d = 2 * r + 1;
    const uint count = 90 + (r > 0 ? d * d : 0);
    float best = 1e9, bestSad = 1e9;
    float2 bestV = 0;
    for (uint c = tid; c < count; c += 64) {
        float2 v;
        if (c < 90) {
            v = gsPred[c / 9] + float2(int(c % 3) - 1, int((c % 9) / 3) - 1);
        } else {
            const uint k = c - 90;
            v = float2(float(k % d) - float(r), float(k / d) - float(r));
        }
        const float sad = BlockSad(gid.xy, v);
        const float cost = sad + Lambda * (abs(v.x - med.x) + abs(v.y - med.y));
        if (cost < best) { best = cost; bestSad = sad; bestV = v; }
    }
    gsCost[tid] = best;
    gsVec[tid] = bestV;
    gsSad[tid] = bestSad;
    ReduceMin(tid);
    const float2 center = gsVec[0];
    const float centerCost = gsCost[0];
    const float centerSad = gsSad[0];
    GroupMemoryBarrierWithGroupSync();

    // Stage 2: half-pixel refinement around the winner.
    best = 1e9;
    bestSad = 1e9;
    bestV = center;
    if (tid < 9) {
        if (tid == 4) {
            best = centerCost;
            bestSad = centerSad;
        } else {
            const float2 v = center + float2(int(tid % 3) - 1, int(tid / 3) - 1) * 0.5;
            const float sad = BlockSad(gid.xy, v);
            best = sad + Lambda * (abs(v.x - med.x) + abs(v.y - med.y));
            bestSad = sad;
            bestV = v;
        }
    }
    gsCost[tid] = best;
    gsVec[tid] = bestV;
    gsSad[tid] = bestSad;
    ReduceMin(tid);
    if (tid == 0) OutField[gid.xy] = float4(gsVec[0], gsSad[0], 0);
}

// ---------------------------------------------------------------------------------------------
// 3. Smoothing + scene cut statistics

[numthreads(8, 8, 1)]
void CSSmooth(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= GridSize)) return;
    float xs[9], ys[9];
    [unroll] for (uint i = 0; i < 9; ++i) {
        const int2 p = clamp(int2(id.xy) + int2(i % 3, i / 3) - 1, int2(0, 0), int2(GridSize) - 1);
        const float2 v = TexField.Load(int3(p, 0)).xy;
        xs[i] = v.x;
        ys[i] = v.y;
    }
    const float4 own = TexField.Load(int3(id.xy, 0));
    OutField[id.xy] = float4(Median9(xs), Median9(ys), own.z, 0);
    if (own.z > BadCost) Counter.InterlockedAdd(0, 1);
}

// ---------------------------------------------------------------------------------------------
// 4. Per-pixel vector selection (half resolution)

float PatchError(float2 q, float2 v)
{
    const float2 h = v * 0.5;
    float sum = 0.0;
    [unroll] for (int y = -1; y <= 1; ++y) {
        [unroll] for (int x = -1; x <= 1; ++x) {
            const float2 p = q + float2(x, y);
            sum += abs(LumaA.SampleLevel(Linear, (p - h) * InvSrcSize, 0) - LumaB.SampleLevel(Linear, (p + h) * InvSrcSize, 0));
        }
    }
    return sum * (1.0 / 9.0);
}

[numthreads(8, 8, 1)]
void CSDense(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= OutSize)) return;
    const float2 q = float2(id.xy) + 0.5;
    const float2 g = q / 8.0 - 0.5; // continuous grid coordinates (block centres at integers)
    const int2 b0 = int2(floor(g));
    const float2 f = g - float2(b0);
    const int2 maxG = int2(GridSize) - 1;
    const float2 v00 = TexField.Load(int3(clamp(b0, int2(0, 0), maxG), 0)).xy;
    const float2 v10 = TexField.Load(int3(clamp(b0 + int2(1, 0), int2(0, 0), maxG), 0)).xy;
    const float2 v01 = TexField.Load(int3(clamp(b0 + int2(0, 1), int2(0, 0), maxG), 0)).xy;
    const float2 v11 = TexField.Load(int3(clamp(b0 + int2(1, 1), int2(0, 0), maxG), 0)).xy;
    const float2 vb = lerp(lerp(v00, v10, f.x), lerp(v01, v11, f.x), f.y);

    // The smooth blend wins ties; the zero vector must be clearly better (static HUD).
    float2 bestV = vb;
    float best = PatchError(q, vb) - 0.002;
    float e;
    e = PatchError(q, v00); if (e < best) { best = e; bestV = v00; }
    e = PatchError(q, v10); if (e < best) { best = e; bestV = v10; }
    e = PatchError(q, v01); if (e < best) { best = e; bestV = v01; }
    e = PatchError(q, v11); if (e < best) { best = e; bestV = v11; }
    e = PatchError(q, float2(0, 0)) + 0.004; if (e < best) { best = e; bestV = float2(0, 0); }
    OutField[id.xy] = float4(bestV, max(best, 0.0), 0);
}

// ---------------------------------------------------------------------------------------------
// 5. Final picture (full resolution)

// A spot that did not change at all between A and B (a HUD, a logo...), checked at half
// resolution over its neighbourhood. When a moving pixel's sample lands on such a spot, that
// sample is the overlay, not the scene behind it: the other sample is used. (A flat moving
// area can look unchanged too; dropping one of its two samples is harmless.)
bool IsStatic(float2 fullPos)
{
    const float2 q = fullPos * 0.5;
    const float2 inv = 1.0 / float2(OutSize / 2);
    float diff = 0.0;
    [unroll] for (int y = -1; y <= 1; ++y) {
        [unroll] for (int x = -1; x <= 1; ++x) {
            const float2 uv = (q + float2(x, y)) * inv;
            diff = max(diff, abs(LumaA.SampleLevel(Linear, uv, 0) - LumaB.SampleLevel(Linear, uv, 0)));
        }
    }
    return diff < 0.004;
}

[numthreads(8, 8, 1)]
void CSInterpolate(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= OutSize)) return;
    const float2 x = float2(id.xy) + 0.5;
    const float2 uv = x * InvSrcSize;
    if ((float)CounterIn.Load(0) > CutBlocks) {
        OutColor[id.xy] = float4(TexB.SampleLevel(Linear, uv, 0).rgb, 1); // scene cut: no blending
        return;
    }
    const float4 field = TexField.Load(int3(id.xy / 2, 0));
    const float2 h = field.xy; // half of the full-resolution vector (field is in half-res pixels)
    const float2 pa = x - h, pb = x + h;
    const float3 a = TexA.SampleLevel(Linear, pa * InvSrcSize, 0).rgb;
    const float3 b = TexB.SampleLevel(Linear, pb * InvSrcSize, 0).rgb;
    // Which of the two samples can be trusted? Not one fetched outside the picture (content
    // entering the screen), nor one landing on a static element (HUD) while this pixel moves.
    float wa = 1.0, wb = 1.0;
    if (any(pa < 0.0) || any(pa > SrcSize)) wa = 0.0;
    if (any(pb < 0.0) || any(pb > SrcSize)) wb = 0.0;
    if (dot(h, h) > 1.0) {
        if (IsStatic(pa)) wa = 0.0;
        if (IsStatic(pb)) wb = 0.0;
    }
    if (wa + wb == 0.0) { wa = 1.0; wb = 1.0; }
    const float3 warped = (a * wa + b * wb) / (wa + wb);
    const float3 fade = (TexA.SampleLevel(Linear, uv, 0).rgb + TexB.SampleLevel(Linear, uv, 0).rgb) * 0.5;
    const float w = smoothstep(FadeLo, FadeHi, field.z);
    OutColor[id.xy] = float4(lerp(warped, fade, w), 1);
}
