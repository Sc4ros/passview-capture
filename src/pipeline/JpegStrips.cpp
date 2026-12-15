#include "pipeline/JpegStrips.h"

#include <avrt.h>
#include <turbojpeg.h>

#include <algorithm>
#include <cstring>

#include "util/Threading.h"

namespace pv {

namespace {

// Position in the 8x8 block (natural order) of the k-th coefficient of a DQT table (zigzag order).
constexpr uint8_t kNatural[64] = {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59,
    52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

bool IsFrameMarker(uint8_t m)
{
    // SOF0..SOF15 except DHT (C4), JPG (C8) and DAC (CC)
    return m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC;
}

// A band is decoded only if it holds at least this many MCU rows (16 rows of 8 px = 128 px for 4:2:2).
constexpr int kMinRowsPerStrip = 16;

} // namespace

bool JpegInfo::QuantOf(int c, float steps[64]) const
{
    if (c < 0 || c >= components) return false;
    const int sel = quantSel[c];
    if (!quantPresent[sel]) return false;
    for (int i = 0; i < 64; ++i) steps[i] = quant[sel][i];
    return true;
}

bool ParseJpegInfo(const uint8_t* d, size_t n, JpegInfo& info)
{
    info = {};
    if (!d || n < 4 || d[0] != 0xFF || d[1] != 0xD8) return false;
    size_t i = 2;
    bool frame = false;
    while (i + 4 <= n) {
        if (d[i] != 0xFF) return false; // headers follow each other: anything else is broken
        const uint8_t m = d[i + 1];
        if (m == 0xFF) { // fill byte
            ++i;
            continue;
        }
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { // markers without a length
            i += 2;
            continue;
        }
        if (m == 0xD9) return false; // end of image before any scan
        const size_t len = (size_t{d[i + 2]} << 8) | d[i + 3];
        if (len < 2 || i + 2 + len > n) return false;
        const uint8_t* p = d + i + 4;
        const size_t plen = len - 2;
        if (m == 0xDB) { // quantization tables
            size_t j = 0;
            while (j < plen) {
                const int precision = p[j] >> 4, table = p[j] & 15;
                if (table > 3 || precision > 1) return false;
                const size_t need = 1 + 64 * (precision ? 2 : 1);
                if (j + need > plen) return false;
                for (int k = 0; k < 64; ++k) {
                    info.quant[table][kNatural[k]] =
                        precision ? uint16_t((p[j + 1 + 2 * k] << 8) | p[j + 2 + 2 * k]) : uint16_t{p[j + 1 + k]};
                }
                info.quantPresent[table] = true;
                j += need;
            }
        } else if (IsFrameMarker(m)) {
            if (plen < 6) return false;
            info.height = (p[1] << 8) | p[2];
            info.width = (p[3] << 8) | p[4];
            info.components = p[5];
            if (info.components != 1 && info.components != 3) return false;
            if (plen < 6 + 3 * size_t(info.components)) return false;
            for (int c = 0; c < info.components; ++c) {
                info.hSamp[c] = p[7 + 3 * c] >> 4;
                info.vSamp[c] = p[7 + 3 * c] & 15;
                info.componentId[c] = p[6 + 3 * c];
                info.quantSel[c] = p[8 + 3 * c];
                if (info.quantSel[c] > 3 || info.hSamp[c] < 1 || info.vSamp[c] < 1) return false;
            }
            info.sequential = m == 0xC0 || m == 0xC1;
            info.sofHeightOffset = i + 5;
            frame = true;
        } else if (m == 0xC4) { // Huffman tables
            size_t j = 0;
            while (j < plen) {
                const int cls = p[j] >> 4, table = p[j] & 15;
                if (cls > 1 || table > 3 || j + 17 > plen) return false;
                int count = 0;
                for (int k = 1; k <= 16; ++k) count += p[j + k];
                if (count > 256 || j + 17 + size_t(count) > plen) return false;
                info.huffBits[cls][table][0] = 0;
                for (int k = 1; k <= 16; ++k) info.huffBits[cls][table][k] = p[j + k];
                std::memcpy(info.huffVals[cls][table], p + j + 17, size_t(count));
                info.huffPresent[cls][table] = true;
                j += 17 + size_t(count);
            }
        } else if (m == 0xDD) { // restart interval
            if (plen < 2) return false;
            info.restartInterval = (p[0] << 8) | p[1];
        } else if (m == 0xDA) { // first scan: the headers end here
            if (!frame || plen < 1) return false;
            // Strips need one scan holding every component (interleaved).
            if (p[0] != info.components) info.sequential = false;
            const size_t ns = p[0];
            if (ns == size_t(info.components) && plen >= 1 + 2 * ns + 3) {
                bool all = true;
                for (size_t k = 0; k < ns && all; ++k) {
                    const int c = static_cast<int>(k);
                    all = p[1 + 2 * k] == info.componentId[c]; // the scan lists the components in frame order
                    info.dcSel[c] = p[2 + 2 * k] >> 4;
                    info.acSel[c] = p[2 + 2 * k] & 15;
                    all = all && info.dcSel[c] < 4 && info.acSel[c] < 4;
                }
                const uint8_t* q = p + 1 + 2 * ns; // spectral selection 0..63, no successive approximation
                info.scanBaseline = all && q[0] == 0 && q[1] == 63 && q[2] == 0;
            }
            info.scanStart = i + 2 + len;
            return info.width > 0 && info.height > 0;
        }
        i += 2 + len;
    }
    return false;
}

JpegStripDecoder::JpegStripDecoder(int threads)
{
    threads = std::clamp(threads, 1, 8);
    tj_ = tj3Init(TJINIT_DECOMPRESS);
    workers_.resize(static_cast<size_t>(threads - 1));
    for (Worker& w : workers_) {
        w.tj = tj3Init(TJINIT_DECOMPRESS);
        w.start = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        w.done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!w.tj || !w.start || !w.done) continue;
        w.thread = std::thread([this, &w] { WorkerLoop(w); });
    }
}

JpegStripDecoder::~JpegStripDecoder()
{
    stop_ = true;
    for (Worker& w : workers_) {
        if (w.thread.joinable()) {
            SetEvent(w.start);
            w.thread.join();
        }
        if (w.start) CloseHandle(w.start);
        if (w.done) CloseHandle(w.done);
        if (w.tj) tj3Destroy(w.tj);
    }
    if (tj_) tj3Destroy(tj_);
}

void JpegStripDecoder::WorkerLoop(Worker& w)
{
    SetCurrentThreadName(L"PassView MJPEG band");
    MmcssScope mmcss(L"Capture", AVRT_PRIORITY_HIGH);
    for (;;) {
        WaitForSingleObject(w.start, INFINITE);
        if (stop_) return;
        if (w.fn) {
            (*w.fn)(w.part, w.parts);
        } else {
            Strip* s = w.job;
            s->result = DecodeOne(w.tj, s->jpeg.data(), s->jpeg.size(), s->planes, strides_);
        }
        SetEvent(w.done);
    }
}

int JpegStripDecoder::DecodeOne(void* tjv, const uint8_t* data, size_t size, uint8_t* const planes[3], const int strides[3])
{
    tjhandle tj = static_cast<tjhandle>(tjv);
    if (!tj || tj3DecompressHeader(tj, data, size) != 0) return -1;
    if (tj3SetScalingFactor(tj, tjscalingfactor{1, scale_}) != 0) return -1;
    unsigned char* dst[3] = {planes[0], planes[1], planes[2]};
    int st[3] = {strides[0], strides[1], strides[2]};
    if (tj3DecompressToYUVPlanes8(tj, data, size, dst, st) == 0) return 0;
    return tj3GetErrorCode(tj) == TJERR_WARNING ? 1 : -1;
}

bool JpegStripDecoder::Split(const uint8_t* data, size_t size, const JpegInfo& info, int subsamp,
    uint8_t* const planes[3], const int strides[3])
{
    strips_.clear();
    if (workers_.empty() || !info.sequential || info.restartInterval <= 0 || info.scanStart == 0 ||
        info.scanStart >= size || subsamp < 0) {
        return false;
    }
    for (const Worker& w : workers_)
        if (!w.thread.joinable()) return false;

    // MCU geometry (a one-component scan is made of single 8x8 blocks).
    int hMax = 1, vMax = 1;
    if (info.components > 1) {
        for (int c = 0; c < info.components; ++c) {
            hMax = std::max(hMax, info.hSamp[c]);
            vMax = std::max(vMax, info.vSamp[c]);
        }
    }
    const int mcuW = 8 * hMax, mcuH = 8 * vMax;
    const int64_t perRow = (info.width + mcuW - 1) / mcuW;
    const int rows = (info.height + mcuH - 1) / mcuH;
    const int64_t interval = info.restartInterval;
    const int64_t intervals = (perRow * rows + interval - 1) / interval;

    const int want = std::min(static_cast<int>(workers_.size()) + 1, rows / kMinRowsPerStrip);
    if (want < 2) return false;

    // A band may start at MCU row r if a restart interval starts there, and that interval's marker
    // number is RST0 once renumbered (its index is a multiple of 8).
    auto validStart = [&](int r) {
        const int64_t mcu = int64_t{r} * perRow;
        return mcu % interval == 0 && (mcu / interval) % 8 == 0;
    };
    std::vector<int> starts{0};
    for (int k = 1; k < want; ++k) {
        const int ideal = static_cast<int>(int64_t{rows} * k / want);
        int found = -1;
        for (int dist = 0; dist < rows && found < 0; ++dist) {
            for (const int r : {ideal - dist, ideal + dist}) {
                if (r > starts.back() && r < rows && validStart(r)) {
                    found = r;
                    break;
                }
            }
        }
        if (found < 0) break;
        starts.push_back(found);
    }
    std::sort(starts.begin(), starts.end());
    starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
    if (starts.size() < 2) return false;

    // Where each band's coded data begins and ends: just after the restart marker that precedes its
    // first interval, and at the marker that precedes the next band (or at the end of the scan).
    const size_t bands = starts.size();
    std::vector<int64_t> firstMarker(bands); // index of the marker just before the band's first interval
    for (size_t k = 0; k < bands; ++k) firstMarker[k] = int64_t{starts[k]} * perRow / interval - 1;
    std::vector<size_t> begin(bands), end(bands);
    begin[0] = info.scanStart;
    size_t next = 1;
    int64_t marker = 0;
    size_t pos = info.scanStart, scanEnd = size;
    while (pos + 1 < size) {
        const void* hit = std::memchr(data + pos, 0xFF, size - pos - 1);
        if (!hit) break;
        const size_t j = static_cast<size_t>(static_cast<const uint8_t*>(hit) - data);
        const uint8_t b = data[j + 1];
        if (b == 0x00) { // stuffed 0xFF inside the coded data
            pos = j + 2;
            continue;
        }
        if (b == 0xFF) { // fill byte
            pos = j + 1;
            continue;
        }
        if (b >= 0xD0 && b <= 0xD7) {
            if (next < bands && marker == firstMarker[next]) {
                if (b != 0xD0 + static_cast<int>(marker % 8)) return false; // markers out of order: one go
                end[next - 1] = j;
                begin[next] = j + 2;
                ++next;
            }
            ++marker;
            pos = j + 2;
            continue;
        }
        scanEnd = j; // end of image (or any other marker): the scan stops here
        break;
    }
    if (next != bands || marker > intervals - 1) return false;
    end[bands - 1] = scanEnd;

    strips_.resize(bands);
    const int planeCount = info.components == 1 ? 1 : 3;
    for (size_t k = 0; k < bands; ++k) {
        Strip& s = strips_[k];
        const int r0 = starts[k], r1 = k + 1 < bands ? starts[k + 1] : rows;
        const int y0 = r0 * mcuH;
        const int height = std::min(info.height, r1 * mcuH) - y0;
        if (height <= 0 || begin[k] > end[k]) return false;
        s.jpeg.assign(data, data + info.scanStart);
        s.jpeg[info.sofHeightOffset] = static_cast<uint8_t>(height >> 8);
        s.jpeg[info.sofHeightOffset + 1] = static_cast<uint8_t>(height & 0xFF);
        s.jpeg.insert(s.jpeg.end(), data + begin[k], data + end[k]);
        s.jpeg.push_back(0xFF);
        s.jpeg.push_back(0xD9);
        for (int p = 0; p < 3; ++p) {
            const int rowsPerMcu = planeCount == 1 ? 8 : 8 * info.vSamp[p];
            s.planes[p] = p < planeCount && planes[p] ? planes[p] + size_t(r0) * (rowsPerMcu / scale_) * size_t(strides[p]) : nullptr;
        }
        s.result = -1;
    }
    return true;
}

void JpegStripDecoder::RunOnAll(const std::function<void(int, int)>& fn)
{
    std::vector<Worker*> ready;
    for (Worker& w : workers_)
        if (w.thread.joinable()) ready.push_back(&w);
    const int parts = static_cast<int>(ready.size()) + 1;
    for (int k = 0; k < parts - 1; ++k) {
        ready[size_t(k)]->fn = &fn;
        ready[size_t(k)]->part = k + 1;
        ready[size_t(k)]->parts = parts;
        SetEvent(ready[size_t(k)]->start);
    }
    fn(0, parts);
    for (Worker* w : ready) {
        WaitForSingleObject(w->done, INFINITE);
        w->fn = nullptr;
    }
}

int JpegStripDecoder::Decode(const uint8_t* data, size_t size, const JpegInfo& info, int subsamp,
    uint8_t* const planes[3], const int strides[3], int scale)
{
    lastError_ = "";
    strides_ = strides;
    scale_ = scale == 8 ? 8 : 1;
    if (Split(data, size, info, subsamp, planes, strides)) {
        const size_t bands = strips_.size();
        for (size_t k = 1; k < bands; ++k) {
            workers_[k - 1].job = &strips_[k];
            SetEvent(workers_[k - 1].start);
        }
        strips_[0].result = DecodeOne(tj_, strips_[0].jpeg.data(), strips_[0].jpeg.size(), strips_[0].planes, strides);
        for (size_t k = 1; k < bands; ++k) WaitForSingleObject(workers_[k - 1].done, INFINITE);
        int worst = 0;
        for (size_t k = 0; k < bands; ++k) worst = strips_[k].result < 0 || worst < 0 ? -1 : std::max(worst, strips_[k].result);
        if (worst >= 0) {
            lastStrips_ = static_cast<int>(bands);
            return worst;
        }
        // A band failed (damaged data): decode the whole picture in one go, as before.
    }
    lastStrips_ = 1;
    const int rc = DecodeOne(tj_, data, size, planes, strides);
    if (rc != 0 && tj_) lastError_ = tj3GetErrorStr(static_cast<tjhandle>(tj_));
    return rc;
}

} // namespace pv
