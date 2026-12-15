#include "pipeline/JpegGpu.h"

#include <algorithm>
#include <cstring>

namespace pv {

namespace {

// libjpeg's jpeg_make_d_derived_tbl, packed for the shader. False for an invalid table.
bool PackTable(const uint8_t bits[17], const uint8_t vals[256], bool dc, uint32_t* slot)
{
    uint8_t size[257]{};
    uint32_t code[257]{};
    int p = 0;
    for (int l = 1; l <= 16; ++l) {
        for (int i = 0; i < bits[l]; ++i) {
            if (p >= 256) return false;
            size[p++] = static_cast<uint8_t>(l);
        }
    }
    const int count = p;
    size[count] = 0;
    uint32_t c = 0;
    int si = size[0];
    p = 0;
    while (size[p]) {
        while (size[p] == si) code[p++] = c++;
        if (c >= (1u << si)) return false; // more codes than this length allows
        c <<= 1;
        ++si;
    }
    std::memset(slot, 0, kHuffSlot * sizeof(uint32_t));
    uint32_t* look = slot;
    int32_t* maxcode = reinterpret_cast<int32_t*>(slot + 512);
    int32_t* valoff = reinterpret_cast<int32_t*>(slot + 529);
    uint32_t* sym = slot + 546;
    p = 0;
    for (int l = 1; l <= 16; ++l) {
        if (bits[l]) {
            valoff[l] = p - static_cast<int32_t>(code[p]);
            p += bits[l];
            maxcode[l] = static_cast<int32_t>(code[p - 1]);
        } else {
            maxcode[l] = -1;
        }
    }
    maxcode[0] = -1;
    p = 0;
    for (int l = 1; l <= static_cast<int>(kHuffLookBits); ++l) {
        for (int i = 0; i < bits[l]; ++i, ++p) {
            uint32_t lb = code[p] << (kHuffLookBits - l);
            for (int k = 1 << (kHuffLookBits - l); k > 0; --k) look[lb++] = (uint32_t(l) << 8) | vals[p];
        }
    }
    for (int i = 0; i < count; ++i) {
        if (dc && vals[i] > 15) return false;
        sym[i] = vals[i];
    }
    return true;
}

} // namespace

namespace {

struct BitReader {
    const uint8_t* d;
    uint32_t pos, end;
    uint64_t buf = 0; // bits to read, most significant first
    int cnt = 0;
    void Fill()
    {
        while (cnt <= 56) {
            uint32_t v = 0;
            if (pos < end) {
                v = d[pos++];
                if (v == 0xFF) {
                    if (pos < end && d[pos] == 0) ++pos;
                    else { v = 0; pos = end; }
                }
            }
            buf |= uint64_t{v} << (56 - cnt);
            cnt += 8;
        }
    }
    uint32_t Get(int n)
    {
        if (cnt < n) Fill();
        const uint32_t v = static_cast<uint32_t>(buf >> (64 - n));
        buf <<= n;
        cnt -= n;
        return v;
    }
    void Skip(int n)
    {
        if (cnt < n) Fill();
        buf <<= n;
        cnt -= n;
    }
    uint32_t Symbol(const uint32_t* t)
    {
        if (cnt < 16) Fill();
        const uint32_t look = t[buf >> (64 - kHuffLookBits)];
        if (look >> 8) {
            Skip(static_cast<int>(look >> 8));
            return look & 0xFF;
        }
        const int32_t* maxcode = reinterpret_cast<const int32_t*>(t + 512);
        const int32_t* valoff = reinterpret_cast<const int32_t*>(t + 529);
        int len = 10;
        int32_t code = static_cast<int32_t>(buf >> (64 - 10));
        while (len <= 16 && code > maxcode[len]) {
            ++len;
            code = static_cast<int32_t>(buf >> (64 - len));
        }
        if (len > 16) {
            Skip(1);
            return 0;
        }
        Skip(len);
        return t[546 + static_cast<uint32_t>(code + valoff[len])];
    }
};

int Extend(uint32_t v, int s)
{
    return v < (1u << (s - 1)) ? static_cast<int>(v) - (1 << s) + 1 : static_cast<int>(v);
}

} // namespace

void LumaBlockMeans(const JpegGpuJob& job, uint32_t first, uint32_t last, uint8_t* means)
{
    const uint32_t* dcT[3]{};
    const uint32_t* acT[3]{};
    for (int c = 0; c < job.components; ++c) {
        dcT[c] = &job.huff[size_t(job.dcSel[c]) * kHuffSlot];
        acT[c] = &job.huff[size_t(4 + job.acSel[c]) * kHuffSlot];
    }
    const int hs = job.hSamp[0], vs = job.vSamp[0], lumaBlocks = hs * vs;
    const int q0 = job.quant[0][0];
    const int64_t total = int64_t{job.mcusPerRow} * job.mcuRows;
    const uint32_t intervals = static_cast<uint32_t>(job.intervals.size() / 2);
    last = std::min(last, intervals);
    for (uint32_t i = first; i < last; ++i) {
        BitReader br{job.data.data(), job.intervals[2 * i], job.intervals[2 * i + 1]};
        int pred = 0;
        for (int k = 0; k < job.restartInterval; ++k) {
            const int64_t mcu = int64_t{i} * job.restartInterval + k;
            if (mcu >= total) break;
            const int mx = static_cast<int>(mcu % job.mcusPerRow), my = static_cast<int>(mcu / job.mcusPerRow);
            for (int b = 0; b < lumaBlocks; ++b) {
                const int s = static_cast<int>(br.Symbol(dcT[0]));
                if (s) pred += Extend(br.Get(s), s);
                // jpeg_idct_1x1: DESCALE(dc * q, 3), then the post-IDCT range limit.
                const int v = ((pred * q0 + 4) >> 3) & 1023;
                const int mean = v < 128 ? v + 128 : v < 512 ? 255 : v < 896 ? 0 : v - 896;
                means[size_t(my * vs + b / hs) * size_t(job.blocksW[0]) + size_t(mx * hs + b % hs)] = static_cast<uint8_t>(mean);
                const bool more = b + 1 < lumaBlocks || k + 1 < job.restartInterval;
                if (!more) break; // the rest of this interval is not needed
                for (int z = 1; z < 64;) { // skip the AC coefficients
                    const uint32_t rs = br.Symbol(acT[0]);
                    const int r = static_cast<int>(rs >> 4), sz = static_cast<int>(rs & 15);
                    if (sz) {
                        z += r + 1;
                        br.Skip(sz);
                    } else if (r == 15) {
                        z += 16;
                    } else {
                        break;
                    }
                }
            }
            if (k + 1 >= job.restartInterval) break;
            for (int c = 1; c < job.components; ++c) { // chroma blocks of this MCU: read and dropped
                const int s = static_cast<int>(br.Symbol(dcT[c]));
                if (s) br.Skip(s);
                for (int z = 1; z < 64;) {
                    const uint32_t rs = br.Symbol(acT[c]);
                    const int r = static_cast<int>(rs >> 4), sz = static_cast<int>(rs & 15);
                    if (sz) {
                        z += r + 1;
                        br.Skip(sz);
                    } else if (r == 15) {
                        z += 16;
                    } else {
                        break;
                    }
                }
            }
        }
    }
}

bool PrepareJpegGpu(const uint8_t* d, size_t n, const JpegInfo& info, JpegGpuJob& job)
{
    if (!info.sequential || !info.scanBaseline || info.restartInterval <= 0 || info.scanStart == 0 ||
        info.scanStart >= n || (info.components != 1 && info.components != 3)) {
        return false;
    }
    job.width = info.width;
    job.height = info.height;
    job.components = info.components;

    int hMax = 1, vMax = 1;
    for (int c = 0; c < info.components; ++c) {
        job.hSamp[c] = info.components == 1 ? 1 : info.hSamp[c];
        job.vSamp[c] = info.components == 1 ? 1 : info.vSamp[c];
        if (job.hSamp[c] > 2 || job.vSamp[c] > 2) return false;
        hMax = std::max(hMax, job.hSamp[c]);
        vMax = std::max(vMax, job.vSamp[c]);
    }
    if (info.components == 3 && (job.hSamp[1] != 1 || job.vSamp[1] != 1 || job.hSamp[2] != 1 || job.vSamp[2] != 1))
        return false; // only Y can be at a higher rate (4:4:4, 4:2:2, 4:4:0, 4:2:0)
    job.mcusPerRow = (info.width + 8 * hMax - 1) / (8 * hMax);
    job.mcuRows = (info.height + 8 * vMax - 1) / (8 * vMax);
    job.restartInterval = info.restartInterval;
    uint32_t base = 0;
    for (int c = 0; c < info.components; ++c) {
        job.blocksW[c] = job.mcusPerRow * job.hSamp[c];
        job.blocksH[c] = job.mcuRows * job.vSamp[c];
        job.blockBase[c] = base;
        base += uint32_t(job.blocksW[c]) * uint32_t(job.blocksH[c]);
        const int q = info.quantSel[c];
        if (!info.quantPresent[q]) return false;
        std::memcpy(job.quant[c], info.quant[q], sizeof job.quant[c]);
        job.dcSel[c] = info.dcSel[c];
        job.acSel[c] = info.acSel[c];
        if (!info.huffPresent[0][job.dcSel[c]] || !info.huffPresent[1][job.acSel[c]]) return false;
    }
    job.blockCount = base;

    job.huff.assign(8 * kHuffSlot, 0);
    for (int cls = 0; cls < 2; ++cls) {
        for (int t = 0; t < 4; ++t) {
            if (info.huffPresent[cls][t] &&
                !PackTable(info.huffBits[cls][t], info.huffVals[cls][t], cls == 0, &job.huff[size_t(cls * 4 + t) * kHuffSlot]))
                return false;
        }
    }

    // Where each restart interval begins and ends. The markers must come in order (RST0..RST7, again and
    // again), one fewer than intervals: anything else is damaged data, left to libjpeg-turbo.
    const int64_t total = int64_t{job.mcusPerRow} * job.mcuRows;
    const int64_t expected = (total + job.restartInterval - 1) / job.restartInterval;
    // One GPU thread per interval: with few long intervals (a marker per MCU row) the GPU would be slower
    // than libjpeg-turbo's bands (10 ms instead of 0.7 for 68 intervals at 1080p).
    if (expected < kMinGpuIntervals) return false;
    job.intervals.clear();
    job.intervals.reserve(size_t(expected) * 2);
    const size_t start = info.scanStart;
    size_t pos = start, scanEnd = n;
    uint32_t begin = 0;
    int64_t marker = 0;
    while (pos + 1 < n) {
        const void* hit = std::memchr(d + pos, 0xFF, n - pos - 1);
        if (!hit) break;
        const size_t j = static_cast<size_t>(static_cast<const uint8_t*>(hit) - d);
        const uint8_t b = d[j + 1];
        if (b == 0x00) { // stuffed 0xFF inside the coded data
            pos = j + 2;
            continue;
        }
        if (b == 0xFF) { // fill byte
            pos = j + 1;
            continue;
        }
        if (b >= 0xD0 && b <= 0xD7) {
            if (b != 0xD0 + static_cast<int>(marker % 8) || marker + 1 >= expected) return false;
            job.intervals.push_back(begin);
            job.intervals.push_back(static_cast<uint32_t>(j - start));
            begin = static_cast<uint32_t>(j + 2 - start);
            ++marker;
            pos = j + 2;
            continue;
        }
        scanEnd = j; // end of image (or any other marker)
        break;
    }
    if (marker + 1 != expected) return false;
    job.intervals.push_back(begin);
    job.intervals.push_back(static_cast<uint32_t>(scanEnd - start));

    const size_t bytes = scanEnd - start;
    job.data.resize((bytes + 3) & ~size_t{3});
    std::memcpy(job.data.data(), d + start, bytes);
    std::fill(job.data.begin() + static_cast<std::ptrdiff_t>(bytes), job.data.end(), uint8_t{0});
    return true;
}

} // namespace pv
