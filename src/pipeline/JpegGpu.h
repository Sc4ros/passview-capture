#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "pipeline/JpegStrips.h"

namespace pv {

// Decoding a capture card's JPEG on the GPU (Renderer + JpegDecode.hlsl).
// Cards put a restart marker every few MCUs: the coded data starts from scratch at each one, so every
// restart interval can be decoded by its own GPU thread. The CPU only finds where each interval starts
// (a memchr over the coded bytes) and packs the Huffman tables; the GPU then decodes the Huffman codes
// and runs libjpeg-turbo's own integer inverse DCT (jidctint.c), so its planes are byte for byte those
// of tj3DecompressToYUVPlanes8. JPEGs that do not fit (no restart markers, progressive, 12-bit, damaged
// marker sequence) are decoded on the CPU as before.

// Huffman tables as the shader reads them: 8 slots (class * 4 + table), kHuffSlot uints each.
//   [0, 512)    9-bit lookahead: (code length << 8) | symbol, 0 when the code is longer than 9 bits
//   [512, 529)  maxcode[length], -1 when no code has that length (as int)
//   [529, 546)  valoffset[length]: index of a code's symbol = code + valoffset[length]
//   [546, 802)  symbols
constexpr uint32_t kHuffSlot = 802;
constexpr uint32_t kHuffLookBits = 9;
// Fewer restart intervals than this: decoded on the CPU (cards with a marker every MCU have 16200 at
// 1080p 4:2:2, 8160 in 4:2:0).
constexpr int64_t kMinGpuIntervals = 1024;

struct JpegGpuJob {
    std::vector<uint8_t> data;       // the scan's coded bytes, padded with zeros to a multiple of 4
    std::vector<uint32_t> intervals; // byte offsets in data: begin, end of each restart interval
    std::vector<uint32_t> huff;      // 8 * kHuffSlot
    int width = 0, height = 0;
    int components = 0;              // 1 or 3
    int hSamp[3]{}, vSamp[3]{};      // in the MCU (1 x 1 for a one-component scan)
    int dcSel[3]{}, acSel[3]{};
    int mcusPerRow = 0, mcuRows = 0, restartInterval = 0;
    int blocksW[3]{}, blocksH[3]{};  // block grid of each component (whole MCUs)
    uint32_t blockBase[3]{};         // first block of each component in the coefficient buffer
    uint32_t blockCount = 0;
    uint16_t quant[3][64]{};         // natural order
};

// Fills job for data (a whole JPEG, already parsed into info). False when this JPEG must be decoded on
// the CPU; job is then left in an unspecified state.
bool PrepareJpegGpu(const uint8_t* data, size_t size, const JpegInfo& info, JpegGpuJob& job);

// The mean of every 8x8 luma block of a prepared job, as libjpeg-turbo's 1/8 size decode gives it (DC
// coefficient only, its rounding and range limit), into means (blocksW[0] x blocksH[0], row by row).
// Only the luma blocks' Huffman codes are read, and only up to the last luma DC of each MCU: a fraction
// of a full decode. Intervals [first, last) only, so that several threads can share a picture.
void LumaBlockMeans(const JpegGpuJob& job, uint32_t first, uint32_t last, uint8_t* means);

} // namespace pv
