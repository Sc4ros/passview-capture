#pragma once

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

namespace pv {

// What PassView reads in a JPEG's headers: the quantization tables ("Nettoyer la compression" needs the
// card's own steps) and where the entropy-coded data and the restart markers are (strip decoding).
struct JpegInfo {
    int width = 0, height = 0;
    int components = 0;          // 1 (grayscale) or 3 (Y, Cb, Cr)
    int hSamp[3]{}, vSamp[3]{};  // sampling factors
    int quantSel[3]{};           // quantization table of each component
    uint16_t quant[4][64]{};     // natural order (index = vertical frequency * 8 + horizontal)
    bool quantPresent[4]{};
    bool sequential = false;     // baseline or extended sequential, Huffman coded (not progressive)
    int restartInterval = 0;     // MCUs per restart interval, 0 = no restart markers
    int componentId[3]{};        // as numbered by the frame header
    // Huffman tables as the JPEG defines them (class 0 = DC, 1 = AC; up to 4 of each):
    // huffBits[n] = number of codes of length n (1..16), then the symbols in code order.
    uint8_t huffBits[2][4][17]{};
    uint8_t huffVals[2][4][256]{};
    bool huffPresent[2][4]{};
    int dcSel[3]{}, acSel[3]{};  // Huffman tables of each component in the (first) scan
    bool scanBaseline = false;   // the scan holds every component, all 64 coefficients, no refinement
    size_t sofHeightOffset = 0;  // byte offset of the frame header's height field
    size_t scanStart = 0;        // first entropy-coded byte (just after the scan header)

    // Quantization steps of component c (0 = Y, 1 = Cb, 2 = Cr), natural order. False if missing.
    bool QuantOf(int c, float steps[64]) const;
};

// Reads the headers up to the first scan. False if this is not a JPEG PassView understands.
bool ParseJpegInfo(const uint8_t* data, size_t size, JpegInfo& info);

// Decodes one JPEG to planar YCbCr (as tj3DecompressToYUVPlanes8) on several threads at once.
// Capture cards put a restart marker every few MCUs, and the image's data restarts from scratch at
// each one: a band of whole MCU rows is then a JPEG of its own (the original headers with the band's
// height, its markers renumbered from RST0 when the band starts on a multiple of 8 intervals). Each
// band is decoded by its own libjpeg-turbo instance straight into its rows of the planes, so the
// result is byte for byte the one-thread decode. Without usable restart markers it decodes in one go.
class JpegStripDecoder {
public:
    explicit JpegStripDecoder(int threads); // threads including the caller's, 1..8
    ~JpegStripDecoder();
    JpegStripDecoder(const JpegStripDecoder&) = delete;
    JpegStripDecoder& operator=(const JpegStripDecoder&) = delete;

    // planes/strides: as tj3DecompressToYUVPlanes8 for the whole picture (subsamp: TJSAMP_*).
    // scale: 1, or 8 for one value per 8x8 block (libjpeg-turbo then only uses each block's DC
    // coefficient: each value is its block's mean, and the planes are 8 times smaller each way).
    // Returns 0 = decoded, 1 = decoded with a warning (still usable), -1 = failed.
    int Decode(const uint8_t* data, size_t size, const JpegInfo& info, int subsamp, uint8_t* const planes[3],
        const int strides[3], int scale = 1);

    int LastStrips() const { return lastStrips_; } // strips used by the last Decode (1 = one go)
    // Runs fn(part, parts) once per thread (the caller's included), all at once; returns when all are done.
    void RunOnAll(const std::function<void(int part, int parts)>& fn);
    const char* LastError() const { return lastError_; }

private:
    struct Strip {
        std::vector<uint8_t> jpeg; // standalone JPEG of the band
        uint8_t* planes[3]{};
        int result = -1;
    };
    struct Worker {
        std::thread thread;
        HANDLE start = nullptr, done = nullptr;
        void* tj = nullptr;
        Strip* job = nullptr;
        const std::function<void(int, int)>* fn = nullptr; // RunOnAll's work instead of a strip
        int part = 0, parts = 1;
    };

    int DecodeOne(void* tj, const uint8_t* data, size_t size, uint8_t* const planes[3], const int strides[3]);
    bool Split(const uint8_t* data, size_t size, const JpegInfo& info, int subsamp, uint8_t* const planes[3],
        const int strides[3]);
    void WorkerLoop(Worker& w);

    void* tj_ = nullptr; // the caller's instance
    std::vector<Worker> workers_;
    std::vector<Strip> strips_;
    const int* strides_ = nullptr;
    std::atomic<bool> stop_{false};
    int scale_ = 1;
    int lastStrips_ = 0;
    const char* lastError_ = "";
};

} // namespace pv
