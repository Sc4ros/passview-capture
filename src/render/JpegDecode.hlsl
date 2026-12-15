// Decoding a capture card's JPEG on the GPU (see pipeline/JpegGpu.h).
//
// CSJpegHuffman: one thread per restart interval. The interval's coded bytes are read bit by bit
//   (0xFF 0x00 = one 0xFF byte), each block's Huffman codes are decoded with libjpeg's tables (9-bit
//   lookahead, then code length by code length) and its 64 coefficients, still quantized, are written
//   to the coefficient buffer (two int16 per uint, natural order). The DC prediction restarts at 0 at
//   each interval, as the standard says.
// CSJpegIdct: libjpeg-turbo's jidctint.c (jpeg_idct_islow), the "accurate integer" inverse DCT that
//   TurboJPEG uses by default, with its own rounding and its own clamping table: each output byte is
//   the one libjpeg-turbo gives. One group = 8 blocks of one component, 8 threads per block (a column,
//   then a row each).

cbuffer JpegParams : register(b0)
{
    uint gIntervals;     // number of restart intervals
    uint gRestart;       // MCUs per interval
    uint gMcusPerRow;
    uint gTotalMcus;
    uint gComponents;    // 1 or 3
    uint3 gPad0;
    uint4 gSamp[3];      // x = h, y = v sampling in the MCU, z = DC table slot, w = AC table slot
    uint4 gBlocks[3];    // x = blocks per row, y = block rows, z = first block in the coefficient buffer
    // CSJpegIdct only:
    uint gComp;          // component of this dispatch
    uint2 gPlaneSize;    // plane width, height in pixels
    uint gPad1;
    uint4 gQuant[16];    // that component's 64 steps, natural order
};

ByteAddressBuffer gData : register(t0);            // coded bytes of the scan
StructuredBuffer<uint2> gIntervalRange : register(t1); // begin, end byte of each interval
StructuredBuffer<uint> gHuff : register(t2);        // 8 tables (JpegGpu.h)
RWByteAddressBuffer gCoef : register(u0);           // 64 int16 per block (128 bytes)

static const uint kSlot = 802;
static const uint kZigzag[64] = {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41,
    34, 27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45,
    38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

struct Bits {
    uint pos, end; // next byte, end of the interval
    uint buf;      // bits still to read, most significant first
    uint cnt;      // how many
};

uint ByteAt(uint p)
{
    return (gData.Load(p & ~3u) >> ((p & 3u) * 8u)) & 0xFFu;
}

// Tops the buffer up to more than 24 bits. Past the interval's end (or at a marker) it feeds zeros, as
// libjpeg does.
void Fill(inout Bits b)
{
    [loop] while (b.cnt <= 24u) {
        uint v = 0;
        if (b.pos < b.end) {
            v = ByteAt(b.pos);
            b.pos++;
            if (v == 0xFFu) {
                if (b.pos < b.end && ByteAt(b.pos) == 0u) b.pos++;
                else { v = 0; b.pos = b.end; }
            }
        }
        b.buf |= v << (24u - b.cnt);
        b.cnt += 8u;
    }
}

uint GetBits(inout Bits b, uint n) // n in 1..16
{
    Fill(b);
    const uint v = b.buf >> (32u - n);
    b.buf <<= n;
    b.cnt -= n;
    return v;
}

// One Huffman symbol of table slot t. bad is set on a code that is in no table (damaged data).
uint DecodeSymbol(inout Bits b, uint t, inout bool bad)
{
    Fill(b);
    const uint base = t * kSlot;
    const uint look = gHuff[base + (b.buf >> (32u - 9u))];
    if (look >> 8) {
        const uint len = look >> 8;
        b.buf <<= len;
        b.cnt -= len;
        return look & 0xFFu;
    }
    uint len = 10;
    int code = int(b.buf >> 22);
    [loop] while (len <= 16u && code > asint(gHuff[base + 512u + len])) {
        len++;
        code = int(b.buf >> (32u - len));
    }
    if (len > 16u) { // libjpeg warns and goes on with symbol 0
        bad = true;
        b.buf <<= 1;
        b.cnt -= 1;
        return 0;
    }
    b.buf <<= len;
    b.cnt -= len;
    return gHuff[base + 546u + uint(code + asint(gHuff[base + 529u + len]))];
}

int Extend(uint v, uint s)
{
    return v < (1u << (s - 1u)) ? int(v) - int(1u << s) + 1 : int(v);
}

[numthreads(64, 1, 1)]
void CSJpegHuffman(uint3 id : SV_DispatchThreadID)
{
    const uint interval = id.x;
    if (interval >= gIntervals) return;
    const uint2 range = gIntervalRange[interval];
    Bits b;
    b.pos = range.x;
    b.end = range.y;
    b.buf = 0;
    b.cnt = 0;
    bool bad = false;
    int pred[3] = {0, 0, 0};
    uint packed[32];
    [loop] for (uint k = 0; k < gRestart; ++k) {
        const uint mcu = interval * gRestart + k;
        if (mcu >= gTotalMcus) break;
        const uint mx = mcu % gMcusPerRow, my = mcu / gMcusPerRow;
        [loop] for (uint c = 0; c < gComponents; ++c) {
            const uint4 sm = gSamp[c];
            [loop] for (uint v = 0; v < sm.y; ++v) {
                [loop] for (uint h = 0; h < sm.x; ++h) {
                    [unroll] for (uint i = 0; i < 32; ++i) packed[i] = 0;
                    // DC
                    const uint s = DecodeSymbol(b, sm.z, bad);
                    int dc = pred[c];
                    if (s) dc += Extend(GetBits(b, s), s);
                    pred[c] = dc;
                    packed[0] = uint(dc) & 0xFFFFu;
                    // AC
                    [loop] for (uint z = 1; z < 64u;) {
                        const uint rs = DecodeSymbol(b, sm.w, bad);
                        const uint r = rs >> 4, sz = rs & 15u;
                        if (sz) {
                            z += r;
                            // Damaged data can run past the last coefficient: libjpeg's natural order
                            // table then points at the last one, and the block ends after it.
                            const uint n = z > 63u ? 63u : kZigzag[z];
                            const int val = Extend(GetBits(b, sz), sz);
                            const uint sh = (n & 1u) * 16u;
                            packed[n >> 1] = (packed[n >> 1] & ~(0xFFFFu << sh)) | ((uint(val) & 0xFFFFu) << sh);
                            z++;
                        } else if (r == 15u) {
                            z += 16u;
                        } else {
                            break;
                        }
                    }
                    const uint bx = mx * sm.x + h, by = my * sm.y + v;
                    const uint4 bl = gBlocks[c];
                    const uint addr = (bl.z + by * bl.x + bx) * 128u;
                    [unroll] for (uint q = 0; q < 8; ++q)
                        gCoef.Store4(addr + q * 16u, uint4(packed[q * 4], packed[q * 4 + 1], packed[q * 4 + 2], packed[q * 4 + 3]));
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------------
// Inverse DCT, as jidctint.c (CONST_BITS 13, PASS1_BITS 2, 32-bit arithmetic).

ByteAddressBuffer gCoefIn : register(t0);
RWTexture2D<unorm float> gPlane : register(u0);

groupshared int gsWork[8][64];

static const int FIX_0_298631336 = 2446;
static const int FIX_0_390180644 = 3196;
static const int FIX_0_541196100 = 4433;
static const int FIX_0_765366865 = 6270;
static const int FIX_0_899976223 = 7373;
static const int FIX_1_175875602 = 9633;
static const int FIX_1_501321110 = 12299;
static const int FIX_1_847759065 = 15137;
static const int FIX_1_961570560 = 16069;
static const int FIX_2_053119869 = 16819;
static const int FIX_2_562915447 = 20995;
static const int FIX_3_072711026 = 25172;

int Descale(int x, int n)
{
    return (x + (1 << (n - 1))) >> n;
}

uint StepOf(uint n)
{
    return gQuant[n >> 2][n & 3u];
}

int CoefOf(uint block, uint n)
{
    const uint w = gCoefIn.Load(block * 128u + (n >> 1) * 4u);
    const int v = int((n & 1u) ? (w >> 16) : (w & 0xFFFFu));
    return (v << 16) >> 16; // sign-extend
}

// Even and odd halves of the 8-point transform shared by both passes. in0..in7 are the inputs in
// frequency order; out receives tmp10 + tmp3, tmp11 + tmp2, ..., in jidctint's output order.
void Idct8(int in0, int in1, int in2, int in3, int in4, int in5, int in6, int in7, int shift, out int o[8])
{
    // Even part
    int z2 = in2, z3 = in6;
    int z1 = (z2 + z3) * FIX_0_541196100;
    int tmp2 = z1 + z3 * (-FIX_1_847759065);
    int tmp3 = z1 + z2 * FIX_0_765366865;
    int tmp0 = (in0 + in4) << 13;
    int tmp1 = (in0 - in4) << 13;
    const int tmp10 = tmp0 + tmp3, tmp13 = tmp0 - tmp3, tmp11 = tmp1 + tmp2, tmp12 = tmp1 - tmp2;
    // Odd part
    tmp0 = in7;
    tmp1 = in5;
    tmp2 = in3;
    tmp3 = in1;
    z1 = tmp0 + tmp3;
    z2 = tmp1 + tmp2;
    z3 = tmp0 + tmp2;
    int z4 = tmp1 + tmp3;
    const int z5 = (z3 + z4) * FIX_1_175875602;
    tmp0 = tmp0 * FIX_0_298631336;
    tmp1 = tmp1 * FIX_2_053119869;
    tmp2 = tmp2 * FIX_3_072711026;
    tmp3 = tmp3 * FIX_1_501321110;
    z1 = z1 * (-FIX_0_899976223);
    z2 = z2 * (-FIX_2_562915447);
    z3 = z3 * (-FIX_1_961570560);
    z4 = z4 * (-FIX_0_390180644);
    z3 += z5;
    z4 += z5;
    tmp0 += z1 + z3;
    tmp1 += z2 + z4;
    tmp2 += z2 + z3;
    tmp3 += z1 + z4;
    o[0] = Descale(tmp10 + tmp3, shift);
    o[7] = Descale(tmp10 - tmp3, shift);
    o[1] = Descale(tmp11 + tmp2, shift);
    o[6] = Descale(tmp11 - tmp2, shift);
    o[2] = Descale(tmp12 + tmp1, shift);
    o[5] = Descale(tmp12 - tmp1, shift);
    o[3] = Descale(tmp13 + tmp0, shift);
    o[4] = Descale(tmp13 - tmp0, shift);
}

// libjpeg's post-IDCT range limit: x & 1023, then 0..127 -> 128..255, 128..511 -> 255, 512..895 -> 0,
// 896..1023 -> 0..127 (values far out of range wrap, as libjpeg's table makes them).
uint RangeLimit(int v)
{
    const uint x = uint(v) & 1023u;
    if (x < 128u) return x + 128u;
    if (x < 512u) return 255u;
    if (x < 896u) return 0u;
    return x - 896u;
}

[numthreads(8, 8, 1)]
void CSJpegIdct(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID)
{
    const uint lane = tid.x, slot = tid.y;
    const uint4 bl = gBlocks[gComp];
    const uint local = gid.x * 8u + slot;           // block of this component
    const uint count = bl.x * bl.y;
    const bool live = local < count;
    const uint block = bl.z + min(local, count - 1u);

    // Pass 1: column `lane`, dequantized.
    int c[8];
    [unroll] for (uint k = 0; k < 8; ++k) {
        const uint n = k * 8u + lane;
        c[k] = CoefOf(block, n) * int(StepOf(n));
    }
    int o[8];
    Idct8(c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], 13 - 2, o);
    [unroll] for (uint r = 0; r < 8; ++r) gsWork[slot][r * 8u + lane] = o[r];
    GroupMemoryBarrierWithGroupSync();

    // Pass 2: row `lane`.
    int w[8];
    [unroll] for (uint q = 0; q < 8; ++q) w[q] = gsWork[slot][lane * 8u + q];
    Idct8(w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], 13 + 2 + 3, o);
    if (!live) return;
    const uint bx = local % bl.x, by = local / bl.x;
    const uint y = by * 8u + lane;
    if (y >= gPlaneSize.y) return;
    [unroll] for (uint x = 0; x < 8; ++x) {
        const uint px = bx * 8u + x;
        if (px < gPlaneSize.x) gPlane[uint2(px, y)] = float(RangeLimit(o[x])) / 255.0;
    }
}
