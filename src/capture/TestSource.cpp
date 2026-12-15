#include "capture/TestSource.h"

#include <mfapi.h>
#include <turbojpeg.h>

#include <filesystem>
#include <fstream>
#include <iterator>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "pipeline/JpegStrips.h"
#include "util/Log.h"
#include "util/Strings.h"
#include "util/Threading.h"
#include "util/Time.h"

using Microsoft::WRL::ComPtr;

namespace pv {
namespace {

constexpr uint32_t kPanX = 1024, kPanY = 512; // background is this much larger than the picture
constexpr uint64_t kSceneFrames = 90;          // scene cut every 90 game pictures

uint32_t Hash(int32_t x, int32_t y, uint32_t seed)
{
    uint32_t h = static_cast<uint32_t>(x) * 0x8da6b343u ^ static_cast<uint32_t>(y) * 0xd8163841u ^ seed * 0xcb1ab31fu;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h;
}

float Noise(float x, float y, float cell, uint32_t seed)
{
    const float fx = x / cell, fy = y / cell;
    const int32_t ix = static_cast<int32_t>(std::floor(fx)), iy = static_cast<int32_t>(std::floor(fy));
    float tx = fx - static_cast<float>(ix), ty = fy - static_cast<float>(iy);
    tx = tx * tx * (3 - 2 * tx);
    ty = ty * ty * (3 - 2 * ty);
    auto v = [&](int32_t a, int32_t b) { return static_cast<float>(Hash(a, b, seed) & 0xffff) / 65535.0f; };
    const float a = v(ix, iy) + (v(ix + 1, iy) - v(ix, iy)) * tx;
    const float b = v(ix, iy + 1) + (v(ix + 1, iy + 1) - v(ix, iy + 1)) * tx;
    return a + (b - a) * ty;
}

uint32_t Triangle(uint64_t v, uint32_t span)
{
    if (span == 0) return 0;
    const uint64_t m = v % (2ull * span);
    return static_cast<uint32_t>(m < span ? m : 2ull * span - m);
}

uint8_t ClampByte(float v) { return static_cast<uint8_t>(std::clamp(v, 0.0f, 255.0f) + 0.5f); }

} // namespace

bool TestSource::Parse(const std::wstring& pattern, std::vector<Segment>& out, std::string* error)
{
    out.clear();
    auto fail = [&](const std::string& why) {
        if (error) *error = why;
        out.clear();
        return false;
    };
    std::wstring p = pattern;
    size_t start = 0;
    while (start <= p.size()) {
        const size_t end = std::min(p.find(L'/', start), p.size());
        const std::wstring seg = ToLower(p.substr(start, end - start));
        Segment s;
        if (seg == L"fixe" || seg == L"still") {
            s.label = "image fixe";
        } else {
            size_t a = 0;
            while (a <= seg.size()) {
                const size_t b = std::min(seg.find(L',', a), seg.size());
                const std::wstring num = seg.substr(a, b - a);
                if (num.empty() || num.find_first_not_of(L"0123456789") != std::wstring::npos)
                    return fail("motif de test invalide : « " + Utf8(seg) + " » (ex. 2  ou  2,3  ou  fixe)");
                const int n = _wtoi(num.c_str());
                if (n < 1 || n > 10) return fail("répétition hors limites (1 à 10) dans « " + Utf8(seg) + " »");
                s.repeats.push_back(n);
                a = b + 1;
            }
            int sum = 0;
            for (int n : s.repeats) sum += n;
            char buf[64];
            std::snprintf(buf, sizeof buf, "jeu à %.4g images/s", 60.0 * static_cast<double>(s.repeats.size()) / sum);
            s.label = buf;
        }
        out.push_back(std::move(s));
        start = end + 1;
    }
    if (out.empty()) return fail("motif de test vide");
    return true;
}

bool TestSource::ParsePattern(const std::wstring& pattern, std::string* error)
{
    std::vector<Segment> s;
    return Parse(pattern, s, error);
}

void TestSource::BuildBackground(Plane& bg, uint32_t seed)
{
    bg.w = opt_.width + kPanX;
    bg.h = opt_.height + kPanY;
    bg.y.resize(size_t{bg.w} * bg.h);
    bg.uv.resize(size_t{bg.w} * (bg.h / 2));
    for (uint32_t y = 0; y < bg.h; ++y) {
        uint8_t* row = &bg.y[size_t{y} * bg.w];
        for (uint32_t x = 0; x < bg.w; ++x) {
            const float fx = static_cast<float>(x), fy = static_cast<float>(y);
            const float n = 0.5f * Noise(fx, fy, 96, seed) + 0.3f * Noise(fx, fy, 24, seed + 1) + 0.2f * Noise(fx, fy, 6, seed + 2);
            row[x] = ClampByte(30.0f + 200.0f * n);
        }
    }
    // Sharp-edged shapes (buildings, signs, text): what makes real game pictures hard.
    uint32_t r = seed * 7919u + 17u;
    auto rnd = [&](uint32_t mod) {
        r = r * 1664525u + 1013904223u;
        return (r >> 8) % std::max(1u, mod);
    };
    for (int i = 0; i < 260; ++i) {
        const uint32_t w = 12 + rnd(150), h = 6 + rnd(90);
        const uint32_t x0 = rnd(bg.w - w), y0 = rnd(bg.h - h);
        const uint8_t fill = static_cast<uint8_t>(20 + rnd(215)), edge = static_cast<uint8_t>(255 - fill);
        for (uint32_t y = y0; y < y0 + h; ++y)
            for (uint32_t x = x0; x < x0 + w; ++x) {
                const bool border = y < y0 + 2 || y >= y0 + h - 2 || x < x0 + 2 || x >= x0 + w - 2;
                bg.y[size_t{y} * bg.w + x] = border ? edge : fill;
            }
    }
    for (uint32_t y = 0; y < bg.h / 2; ++y) {
        uint8_t* row = &bg.uv[size_t{y} * bg.w];
        for (uint32_t x = 0; x < bg.w / 2; ++x) {
            const float fx = static_cast<float>(x * 2), fy = static_cast<float>(y * 2);
            row[x * 2] = ClampByte(128.0f + 90.0f * (Noise(fx, fy, 260, seed + 5) - 0.5f));
            row[x * 2 + 1] = ClampByte(128.0f + 90.0f * (Noise(fx, fy, 330, seed + 9) - 0.5f));
        }
    }
}

void TestSource::RenderGameFrame(uint64_t g, std::vector<uint8_t>& nv12)
{
    const uint32_t W = opt_.width, H = opt_.height;
    nv12.resize(size_t{W} * H * 3 / 2);
    uint8_t* Y = nv12.data();
    uint8_t* UV = Y + size_t{W} * H;
    const Plane& bg = bg_[(g / kSceneFrames) % 2];

    // Camera pan: 16 px right and 4 px down per game picture, bouncing at the edges.
    const uint32_t px = Triangle(g * 16, kPanX) & ~1u, py = Triangle(g * 4, kPanY) & ~1u;
    for (uint32_t y = 0; y < H; ++y) std::memcpy(Y + size_t{y} * W, &bg.y[size_t{y + py} * bg.w + px], W);
    for (uint32_t y = 0; y < H / 2; ++y) std::memcpy(UV + size_t{y} * W, &bg.uv[size_t{y + py / 2} * bg.w + px], W);

    auto put = [&](int32_t x, int32_t y, uint8_t luma) {
        if (x >= 0 && y >= 0 && x < static_cast<int32_t>(W) && y < static_cast<int32_t>(H)) Y[size_t(y) * W + x] = luma;
    };
    auto putUv = [&](int32_t x, int32_t y, uint8_t u, uint8_t v) {
        if (x >= 0 && y >= 0 && x < static_cast<int32_t>(W) && y < static_cast<int32_t>(H)) {
            uint8_t* p = UV + size_t(y / 2) * W + size_t(x / 2) * 2;
            p[0] = u;
            p[1] = v;
        }
    };
    auto disc = [&](float cx, float cy, float radius, bool checker, uint8_t u, uint8_t v) {
        const int32_t r = static_cast<int32_t>(radius) + 1;
        for (int32_t dy = -r; dy <= r; ++dy)
            for (int32_t dx = -r; dx <= r; ++dx) {
                if (static_cast<float>(dx * dx + dy * dy) > radius * radius) continue;
                const int32_t x = static_cast<int32_t>(cx) + dx, y = static_cast<int32_t>(cy) + dy;
                uint8_t l;
                if (checker) {
                    const bool c = (((dx + 300) / 18) + ((dy + 300) / 18)) & 1;
                    const float shade = 0.6f + 0.4f * std::sin(static_cast<float>(dx) * 0.05f) * std::cos(static_cast<float>(dy) * 0.07f);
                    l = c ? ClampByte(230 * shade) : 40;
                } else {
                    l = dx * dx + dy * dy > (radius - 5) * (radius - 5) ? 15 : 240;
                }
                put(x, y, l);
                putUv(x, y, u, v);
            }
    };
    // A large textured disc crossing the screen (28 px per picture) and a small fast ball (55 px).
    const float margin = 140.0f;
    disc(margin + static_cast<float>(Triangle(g * 28, static_cast<uint32_t>(std::max(1.0f, W - 2 * margin)))),
        static_cast<float>(H) * 0.55f, std::min(110.0f, static_cast<float>(H) / 6), true, 90, 200);
    disc(static_cast<float>(W) * 0.72f, 60.0f + static_cast<float>(Triangle(g * 55, std::max(1u, H - 120))), 26.0f, false, 200, 100);

    // Static HUD: a panel with "text" lines top-left and a health bar at the bottom.
    const int32_t px0 = 60, py0 = 50, px1 = std::min<int32_t>(520, W - 1), py1 = std::min<int32_t>(170, H - 1);
    for (int32_t y = py0; y < py1; ++y)
        for (int32_t x = px0; x < px1; ++x) {
            const bool stroke = ((x / 3) % 5 < 3) && ((y - py0) % 30 < 14) && (x % 47 < 38);
            put(x, y, stroke ? 235 : 20);
            putUv(x, y, 128, 128);
        }
    const int32_t by0 = static_cast<int32_t>(H) - 90, by1 = by0 + 26, bx0 = static_cast<int32_t>(W) / 3, bx1 = bx0 + static_cast<int32_t>(W) / 3;
    for (int32_t y = by0; y < by1; ++y)
        for (int32_t x = bx0; x < bx1; ++x) {
            const bool full = x < bx0 + (bx1 - bx0) * 7 / 10;
            put(x, y, full ? 110 : 40);
            putUv(x, y, full ? 100 : 128, full ? 210 : 128);
        }
}

void TestSource::Emit(const std::vector<uint8_t>& data, int quality, void* tjv, int64_t tArrival, uint64_t seq)
{
    const uint8_t* bytes = data.data();
    size_t size = data.size();
    unsigned char* jpeg = nullptr;
    std::vector<uint8_t> u, v;
    if (opt_.mjpeg && tjv) {
        const uint32_t W = opt_.width, H = opt_.height;
        u.resize(size_t{W / 2} * (H / 2));
        v.resize(u.size());
        const uint8_t* uv = data.data() + size_t{W} * H;
        for (size_t i = 0; i < u.size(); ++i) {
            u[i] = uv[i * 2];
            v[i] = uv[i * 2 + 1];
        }
        tjhandle tj = static_cast<tjhandle>(tjv);
        tj3Set(tj, TJPARAM_QUALITY, quality);
        tj3Set(tj, TJPARAM_SUBSAMP, TJSAMP_420);
        const unsigned char* planes[3] = {data.data(), u.data(), v.data()};
        const int strides[3] = {static_cast<int>(W), static_cast<int>(W / 2), static_cast<int>(W / 2)};
        size_t jpegSize = 0;
        if (tj3CompressFromYUVPlanes8(tj, planes, static_cast<int>(W), strides, static_cast<int>(H), &jpeg, &jpegSize) != 0) {
            log::Warn("Source de test: encodage JPEG impossible ({})", tj3GetErrorStr(tj));
            tj3Free(jpeg);
            return;
        }
        bytes = jpeg;
        size = jpegSize;
    }
    EmitBytes(bytes, size, tArrival, seq);
    if (jpeg) tj3Free(jpeg);
}

void TestSource::EmitBytes(const uint8_t* bytes, size_t size, int64_t tArrival, uint64_t seq)
{
    ComPtr<IMFMediaBuffer> buffer;
    ComPtr<IMFSample> sample;
    BYTE* dst = nullptr;
    if (SUCCEEDED(MFCreateMemoryBuffer(static_cast<DWORD>(size), &buffer)) && SUCCEEDED(buffer->Lock(&dst, nullptr, nullptr))) {
        std::memcpy(dst, bytes, size);
        buffer->Unlock();
        buffer->SetCurrentLength(static_cast<DWORD>(size));
        if (SUCCEEDED(MFCreateSample(&sample)) && SUCCEEDED(sample->AddBuffer(buffer.Get()))) {
            RawFrame f;
            f.sample = sample;
            f.format = opt_.mjpeg ? PixelFormat::MJPEG : PixelFormat::NV12;
            f.width = opt_.width;
            f.height = opt_.height;
            f.defaultStride = static_cast<int32_t>(opt_.width);
            f.bt709 = true;
            f.fullRange = false;
            f.seq = seq;
            f.tArrival = tArrival;
            sink_->OnFrame(std::move(f));
        }
    }
}

bool TestSource::LoadJpegs()
{
    jpegs_.clear();
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(opt_.jpegDir, ec)) {
        std::wstring ext = e.path().extension().wstring();
        for (auto& c : ext) c = static_cast<wchar_t>(towlower(c));
        if (e.is_regular_file() && (ext == L".jpg" || ext == L".jpeg")) files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());
    for (const auto& f : files) {
        std::ifstream in(f, std::ios::binary);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        JpegInfo info;
        if (!ParseJpegInfo(bytes.data(), bytes.size(), info)) continue;
        if (jpegs_.empty()) {
            opt_.width = static_cast<uint32_t>(info.width);
            opt_.height = static_cast<uint32_t>(info.height);
        } else if (uint32_t(info.width) != opt_.width || uint32_t(info.height) != opt_.height) {
            continue; // one size for the whole run
        }
        jpegs_.push_back(std::move(bytes));
    }
    log::Info("Source de test: {} JPEG chargés depuis {} ({}x{})", jpegs_.size(), Utf8(opt_.jpegDir), opt_.width, opt_.height);
    return !jpegs_.empty();
}

bool TestSource::Start(const Options& options, ICaptureSink* sink)
{
    Stop();
    std::string error;
    if (!Parse(options.pattern, segments_, &error)) {
        log::Error("Source de test: {}", error);
        return false;
    }
    opt_ = options;
    if (!opt_.jpegDir.empty() && !LoadJpegs()) {
        log::Error("Source de test: aucun JPEG lisible dans {}", Utf8(opt_.jpegDir));
        return false;
    }
    opt_.width = std::max(64u, opt_.width & ~1u);
    opt_.height = std::max(64u, opt_.height & ~1u);
    sink_ = sink;
    BuildBackground(bg_[0], 1);
    BuildBackground(bg_[1], 2);
    stop_ = false;
    thread_ = std::thread([this] { Run(); });
    return true;
}

void TestSource::Stop()
{
    stop_ = true;
    if (thread_.joinable()) thread_.join();
}

void TestSource::Run()
{
    SetCurrentThreadName(L"PassView test source");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    tjhandle tj = opt_.mjpeg ? tj3Init(TJINIT_COMPRESS) : nullptr;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    const double period = static_cast<double>(time::Frequency()) / opt_.fps;
    const int64_t t0 = time::Now();
    const uint64_t segFrames = static_cast<uint64_t>(std::max(1.0, opt_.segmentSeconds * opt_.fps));
    std::vector<uint8_t> picture;
    uint64_t g = 0;          // game picture shown
    uint64_t rendered = ~0ull;
    size_t segment = ~size_t{0};
    size_t cadenceIndex = 0;
    int repeatsLeft = 0;

    for (uint64_t n = 0; !stop_; ++n) {
        const int64_t due = t0 + static_cast<int64_t>(static_cast<double>(n) * period);
        const int64_t wait = due - time::Now();
        if (wait > 0 && timer) {
            LARGE_INTEGER rel;
            rel.QuadPart = -static_cast<LONGLONG>(static_cast<double>(wait) * 1e7 / static_cast<double>(time::Frequency()));
            SetWaitableTimer(timer, &rel, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 100);
        } else if (wait > 0) {
            Sleep(static_cast<DWORD>(time::ToMs(wait)));
        }

        const size_t seg = static_cast<size_t>((n / segFrames) % segments_.size());
        if (seg != segment) {
            segment = seg;
            cadenceIndex = 0;
            repeatsLeft = 0;
            log::Info("Source de test: {} ({} x {}{})", segments_[seg].label, opt_.width, opt_.height,
                opt_.mjpeg ? (opt_.mjpegNoisy ? ", MJPEG bruité" : ", MJPEG") : ", NV12");
        }
        const Segment& s = segments_[segment];
        if (!s.repeats.empty()) {
            if (repeatsLeft <= 0) {
                if (n > 0) ++g;
                repeatsLeft = s.repeats[cadenceIndex++ % s.repeats.size()];
            }
            --repeatsLeft;
        }
        if (!jpegs_.empty()) { // the card's own JPEG, as it sent it
            const std::vector<uint8_t>& j = jpegs_[g % jpegs_.size()];
            EmitBytes(j.data(), j.size(), time::Now(), n + 1);
            continue;
        }
        if (g != rendered) {
            RenderGameFrame(g, picture);
            rendered = g;
        }
        // An imperfect card encoder: every copy comes out slightly different.
        const int quality = opt_.mjpegNoisy ? (n % 2 ? 86 : 92) : 90;
        Emit(picture, quality, tj, time::Now(), n + 1);
    }
    if (timer) CloseHandle(timer);
    if (tj) tj3Destroy(tj);
}

} // namespace pv
