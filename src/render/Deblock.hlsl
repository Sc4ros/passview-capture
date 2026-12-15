// "Nettoyer la compression": removes the 8x8 squares and the ringing around edges that a capture card's
// JPEG (MJPEG) leaves, without moving away from what the card sent. Runs on one decoded plane (Y, Cb or Cr)
// at its own resolution, before the YCbCr → RGB conversion.
//
// Method: re-application of JPEG on shifted grids (Nosratinia, "Enhancement of JPEG-compressed images by
// re-application of JPEG", 2001; the idea behind FFmpeg's spp filter), then projection onto the
// quantization constraint set:
//  1. on 8 grids shifted by (0,0), (4,4), (0,4), (4,0), (2,2), (6,6), (6,2) and (2,6) pixels, each 8x8
//     block's DCT coefficients smaller than 0.4 x the card's quantization step are dropped: the block edges
//     and the ringing of the real grid are high-frequency noise on a shifted grid. The 8 results are averaged.
//  2. on the JPEG's own grid, each coefficient of that average is kept within half a quantization step of
//     the decoded one. The card rounded each coefficient to the nearest step, so the result is still a
//     picture that gives exactly the JPEG the card sent: no detail it kept can be erased.
// Measured through this shader with a card's own JPEG (its quantization tables, 4:2:2, a restart marker
// every MCU) of 13 pictures, 8 from games: 0.70 dB closer to the original on average (RGB), 0.38 dB at
// worst, never further. 4 grids gave 0.63 dB for 0.26 ms less; 16 would add about 0.04 dB; 0.4 x the step
// is the best threshold (0.3 to 0.8 tried); a second, Wiener pass and luma-guided colour planes were no
// better. 0.68 ms of GPU work for the 3 planes of a 1080p 4:2:2 picture (Radeon RX 9060 XT), about 1 ms
// inside PassView, where the GPU runs at lower clocks.
//
// One thread group cleans a 32x32 tile: it reads 48x48 pixels around it (mirrored at the picture's edges)
// once, runs the shifts one after the other on the 5x5 blocks that cover the tile, adds each result into
// the tile, and writes it once. Every 8-point transform uses the even/odd split (32 multiply-adds instead
// of 64); group-shared rows have an odd length so that the threads of a wave never share a memory bank.

Texture2D<float> planeIn : register(t0);    // decoded plane, R8_UNORM
RWTexture2D<float> planeOut : register(u0); // cleaned plane, R16_FLOAT, same size

cbuffer DeblockParams : register(b0)
{
    float4 quant[16]; // the plane's quantization table, natural order (index = vertical freq * 8 + horizontal)
    uint2 planeSize;
    float threshold;  // a coefficient below threshold x its step is dropped on the shifted grids
    float unused;
};

static const float kDct[64] = { // orthonormal DCT-II, kDct[u * 8 + k] = c(u) cos((2k + 1) u pi / 16)
     0.353553391,  0.353553391,  0.353553391,  0.353553391,  0.353553391,  0.353553391,  0.353553391,  0.353553391,
     0.490392640,  0.415734806,  0.277785117,  0.097545161, -0.097545161, -0.277785117, -0.415734806, -0.490392640,
     0.461939766,  0.191341716, -0.191341716, -0.461939766, -0.461939766, -0.191341716,  0.191341716,  0.461939766,
     0.415734806, -0.097545161, -0.490392640, -0.277785117,  0.277785117,  0.490392640,  0.097545161, -0.415734806,
     0.353553391, -0.353553391, -0.353553391,  0.353553391,  0.353553391, -0.353553391, -0.353553391,  0.353553391,
     0.277785117, -0.490392640,  0.097545161,  0.415734806, -0.415734806, -0.097545161,  0.490392640, -0.277785117,
     0.191341716, -0.461939766,  0.461939766, -0.191341716, -0.191341716,  0.461939766, -0.461939766,  0.191341716,
     0.097545161, -0.277785117,  0.415734806, -0.490392640,  0.490392640, -0.415734806,  0.277785117, -0.097545161,
};

static const uint kShifts = 8;
static const int2 kShift[kShifts] = {int2(0, 0), int2(4, 4), int2(0, 4), int2(4, 0), int2(2, 2), int2(6, 6), int2(6, 2), int2(2, 6)};

static const uint kInStride = 49;   // gIn: 48 rows of 48 pixels (tile origin - 8)
static const uint kWorkStride = 41; // gWork: 40 rows of 40 (one shift's 5x5 blocks), then 2 x 32 rows of 32
static const uint kAccStride = 33;  // gAcc: the tile, 32 rows of 32

groupshared float gIn[48 * kInStride];
groupshared float gWork[40 * kWorkStride]; // also holds the decoded blocks (32 rows of kAccStride) in step 2
groupshared float gAcc[32 * kAccStride];
groupshared float gStep[64];

int Mirror(int i, int n)
{
    i = i < 0 ? -i : i;
    i = i >= n ? 2 * n - 2 - i : i;
    return clamp(i, 0, n - 1);
}

void Dct8(inout float v[8])
{
    float s[4], d[4];
    [unroll] for (uint k = 0; k < 4; ++k) {
        s[k] = v[k] + v[7 - k];
        d[k] = v[k] - v[7 - k];
    }
    [unroll] for (uint u = 0; u < 8; u += 2) {
        float e = 0.0, o = 0.0;
        [unroll] for (uint k2 = 0; k2 < 4; ++k2) {
            e += kDct[u * 8 + k2] * s[k2];
            o += kDct[(u + 1) * 8 + k2] * d[k2];
        }
        v[u] = e;
        v[u + 1] = o;
    }
}

void Idct8(inout float v[8])
{
    float e[4], o[4];
    [unroll] for (uint k = 0; k < 4; ++k) {
        e[k] = 0.0;
        o[k] = 0.0;
        [unroll] for (uint u = 0; u < 8; u += 2) {
            e[k] += kDct[u * 8 + k] * v[u];
            o[k] += kDct[(u + 1) * 8 + k] * v[u + 1];
        }
    }
    [unroll] for (uint k2 = 0; k2 < 4; ++k2) {
        v[k2] = e[k2] + o[k2];
        v[7 - k2] = e[k2] - o[k2];
    }
}

[numthreads(16, 16, 1)]
void CSDeblock(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    const int2 size = int2(planeSize);
    const int2 tile = int2(gid.xy) * 32;

    uint i;
    for (i = gi; i < 48 * 48; i += 256) {
        const uint x = i % 48, y = i / 48;
        const int2 p = tile - 8 + int2(x, y);
        gIn[y * kInStride + x] = planeIn.Load(int3(Mirror(p.x, size.x), Mirror(p.y, size.y), 0)) * 255.0 - 128.0;
    }
    for (i = gi; i < 32 * kAccStride; i += 256) gAcc[i] = 0.0;
    if (gi < 64) gStep[gi] = quant[gi / 4][gi % 4];
    GroupMemoryBarrierWithGroupSync();

    // 1. The 8 shifted grids, one after the other: 40 rows x 5 blocks of 8 = 200 rows, then 200 columns.
    [loop] for (uint s = 0; s < kShifts; ++s) {
        const int2 d = kShift[s];
        if (gi < 200) { // row DCT (thread = one row of one block; neighbouring threads, neighbouring rows)
            const uint r = gi % 40, b = gi / 40;
            const uint src = (8 - d.y + r) * kInStride + 8 - d.x + 8 * b;
            float v[8];
            [unroll] for (uint k = 0; k < 8; ++k) v[k] = gIn[src + k];
            Dct8(v);
            [unroll] for (uint u = 0; u < 8; ++u) gWork[r * kWorkStride + 8 * b + u] = v[u];
        }
        GroupMemoryBarrierWithGroupSync();
        if (gi < 200) { // column DCT, drop the small coefficients, column inverse DCT
            const uint c = gi % 40, a = gi / 40;
            const uint u = c % 8; // horizontal frequency of this column
            const uint at = 8 * a * kWorkStride + c;
            float v[8];
            [unroll] for (uint k = 0; k < 8; ++k) v[k] = gWork[at + k * kWorkStride];
            Dct8(v);
            [unroll] for (uint f = 0; f < 8; ++f)
                if ((f != 0 || u != 0) && abs(v[f]) < threshold * gStep[f * 8 + u]) v[f] = 0.0;
            Idct8(v);
            [unroll] for (uint k2 = 0; k2 < 8; ++k2) gWork[at + k2 * kWorkStride] = v[k2];
        }
        GroupMemoryBarrierWithGroupSync();
        if (gi < 200) { // row inverse DCT, added into the tile's pixels it covers
            const uint r = gi % 40, b = gi / 40;
            float v[8];
            [unroll] for (uint k = 0; k < 8; ++k) v[k] = gWork[r * kWorkStride + 8 * b + k];
            Idct8(v);
            const int y = int(r) - d.y;  // tile row of this work row
            if (y >= 0 && y < 32) {
                [unroll] for (uint k2 = 0; k2 < 8; ++k2) {
                    const int x = int(8 * b + k2) - d.x;
                    if (x >= 0 && x < 32) gAcc[y * kAccStride + x] += v[k2];
                }
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }

    // 2. On the JPEG's grid (the tile holds 4x4 of its blocks): keep each coefficient of the average within
    //    half a step of the decoded picture's. Average: gAcc / 8 (transformed in place); decoded: gWork.
    {
        const bool decoded = gi >= 128;
        const uint r = gi % 32, b = (gi % 128) / 32;
        float v[8];
        [unroll] for (uint k = 0; k < 8; ++k)
            v[k] = decoded ? gIn[(8 + r) * kInStride + 8 + 8 * b + k] : gAcc[r * kAccStride + 8 * b + k] * (1.0 / kShifts);
        Dct8(v);
        [unroll] for (uint u = 0; u < 8; ++u) {
            if (decoded) gWork[r * kAccStride + 8 * b + u] = v[u];
            else gAcc[r * kAccStride + 8 * b + u] = v[u];
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi < 128) {
        const uint c = gi % 32, a = gi / 32;
        const uint u = c % 8;
        float va[8], vd[8];
        [unroll] for (uint k = 0; k < 8; ++k) {
            va[k] = gAcc[(8 * a + k) * kAccStride + c];
            vd[k] = gWork[(8 * a + k) * kAccStride + c];
        }
        Dct8(va);
        Dct8(vd);
        [unroll] for (uint f = 0; f < 8; ++f) {
            const float half = 0.5 * gStep[f * 8 + u];
            va[f] = clamp(va[f], vd[f] - half, vd[f] + half);
        }
        Idct8(va);
        [unroll] for (uint k2 = 0; k2 < 8; ++k2) gAcc[(8 * a + k2) * kAccStride + c] = va[k2];
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi < 128) {
        const uint r = gi % 32, b = gi / 32;
        float v[8];
        [unroll] for (uint k = 0; k < 8; ++k) v[k] = gAcc[r * kAccStride + 8 * b + k];
        Idct8(v);
        [unroll] for (uint k2 = 0; k2 < 8; ++k2) gAcc[r * kAccStride + 8 * b + k2] = v[k2];
    }
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint q = 0; q < 4; ++q) {
        const uint2 t = gtid.xy + uint2(q % 2, q / 2) * 16;
        const int2 p = tile + int2(t);
        if (all(p < size)) planeOut[p] = saturate((gAcc[t.y * kAccStride + t.x] + 128.0) / 255.0);
    }
}
