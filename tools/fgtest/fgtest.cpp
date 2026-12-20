// fgtest: checks PassView's frame generation without a console.
//
// Builds a synthetic "game at 30 images/s" seen through a 60 Hz capture card (every picture
// sent twice): a photo panning, a textured disc moving the other way, a static HUD, then a
// scene cut. Runs the real FrameGen on the GPU and compares each generated picture with the
// true halfway picture (PSNR), against what you would see without generation (the previous
// picture repeated) and against a plain cross-fade.
//
//   fgtest <background.jpg> <cut.jpg> <out-dir> [w=1920 h=1080 speed=1 savek=N rifeWait=ms]
//   fgtest pair <dir>      (interpolate dir\previous.ppm and dir\next.ppm into dir\generated.ppm,
//                           PSNR against dir\truth.ppm when there is one)
//   both: model=<dir> pad=<32|64|128> (another RIFE network) work=<width> (RIFE's largest work width)
//   fgtest bench [work=<width>]   (RIFE's time per picture at the pace of a 30 images/s game)
//   fgtest cadence   (detection of the game's pace, against simulated games; no GPU)
//   fgtest cadence <file>   (replays a game's pace rebuilt from a log: one char per captured frame, N or c)
//   fgtest sharpen <in.ppm> <out.ppm> <0..1> [outW outH]   (PassView's "Netteté" draw, GPU time)
//   fgtest nv12 <in.yuv> <w> <h> <out.ppm>   (PassView's NV12 conversion of a raw yuv420p picture, GPU time)
//   fgtest deblock <in.raw> <w> <h> <quant.txt> <out.f32> [threshold=0.4]
//   fgtest jpeg <in.jpg> <out-prefix> [bands=6]  (PassView's JPEG path: decoding in bands vs in one go, byte for
//                                            byte and timed; planes + steps dumped; plain and cleaned RGB)
//                                            ("Nettoyer la compression" on one 8-bit plane, float output, GPU time)

#include <windows.h>
#include <timeapi.h>
#include <d3d11.h>
#include <wincodec.h>
#include <wrl/client.h>
#pragma comment(lib, "winmm.lib")

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <format>
#include <string>
#include <vector>

#include "PSBlitSharp.h"
#include "CSDeblock.h"
#include "pipeline/JpegGpu.h"
#include "render/JpegGpuDecoder.h"
#include "PSNv12.h"
#include "PSPlanar.h"
#include "VSFullscreen.h"
#include "render/Cadence.h"
#include "render/FrameGen.h"
#include "render/Predictor.h"
#include "render/Sharpen.h"
#include "render/RifeEngine.h"
#include "render/FrameSignature.h"
#include "pipeline/JpegStrips.h"
#include "util/Time.h"

#include <turbojpeg.h>
#include <chrono>

using Microsoft::WRL::ComPtr;

namespace {

int W = 1920, H = 1080; // picture size: "w=" / "h=" test other card modes
float g_speed = 1.0f; // motion multiplier (speed=...)

struct Image {
    int w = 0, h = 0;
    std::vector<float> rgb; // linear-ish 0..1, 3 floats per pixel
    const float* At(int x, int y) const { return &rgb[(size_t(y) * w + x) * 3]; }
};

bool LoadImage(const wchar_t* path, Image& img)
{
    ComPtr<IWICImagingFactory> f;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(f->CreateDecoderFromFilename(path, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec))) return false;
    ComPtr<IWICBitmapFrameDecode> fr;
    dec->GetFrame(0, &fr);
    ComPtr<IWICBitmapScaler> sc;
    f->CreateBitmapScaler(&sc);
    sc->Initialize(fr.Get(), 2600, 1600, WICBitmapInterpolationModeFant); // room to pan
    ComPtr<IWICFormatConverter> cv;
    f->CreateFormatConverter(&cv);
    cv->Initialize(sc.Get(), GUID_WICPixelFormat24bppRGB, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom);
    img.w = 2600;
    img.h = 1600;
    std::vector<uint8_t> px(size_t(img.w) * img.h * 3);
    if (FAILED(cv->CopyPixels(nullptr, img.w * 3, static_cast<UINT>(px.size()), px.data()))) return false;
    img.rgb.resize(px.size());
    for (size_t i = 0; i < px.size(); ++i) img.rgb[i] = px[i] / 255.0f;
    return true;
}

// Coordinates beyond the photo mirror back into it, so a fast pan never runs out of picture.
float Mirror(float v, float last)
{
    const float period = 2.0f * last;
    v = std::fmod(v, period);
    if (v < 0.0f) v += period;
    return v > last ? period - v : v;
}

void Bilinear(const Image& img, float x, float y, float out[3])
{
    x = Mirror(x, float(img.w - 1.001f));
    y = Mirror(y, float(img.h - 1.001f));
    const int x0 = int(x), y0 = int(y);
    const float fx = x - x0, fy = y - y0;
    const float *a = img.At(x0, y0), *b = img.At(x0 + 1, y0), *c = img.At(x0, y0 + 1), *d = img.At(x0 + 1, y0 + 1);
    for (int k = 0; k < 3; ++k) out[k] = (a[k] * (1 - fx) + b[k] * fx) * (1 - fy) + (c[k] * (1 - fx) + d[k] * fx) * fy;
}

// Seven-segment "letters", 3 px strokes, in 28x40 cells (a different letter in every cell).
constexpr int kTextX0 = 1380, kTextX1 = 1856, kTextY0 = 60, kTextY1 = 140;
bool Glyph(int x, int y)
{
    if (x < kTextX0 || x >= kTextX1 || y < kTextY0 || y >= kTextY1) return false;
    const int cx = (x - kTextX0) % 28, cy = (y - kTextY0) % 40;
    const uint32_t cell = uint32_t((x - kTextX0) / 28 + 17 * ((y - kTextY0) / 40));
    const uint32_t segs = ((cell * 2654435761u) >> 9) | 0x41u;
    const bool left = cx >= 2 && cx < 5, right = cx >= 19 && cx < 22, wide = cx >= 2 && cx < 22;
    const bool top = cy >= 2 && cy < 18, bottom = cy >= 16 && cy < 32;
    return ((segs & 1) && wide && cy >= 2 && cy < 5) || ((segs & 2) && right && top) || ((segs & 4) && right && bottom) ||
           ((segs & 8) && wide && cy >= 29 && cy < 32) || ((segs & 16) && left && bottom) || ((segs & 32) && left && top) ||
           ((segs & 64) && wide && cy >= 16 && cy < 19);
}

// The scene at game time t (in 30 fps frames). Returns RGBA8.
std::vector<uint8_t> Render(const Image& bg, const Image& cut, float t, float cutAt)
{
    std::vector<uint8_t> out(size_t(W) * H * 4);
    const bool afterCut = t >= cutAt;
    const Image& back = afterCut ? cut : bg;
    const float panX = 22.0f * g_speed * t, panY = 7.0f * g_speed * t;            // camera pan, px per game frame
    const float cx = 1250.0f - 34.0f * g_speed * t, cy = 520.0f + 9.0f * g_speed * t; // object moving the other way
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float c[3];
            Bilinear(back, x + 80.0f + panX, y + 60.0f + panY, c);
            const float dx = x - cx, dy = y - cy;
            const float r2 = dx * dx + dy * dy;
            if (!afterCut && r2 < 110.0f * 110.0f) { // textured disc (pattern moves with it)
                const float u = dx + 300.0f, v = dy + 300.0f;
                const bool checker = (int(u / 18.0f) + int(v / 18.0f)) & 1;
                const float shade = 0.55f + 0.45f * std::sin(u * 0.05f) * std::cos(v * 0.07f);
                c[0] = checker ? 0.9f * shade : 0.2f;
                c[1] = checker ? 0.3f : 0.7f * shade;
                c[2] = 0.25f + 0.5f * shade;
            }
            // Static HUD: a panel with "text" stripes top-left and a bar at the bottom.
            if (x > 60 && x < 520 && y > 50 && y < 170) {
                const bool stroke = ((x / 3) % 5 < 3) && ((y - 50) % 30 < 14) && (x % 47 < 38);
                c[0] = c[1] = c[2] = stroke ? 0.97f : 0.06f;
            }
            // Static text drawn straight over the moving scene (no panel), with a dark outline, as
            // game HUDs do: the case where an in-between picture can make the letters wobble.
            if (x >= kTextX0 - 1 && x < kTextX1 + 1 && y >= kTextY0 - 1 && y < kTextY1 + 1) {
                if (Glyph(x, y)) c[0] = c[1] = c[2] = 0.96f;
                else if (Glyph(x - 1, y) || Glyph(x + 1, y) || Glyph(x, y - 1) || Glyph(x, y + 1)) c[0] = c[1] = c[2] = 0.04f;
            }
            if (x > 660 && x < 1260 && y > 990 && y < 1016) {
                c[0] = x < 1080 ? 0.85f : 0.15f;
                c[1] = x < 1080 ? 0.2f : 0.15f;
                c[2] = 0.15f;
            }
            uint8_t* p = &out[(size_t(y) * W + x) * 4];
            for (int k = 0; k < 3; ++k) p[k] = uint8_t(std::clamp(c[k], 0.0f, 1.0f) * 255.0f + 0.5f);
            p[3] = 255;
        }
    }
    return out;
}

int g_saveK = -1; // savek=N: save the picture generated between game frames N-1 and N
float g_rifeWait = 2000.0f; // rifeWait=ms: how long to wait for RIFE (small = test the fallback)
bool g_smooth = false; // smooth=1: "Fluidité max" (FrameGen::SetSmooth)
int g_late = 0;        // late=N: every Nth game picture stays 3 capture frames instead of 2 (the game was late)
bool g_vstep = false;  // vstep=1: the game draws each picture at the moment it is shown (a late picture's next
                       // one has moved further), instead of one fixed step per picture
int g_frames = 24;     // frames=N: game pictures in the 30 images/s sequence
bool g_paced = false;  // paced=1: FrameGen driven as by PassView with VSync on (deferred storing, the in-between
                       // finished after the wait for the screen, AfterPresent after each picture)
double g_sigMs = 0;
int g_sigCount = 0;

pv::FrameSignature Signature(const std::vector<uint8_t>& rgba)
{
    std::vector<uint8_t> luma(size_t(W) * H);
    for (size_t i = 0; i < luma.size(); ++i)
        luma[i] = uint8_t((rgba[i * 4] * 54 + rgba[i * 4 + 1] * 183 + rgba[i * 4 + 2] * 19) >> 8);
    pv::FrameSignature s;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    pv::ComputeSignature(luma.data(), W, 1, W, H, s);
    QueryPerformanceCounter(&t1);
    g_sigMs += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
    ++g_sigCount;
    return s;
}

double Psnr(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int x0 = 0, int y0 = 0, int x1 = W, int y1 = H)
{
    double se = 0;
    size_t n = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x)
            for (int k = 0; k < 3; ++k) {
                const double d = double(a[(size_t(y) * W + x) * 4 + k]) - double(b[(size_t(y) * W + x) * 4 + k]);
                se += d * d;
                ++n;
            }
    const double mse = se / double(n);
    return mse <= 1e-9 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}

std::vector<uint8_t> Blend(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
{
    std::vector<uint8_t> o(a.size());
    for (size_t i = 0; i < a.size(); ++i) o[i] = uint8_t((int(a[i]) + int(b[i]) + 1) / 2);
    return o;
}

void SavePpm(const std::string& path, const std::vector<uint8_t>& rgba)
{
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") || !f) return;
    std::fprintf(f, "P6\n%d %d\n255\n", W, H);
    std::vector<uint8_t> row(size_t(W) * 3);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x)
            for (int k = 0; k < 3; ++k) row[size_t(x) * 3 + k] = rgba[(size_t(y) * W + x) * 4 + k];
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

struct Gpu {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11Texture2D> frame, staging;
    ComPtr<ID3D11ShaderResourceView> frameSrv;

    bool Init(bool warp = false) // warp: on the CPU
    {
        if (FAILED(D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
            return false;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = W;
        td.Height = H;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; // like the renderer's frame
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &frame))) return false;
        dev->CreateShaderResourceView(frame.Get(), nullptr, &frameSrv);
        td.BindFlags = 0;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        return SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &staging));
    }
    void Upload(const std::vector<uint8_t>& rgba) { ctx->UpdateSubresource(frame.Get(), 0, nullptr, rgba.data(), W * 4, 0); }
    std::vector<uint8_t> Read(ID3D11ShaderResourceView* srv)
    {
        ComPtr<ID3D11Resource> res;
        srv->GetResource(&res);
        ctx->CopyResource(staging.Get(), res.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        std::vector<uint8_t> out(size_t(W) * H * 4);
        if (SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            for (int y = 0; y < H; ++y) memcpy(&out[size_t(y) * W * 4], static_cast<uint8_t*>(m.pData) + size_t(m.RowPitch) * y, W * 4);
            ctx->Unmap(staging.Get(), 0);
        }
        return out;
    }
};

bool LoadPpm(const std::string& path, std::vector<uint8_t>& rgba, int& w, int& h)
{
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") || !f) return false;
    int maxv = 0;
    const bool ok = std::fscanf(f, "P6 %d %d %d", &w, &h, &maxv) == 3 && maxv == 255 && w > 0 && h > 0;
    std::fgetc(f);
    std::vector<uint8_t> rgb(ok ? size_t(w) * h * 3 : 0);
    const bool read = ok && std::fread(rgb.data(), 1, rgb.size(), f) == rgb.size();
    std::fclose(f);
    if (!read) return false;
    rgba.resize(size_t(w) * h * 4);
    for (size_t i = 0; i < size_t(w) * h; ++i) {
        for (int k = 0; k < 3; ++k) rgba[i * 4 + k] = rgb[i * 3 + k];
        rgba[i * 4 + 3] = 255;
    }
    return true;
}

// model=<dir> pad=<32|64|128> work=<largest work width>: which network and work size RIFE uses.
std::string g_modelDir;
uint32_t g_pad = 32, g_work = 960; // (the prediction tests: 640, as the app)
std::string g_outName = "generated.ppm"; // pair mode: out=<file name>
float g_fastShift = 125.0f;              // fastShift=<work px> (FrameGen::Tuning::fastWorkShift; 0 = always half, 1e9 = never)

// Loads RIFE and waits for it (fgtest only: PassView never waits).
bool StartRife(pv::RifeEngine& rife)
{
    if (!g_modelDir.empty()) rife.UseModelFiles(g_modelDir, g_pad);
    rife.SetMaxWorkWidth(g_work);
    rife.Start("");
    while (rife.GetState() == pv::RifeEngine::State::Loading) Sleep(20);
    if (!rife.Ready()) {
        std::printf("RIFE indisponible : %s\n", rife.Description().c_str());
        return false;
    }
    std::printf("RIFE pret sur %s (%.1f ms par image)\n", rife.Description().c_str(), rife.AverageMs());
    return true;
}

// fgtest pair <dir>: interpolates dir\previous.ppm and dir\next.ppm into dir\generated.ppm with
// RIFE, to compare with other methods on the same pictures.
int PairMain(const wchar_t* dirW)
{
    char dir[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, dirW, -1, dir, MAX_PATH, nullptr, nullptr);
    const std::string base = std::string(dir) + "\\";
    std::vector<uint8_t> a, b;
    int wa = 0, ha = 0, wb = 0, hb = 0;
    if (!LoadPpm(base + "previous.ppm", a, wa, ha) || !LoadPpm(base + "next.ppm", b, wb, hb) || wa != wb || ha != hb) {
        std::printf("cannot load previous.ppm / next.ppm\n");
        return 1;
    }
    W = wa;
    H = ha;
    Gpu gpu;
    pv::FrameGen fg;
    if (!gpu.Init() || !fg.Init(gpu.dev.Get(), gpu.ctx.Get())) return 1;
    ComPtr<ID3D11Texture2D> second;
    D3D11_TEXTURE2D_DESC td{};
    gpu.frame->GetDesc(&td);
    gpu.dev->CreateTexture2D(&td, nullptr, &second);
    gpu.Upload(a);
    gpu.ctx->UpdateSubresource(second.Get(), 0, nullptr, b.data(), W * 4, 0);
    pv::RifeEngine rife;
    if (!StartRife(rife)) return 1;
    fg.SetRife(&rife);
    fg.TuningParams().fastWorkShift = g_fastShift;
    const pv::FrameSignature sa = Signature(a), sb = Signature(b);
    LARGE_INTEGER sf, s0, s1;
    QueryPerformanceFrequency(&sf);
    QueryPerformanceCounter(&s0);
    const float shift = pv::GlobalShift(sa, sb);
    QueryPerformanceCounter(&s1);
    ID3D11ShaderResourceView* out = nullptr;
    double ms = 0;
    for (int i = 0; i < 8; ++i) { // the first runs at a new size are slower: time the last 4
        LARGE_INTEGER f, t0, t1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        out = fg.InterpolateRifeForTest(gpu.frame.Get(), second.Get(), W, H, &sa, &sb);
        if (!out) {
            std::printf("pas d'image calculee (resultats RIFE avec valeurs invalides : %llu)\n",
                static_cast<unsigned long long>(rife.InvalidResults()));
            return 1;
        }
        gpu.Read(out);
        QueryPerformanceCounter(&t1);
        if (i >= 4) ms += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart) / 4.0;
    }
    const auto shown = gpu.Read(out);
    SavePpm(base + g_outName, shown);
    std::vector<uint8_t> truth;
    int wt = 0, ht = 0;
    std::printf("glissement de la scene : %.0f px (mesure en %.3f ms)%s\n", shift,
        double(s1.QuadPart - s0.QuadPart) * 1000.0 / double(sf.QuadPart), fg.FastPairs() ? ", RIFE en demi-taille" : "");
    if (LoadPpm(base + "truth.ppm", truth, wt, ht) && wt == W && ht == H)
        std::printf("%s : PSNR %.2f dB, %.1f ms (reduction + RIFE + dessin)\n", g_outName.c_str(), Psnr(shown, truth), ms);
    else
        std::printf("%s ecrit (%dx%d), %.1f ms (reduction + RIFE + dessin)\n", g_outName.c_str(), W, H, ms);
    return 0;
}

// fgtest predict <dir> [<dir> ...]: "Fluidité : Prédiction" on each dir's before.ppm, previous.ppm and next.ppm (three
// pictures of a game in a row): the picture PassView shows half a game picture after next.ppm, written to
// predicted.ppm, with its PSNR against truth.ppm when there is one, and next.ppm's (the picture held, as without
// generated frames). step=<share of the motion> (0.5).
float g_step = 0.5f;

int PredictMain(int argc, wchar_t** argv)
{
    pv::RifeEngine rife;
    if (!StartRife(rife)) return 1;
    int failed = 0;
    for (int i = 2; i < argc; ++i) {
        if (wcschr(argv[i], L'=')) continue;
        char dir[MAX_PATH];
        WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, dir, MAX_PATH, nullptr, nullptr);
        const std::string base = std::string(dir) + "\\";
        std::vector<uint8_t> z, a, b, truth;
        int wz = 0, hz = 0, wa = 0, ha = 0, wb = 0, hb = 0, wt = 0, ht = 0;
        if (!LoadPpm(base + "before.ppm", z, wz, hz) || !LoadPpm(base + "previous.ppm", a, wa, ha) ||
            !LoadPpm(base + "next.ppm", b, wb, hb) || wa != wb || ha != hb || wz != wa || hz != ha) {
            std::printf("%s : before.ppm / previous.ppm / next.ppm illisibles\n", dir);
            ++failed;
            continue;
        }
        W = wa;
        H = ha;
        Gpu gpu;
        pv::FrameGen fg;
        if (!gpu.Init() || !fg.Init(gpu.dev.Get(), gpu.ctx.Get())) return 1;
        D3D11_TEXTURE2D_DESC td{};
        gpu.frame->GetDesc(&td);
        ComPtr<ID3D11Texture2D> ta, tb;
        gpu.dev->CreateTexture2D(&td, nullptr, &ta);
        gpu.dev->CreateTexture2D(&td, nullptr, &tb);
        gpu.Upload(z);
        gpu.ctx->UpdateSubresource(ta.Get(), 0, nullptr, a.data(), W * 4, 0);
        gpu.ctx->UpdateSubresource(tb.Get(), 0, nullptr, b.data(), W * 4, 0);
        fg.SetRife(&rife);
        ID3D11ShaderResourceView* out = fg.PredictForTest(gpu.frame.Get(), ta.Get(), tb.Get(), W, H, g_step);
        if (!out) {
            std::printf("%s : pas de prediction\n", dir);
            ++failed;
            continue;
        }
        const auto shown = gpu.Read(out);
        SavePpm(base + "predicted.ppm", shown);
        if (LoadPpm(base + "truth.ppm", truth, wt, ht) && wt == W && ht == H)
            std::printf("%s : prediction PSNR %.2f dB, image tenue %.2f dB\n", dir, Psnr(shown, truth), Psnr(b, truth));
        else
            std::printf("%s : predicted.ppm ecrit (%dx%d)\n", dir, W, H);
    }
    return failed ? 1 : 0;
}

// fgtest doubles: a made-up game at 30 images/s whose display blinks at 60, then a console that sends half pictures, then
// a real moment at 60: does FrameGen tell them apart (FrameGen::DoublePictures)? Without RIFE, on the CPU.
int DoublesMain()
{
    W = 640;
    H = 360;
    Gpu gpu;
    pv::FrameGen fg;
    if (!gpu.Init(true) || !fg.Init(gpu.dev.Get(), gpu.ctx.Get())) return 1;
    uint64_t seq = 0;
    const auto scene = [](int pos) { // squares of all greys sliding by
        std::vector<uint8_t> p(size_t(W) * H * 4, 255);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const uint32_t h = (uint32_t((x + pos) / 24) * 73856093u) ^ (uint32_t(y / 24) * 19349663u);
                std::fill_n(&p[(size_t(y) * W + x) * 4], 3, uint8_t(40 + (h * 2654435761u >> 24) % 176));
            }
        return p;
    };
    const auto give = [&](const std::vector<uint8_t>& p) {
        gpu.Upload(p);
        pv::FrameTiming t;
        t.seq = ++seq;
        t.tArrival = int64_t(seq);
        fg.Process(gpu.frame.Get(), gpu.frameSrv.Get(), W, H, Signature(p), t);
        fg.AfterPresent();
    };
    const auto icon = [](std::vector<uint8_t> p, bool on) {
        for (int y = 20; y < 44; ++y)
            for (int x = 600; x < 624; ++x) std::fill_n(&p[(size_t(y) * W + x) * 4], 3, uint8_t(on ? 250 : 10));
        return p;
    };
    int pos = 0, bad = 0;
    const auto expect = [&](const char* what, uint64_t all, uint64_t details, uint64_t parts) {
        static pv::FrameGen::Doubles before;
        const auto d = fg.DoublePictures();
        const bool ok = d.all - before.all == all && d.details - before.details == details && d.parts - before.parts == parts;
        std::printf("%-34s : %llu images coup sur coup, %llu details, %llu coupees%s\n", what, (unsigned long long)(d.all - before.all),
            (unsigned long long)(d.details - before.details), (unsigned long long)(d.parts - before.parts), ok ? "" : "   ERREUR");
        bad += !ok;
        before = d;
    };
    for (int i = 0; i < 20; ++i) {
        const auto p = scene(pos += 14);
        give(p);
        give(p);
    }
    expect("jeu a 30 images/s", 0, 0, 0);
    for (int i = 0; i < 10; ++i) {
        const auto p = scene(pos += 14);
        give(icon(p, i & 1));
        give(icon(p, !(i & 1)));
    }
    expect("une icone clignote a 60", 10, 10, 0);
    for (int i = 0; i < 6; ++i) {
        const auto p = scene(pos += 14), next = scene(pos + 14);
        auto half = p;
        std::copy(next.begin(), next.begin() + half.size() / 3, half.begin()); // the console began the next one
        give(p);
        give(half);
    }
    expect("images coupees en deux", 11, 0, 11); // each half picture, and the whole one after it
    for (int i = 0; i < 8; ++i) give(scene(pos += 7));
    std::printf("vrai passage a 60 images/s            : %llu details\n", (unsigned long long)(fg.DoublePictures().details - 10));
    bad += fg.DoublePictures().details != 10;
    std::printf(bad ? "%d ERREUR(S)\n" : "tout est correct\n", bad);
    return bad ? 1 : 0;
}

// RIFE's motion as written for the predictor mode (see below).
bool LoadMotion(const std::string& path, std::vector<uint16_t>& planes, pv::SceneLayers::Flow& flow)
{
    FILE* f = nullptr;
    uint32_t d[4]{};
    if (fopen_s(&f, path.c_str(), "rb") || !f) return false;
    if (std::fread(d, 4, 4, f) == 4) planes.resize(size_t(d[2]) * d[3] * 4);
    const bool read = d[0] && !planes.empty() && std::fread(planes.data(), 2, planes.size(), f) == planes.size();
    std::fclose(f);
    flow = {planes.data(), d[2], d[3], d[0], d[1], float(W) / float(std::max(1u, d[0])), float(H) / float(std::max(1u, d[1]))};
    return read;
}

// fgtest layers <dir>: how long SceneLayers takes on m00.bin, m01.bin... (CPU only).
int LayersMain(const wchar_t* dirW)
{
    char dir[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, dirW, -1, dir, MAX_PATH, nullptr, nullptr);
    std::vector<std::vector<uint16_t>> planes(32);
    std::vector<pv::SceneLayers::Flow> flows(32);
    size_t n = 0;
    while (n < planes.size() && LoadMotion(std::format("{}\\m{:02}.bin", dir, n), planes[n], flows[n])) ++n;
    if (n < 2) return 1;
    pv::SceneLayers layers;
    std::vector<double> ms;
    for (int i = 0; i < 400; ++i) {
        const int64_t t0 = pv::time::Now();
        layers.Update(flows[i % n], true, 2);
        ms.push_back(pv::time::ToMs(pv::time::Now() - t0));
    }
    std::sort(ms.begin(), ms.end());
    std::printf("tri des mouvements : %.2f ms en general, %.2f ms pour les 1 %% les plus lents (%d x %d cases)\n", ms[ms.size() / 2],
        ms[ms.size() * 99 / 100], layers.Cols(), layers.Rows());
    return 0;
}

// layers=1: also what the predictor took for the front (red), for the surroundings of something in front (blue), and how
// far the scenery moves (green: 100 pixels or more).
bool g_layers = false;
void SaveLayers(Gpu& gpu, const pv::Predictor& predictor, const std::string& path)
{
    ComPtr<ID3D11Resource> res;
    predictor.OutlineForTest()->GetResource(&res);
    D3D11_TEXTURE2D_DESC td{};
    ComPtr<ID3D11Texture2D> tex, staging;
    res.As(&tex);
    tex->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(gpu.dev->CreateTexture2D(&td, nullptr, &staging))) return;
    gpu.ctx->CopyResource(staging.Get(), tex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(gpu.ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
    const auto& l = predictor.Layers();
    std::vector<uint8_t> p(size_t(W) * H * 4, 255);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const float* s = &l.Scene()[(size_t(y * l.Rows() / H) * l.Cols() + x * l.Cols() / W) * 4];
            uint8_t* q = &p[(size_t(y) * W + x) * 4];
            q[0] = (static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch)[x];
            q[1] = uint8_t(std::min(255.0f, std::sqrt(s[0] * s[0] + s[1] * s[1]) * 2.55f));
            q[2] = uint8_t(255.0f * s[2]);
        }
    gpu.ctx->Unmap(staging.Get(), 0);
    SavePpm(path, p);
}

// fgtest predictor <dir> [warp=1] [step=<share>]: the prediction's drawing alone, without RIFE, on a run of game pictures:
// dir\\p00.ppm, p01.ppm... and RIFE's motion from each to the next, m00.bin, m01.bin... (width, height, padded width,
// padded height as uint32, then the 4 planes in fp16). Writes o01.ppm (after p01), o02.ppm... and compares them with
// t01.ppm... (the true pictures at that moment) when they are there. warp=1: on the CPU (Windows' software D3D11).
int PredictorMain(const wchar_t* dirW, bool warp)
{
    char dir[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, dirW, -1, dir, MAX_PATH, nullptr, nullptr);
    const auto name = [&](char kind, int i, const char* ext) { return std::format("{}\\{}{:02}.{}", dir, kind, i, ext); };
    std::vector<uint8_t> pic, truth;
    int w = 0, h = 0;
    if (!LoadPpm(name('p', 0, "ppm"), pic, w, h)) {
        std::printf("p00.ppm illisible\n");
        return 1;
    }
    W = w;
    H = h;
    Gpu gpu;
    pv::Predictor predictor;
    if (!gpu.Init(warp) || !predictor.Init(gpu.dev.Get(), gpu.ctx.Get())) return 1;
    D3D11_TEXTURE2D_DESC td{};
    gpu.frame->GetDesc(&td);
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    ComPtr<ID3D11Texture2D> tex[3];
    ComPtr<ID3D11ShaderResourceView> srv[3];
    ComPtr<ID3D11UnorderedAccessView> out;
    for (int i = 0; i < 3; ++i) {
        if (FAILED(gpu.dev->CreateTexture2D(&td, nullptr, &tex[i]))) return 1;
        gpu.dev->CreateShaderResourceView(tex[i].Get(), nullptr, &srv[i]);
    }
    gpu.dev->CreateUnorderedAccessView(tex[2].Get(), nullptr, &out);
    ComPtr<ID3D11Query> disjoint, from, mid, to;
    D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    gpu.dev->CreateQuery(&qd, &disjoint);
    qd.Query = D3D11_QUERY_TIMESTAMP;
    gpu.dev->CreateQuery(&qd, &from);
    gpu.dev->CreateQuery(&qd, &mid);
    gpu.dev->CreateQuery(&qd, &to);
    double sumCpu = 0, sumPair = 0, sumDraw = 0;
    int n = 0;
    for (int i = 0; i == 0 || LoadPpm(name('p', i, "ppm"), pic, w, h); ++i) {
        if (w != W || h != H) return 1;
        ID3D11Texture2D* b = tex[i & 1].Get();
        gpu.ctx->UpdateSubresource(b, 0, nullptr, pic.data(), W * 4, 0);
        predictor.AddPicture(srv[i & 1].Get(), W, H);
        if (!i) continue;
        std::vector<uint16_t> planes;
        pv::SceneLayers::Flow flow;
        if (!LoadMotion(name('m', i - 1, "bin"), planes, flow)) return 1;
        gpu.ctx->Begin(disjoint.Get());
        gpu.ctx->End(from.Get());
        const int64_t t0 = pv::time::Now();
        const bool ok = predictor.SetMotion(srv[1 - (i & 1)].Get(), srv[i & 1].Get(), flow, i > 1, 2);
        const double cpu = pv::time::ToMs(pv::time::Now() - t0);
        gpu.ctx->End(mid.Get());
        if (ok) predictor.Draw(srv[1 - (i & 1)].Get(), srv[i & 1].Get(), g_step, out.Get());
        gpu.ctx->End(to.Get());
        gpu.ctx->End(disjoint.Get());
        const auto shown = gpu.Read(srv[2].Get());
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        UINT64 t[3]{};
        while (gpu.ctx->GetData(disjoint.Get(), &dj, sizeof dj, 0) == S_FALSE) Sleep(0);
        gpu.ctx->GetData(from.Get(), &t[0], 8, 0);
        gpu.ctx->GetData(mid.Get(), &t[1], 8, 0);
        gpu.ctx->GetData(to.Get(), &t[2], 8, 0);
        const double tick = dj.Frequency ? 1000.0 / double(dj.Frequency) : 0;
        if (!ok) {
            std::printf("image %d : pas de prediction\n", i);
            return 1;
        }
        SavePpm(name('o', i, "ppm"), shown);
        if (g_layers) SaveLayers(gpu, predictor, name('c', i, "ppm"));
        std::printf("image %2d : part %.2f, processeur %.2f ms, carte %.2f + %.2f ms", i, predictor.Layers().Share(), cpu,
            double(t[1] - t[0]) * tick, double(t[2] - t[1]) * tick);
        if (LoadPpm(name('t', i, "ppm"), truth, w, h) && w == W && h == H)
            std::printf(", prediction %.2f dB, image tenue %.2f dB", Psnr(shown, truth), Psnr(pic, truth));
        std::printf("\n");
        if (i > 1) {
            sumCpu += cpu;
            sumPair += double(t[1] - t[0]) * tick;
            sumDraw += double(t[2] - t[1]) * tick;
            ++n;
        }
    }
    const auto& l = predictor.Layers();
    if (n) std::printf("moyenne : processeur %.2f ms, carte %.2f + %.2f ms, mouvement bien devine %.0f %%\n", sumCpu / n, sumPair / n, sumDraw / n,
        l.Moved() > 0 ? 100.0 * (1.0 - l.Missed() / l.Moved()) : 0.0);
    return 0;
}

// One capture frame through FrameGen, as PassView does it while it waits for the screen. Returns what goes on screen.
std::vector<uint8_t> ShowFrame(Gpu& gpu, pv::FrameGen& fg, const std::vector<uint8_t>& pic, const pv::FrameSignature& sig,
    const pv::FrameTiming& t, pv::FrameGen::Output& out)
{
    gpu.Upload(pic);
    out = fg.Process(gpu.frame.Get(), gpu.frameSrv.Get(), W, H, sig, t);
    if (out.inBetweenDue) {
        for (int i = 0; i < 100 && !fg.TryFlush(); ++i) Sleep(1);
        out = fg.FinishInBetween(gpu.frameSrv.Get(), t, 2000.0);
    }
    auto shown = gpu.Read(out.srv);
    fg.AfterPresent();
    return shown;
}

bool LoadJpeg(const std::string& path, std::vector<uint8_t>& rgba, int& w, int& h)
{
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") || !f) return false;
    std::vector<uint8_t> data;
    uint8_t part[65536];
    for (size_t n; (n = std::fread(part, 1, sizeof part, f)) > 0;) data.insert(data.end(), part, part + n);
    std::fclose(f);
    tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
    bool ok = tj && tj3DecompressHeader(tj, data.data(), data.size()) == 0;
    if (ok) {
        w = tj3Get(tj, TJPARAM_JPEGWIDTH);
        h = tj3Get(tj, TJPARAM_JPEGHEIGHT);
        rgba.resize(size_t(w) * h * 4);
        ok = tj3Decompress8(tj, data.data(), data.size(), rgba.data(), 0, TJPF_RGBA) == 0;
    }
    tj3Destroy(tj);
    return ok;
}

void SaveJpeg(const std::string& path, const std::vector<uint8_t>& rgba)
{
    tjhandle tj = tj3Init(TJINIT_COMPRESS);
    unsigned char* data = nullptr;
    size_t size = 0;
    FILE* f = nullptr;
    if (tj && tj3Set(tj, TJPARAM_QUALITY, 97) == 0 && tj3Set(tj, TJPARAM_SUBSAMP, TJSAMP_444) == 0 &&
        tj3Compress8(tj, rgba.data(), W, 0, H, TJPF_RGBA, &data, &size) == 0 && !fopen_s(&f, path.c_str(), "wb") && f) {
        std::fwrite(data, 1, size, f);
        std::fclose(f);
    }
    tj3Free(data);
    tj3Destroy(tj);
}

// A small texture's bytes, added to a file: width, height, bytes per pixel (int32), then the pixels.
void DumpTexture(Gpu& gpu, ID3D11ShaderResourceView* srv, FILE* f)
{
    ComPtr<ID3D11Resource> res;
    ComPtr<ID3D11Texture2D> tex, staging;
    if (!srv || !f) return;
    srv->GetResource(&res);
    res.As(&tex);
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(gpu.dev->CreateTexture2D(&td, nullptr, &staging))) return;
    gpu.ctx->CopyResource(staging.Get(), tex.Get());
    if (FAILED(gpu.ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
    const int size = td.Format == DXGI_FORMAT_R8_UNORM ? 1 : td.Format == DXGI_FORMAT_R16_FLOAT ? 2 : td.Format == DXGI_FORMAT_R16G16_FLOAT ? 4 : 8;
    const int head[3] = {int(td.Width), int(td.Height), size};
    std::fwrite(head, 4, 3, f);
    for (UINT y = 0; y < td.Height; ++y) std::fwrite(static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, size, td.Width, f);
    gpu.ctx->Unmap(staging.Get(), 0);
}

// fgtest play <dir> jpeg=1 from=<n> count=<n> out=<dir>: the same on a recording of a card at 60 images/s, its frames as they
// came (dir\\f00000.jpg, f00001.jpg...: PassView --dump-jpeg makes them). Writes what was drawn for frame n to oNNNNN.jpg.
// truth=1: dir holds a game at 60 images/s. One picture in two is played, each sent twice, and the others tell how good
// the predictions are.
int g_from = 0, g_count = 100000;
bool g_truth = false;
int PlayCardMain(const std::string& dir, const std::string& out)
{
    const auto name = [](const std::string& d, char kind, int i) { return std::format("{}\\{}{:05}.jpg", d, kind, i); };
    std::vector<uint8_t> pic;
    if (!LoadJpeg(name(dir, 'f', g_from), pic, W, H)) return 1;
    Gpu gpu;
    pv::FrameGen fg;
    pv::RifeEngine rife;
    if (!gpu.Init() || !fg.Init(gpu.dev.Get(), gpu.ctx.Get()) || !StartRife(rife)) return 1;
    fg.SetRife(&rife);
    fg.SetCompressedSource(true);
    fg.SetPredict(true);
    fg.SetDeferredStore(true);
    fg.SetPacedByDisplay(true);
    int drawn = 0, w = 0, h = 0;
    FILE *motion = nullptr, *display = nullptr;
    fopen_s(&display, (out + "\\display.bin").c_str(), "wb");
    fopen_s(&motion, (out + "\\motion.bin").c_str(), "wb");
    double sumP = 0, sumHeld = 0;
    int worse = 0;
    for (int i = g_from; i < g_from + g_count && LoadJpeg(name(dir, 'f', g_truth ? i & ~1 : i), pic, w, h) && w == W && h == H; ++i) {
        pv::FrameTiming t;
        t.seq = uint64_t(i) + 100;
        t.tArrival = int64_t(t.seq);
        pv::FrameGen::Output o;
        const auto shown = ShowFrame(gpu, fg, pic, Signature(pic), t, o);
        if (!o.generated) continue;
        SaveJpeg(name(out, 'o', i), shown);
        ++drawn;
        if (std::vector<uint8_t> truth; g_truth && LoadJpeg(name(dir, 'f', i), truth, w, h)) {
            const double p = Psnr(shown, truth), held = Psnr(pic, truth);
            sumP += p;
            sumHeld += held;
            worse += p < held - 0.1;
        }
        // What the layers made of it: the frame, the share, the grid's size, the scenery's motion (4 floats per cell).
        const pv::SceneLayers& l = fg.PredictorForTest().Layers();
        const float head[4] = {float(i), l.Share(), float(l.Cols()), float(l.Rows())};
        if (motion) {
            std::fwrite(head, 4, 4, motion);
            std::fwrite(l.Scene().data(), 4, l.Scene().size(), motion);
            std::fwrite(l.Front().data(), 4, l.Front().size(), motion);
            DumpTexture(gpu, fg.PredictorForTest().DisplayForTest(), display);
            DumpTexture(gpu, fg.PredictorForTest().CutForTest(), display);
            if (g_layers) { // layers=1: what stays in place to the pixel, as a picture of its own
                FILE* x = nullptr;
                if (!fopen_s(&x, std::format("{}\\x{:05}.bin", out, i).c_str(), "wb")) {
                    DumpTexture(gpu, fg.PredictorForTest().FixedForTest(), x);
                    DumpTexture(gpu, fg.PredictorForTest().PanelsForTest(), x);
                    std::fclose(x);
                }
            }
        }
    }
    if (motion) std::fclose(motion);
    if (display) std::fclose(display);
    if (g_truth && drawn)
        std::printf("prediction %.3f dB, image tenue %.3f dB, moins bonne que tenue %d fois\n", sumP / drawn, sumHeld / drawn, worse);
    std::printf("%d images dessinees, RIFE en retard ou refuse %llu, mouvement bien devine %.0f %%\n", drawn,
        static_cast<unsigned long long>(fg.RifeLate()),
        fg.PredictMoved() > 0 ? 100.0 * (1.0 - fg.PredictMissed() / fg.PredictMoved()) : 0.0);
    return drawn ? 0 : 1;
}

// fgtest play <dir>: "Fluidité : Prédiction" with the real RIFE on a run of real game pictures at 30 images/s, each sent
// twice: dir\\p00.ppm, p01.ppm... They are played backwards first (generation takes a few pictures to start), then
// forwards: writes each prediction to o01.ppm, o02.ppm... and compares it with t01.ppm... (the true pictures at that moment).
int PlayMain(const wchar_t* dirW)
{
    char dir[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, dirW, -1, dir, MAX_PATH, nullptr, nullptr);
    const auto name = [&](char kind, int i) { return std::format("{}\\{}{:02}.ppm", dir, kind, i); };
    std::vector<std::vector<uint8_t>> pics;
    int w = 0, h = 0;
    for (std::vector<uint8_t> p; LoadPpm(name('p', int(pics.size())), p, w, h); pics.push_back(p)) {
        if (!pics.empty() && (w != W || h != H)) return 1;
        W = w;
        H = h;
    }
    const int n = int(pics.size());
    if (n < 8) {
        std::printf("il faut au moins 8 images\n");
        return 1;
    }
    Gpu gpu;
    pv::FrameGen fg;
    pv::RifeEngine rife;
    if (!gpu.Init() || !fg.Init(gpu.dev.Get(), gpu.ctx.Get()) || !StartRife(rife)) return 1;
    fg.SetRife(&rife);
    fg.SetPredict(true);
    fg.SetDeferredStore(true);
    fg.SetPacedByDisplay(true);
    uint64_t seq = 100;
    double sumP = 0, sumH = 0;
    int shownCount = 0, missing = 0;
    for (int i = 1 - n; i < n; ++i) {
        const auto& pic = pics[std::abs(i)];
        const auto sig = Signature(pic);
        for (int f = 0; f < 2; ++f) {
            pv::FrameTiming t;
            t.seq = ++seq;
            t.tArrival = int64_t(seq);
            pv::FrameGen::Output out;
            const auto shown = ShowFrame(gpu, fg, pic, sig, t, out);
            if (!f || i < 1) continue;
            SavePpm(name('o', i), shown);
            missing += !out.generated;
            std::vector<uint8_t> truth;
            if (!LoadPpm(name('t', i), truth, w, h) || w != W || h != H) continue;
            const double p = Psnr(shown, truth), held = Psnr(pic, truth);
            std::printf("image %2d : %s, prediction %.2f dB, image tenue %.2f dB\n", i, out.generated ? "generee" : "PAS GENEREE", p, held);
            sumP += p;
            sumH += held;
            ++shownCount;
        }
    }
    std::printf("moyenne : prediction %.2f dB, image tenue %.2f dB, %d non generee(s), RIFE en retard %llu\n", sumP / std::max(1, shownCount),
        sumH / std::max(1, shownCount), missing, static_cast<unsigned long long>(fg.RifeLate()));
    return missing ? 1 : 0;
}

// fgtest predictseq <background.jpg>: "Fluidité : Prédiction" on a made-up game, capture frame by capture frame, as
// PassView sees it: a steady camera, a late game picture, two pictures in a row, a stop (a pause menu), then the
// camera again. Checks what each frame shows; returns 1 when something is not as it should be. paced=0: without
// VSync.
int PredictSeqMain(const wchar_t* bgPath, bool paced)
{
    Image bg;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (!LoadImage(bgPath, bg)) return 1;
    Gpu gpu;
    pv::FrameGen fg;
    pv::RifeEngine rife;
    if (!gpu.Init() || !fg.Init(gpu.dev.Get(), gpu.ctx.Get()) || !StartRife(rife)) return 1;
    fg.SetRife(&rife);
    fg.TuningParams().rifeWaitMs = 2000.0f;
    fg.SetPredict(true);
    fg.SetDeferredStore(true);
    fg.SetPacedByDisplay(paced);
    // Game pictures: capture frames each one stays, and how far the game moved since the one before.
    struct Pic {
        int frames;
        float moved;
        const char* what;
    };
    std::vector<Pic> game;
    for (int i = 0; i < 14; ++i) game.push_back({2, 1.0f, "regulier"});
    game.push_back({3, 1.0f, "en retard"});
    for (int i = 0; i < 3; ++i) game.push_back({2, 1.0f, "apres le retard"});
    game.push_back({1, 1.0f, "deux d'affilee"});
    for (int i = 0; i < 4; ++i) game.push_back({2, 1.0f, "apres les deux"});
    game.push_back({30, 1.0f, "arret"});
    for (int i = 0; i < 6; ++i) game.push_back({2, 1.0f, "reprise"});
    int bad = 0;
    auto check = [&](bool ok, const std::string& what) {
        if (!ok) {
            ++bad;
            std::printf("  ERREUR : %s\n", what.c_str());
        }
    };
    uint64_t seq = 100;
    float pos = 0;
    double sumP = 0, sumH = 0, sumText = 0, sumHud = 0;
    int nP = 0, nText = 0;
    for (size_t k = 0; k < game.size(); ++k) {
        pos += game[k].moved;
        const auto pic = Render(bg, bg, pos, 1e9f);
        const auto sig = Signature(pic);
        const auto half = Render(bg, bg, pos + 0.5f, 1e9f);
        std::string line;
        for (int f = 0; f < game[k].frames; ++f) {
            pv::FrameTiming t;
            t.seq = ++seq;
            t.tArrival = int64_t(k) + 1;
            pv::FrameGen::Output out;
            const auto shown = ShowFrame(gpu, fg, pic, sig, t, out);
            const bool real = shown == pic;
            line += out.generated ? "P" : real ? "R" : "=";
            const std::string where = std::string(game[k].what) + ", image " + std::to_string(k) + ", trame " + std::to_string(f);
            if (f == 0) check(real && out.showsReal, where + " : la nouvelle image n'est pas montree tout de suite");
            else check(!out.showsReal || !fg.Active(), where + " : une copie compte comme une nouvelle image");
            if (f == 1 && k >= 6 && game[k].frames == 2 && std::string(game[k].what) == "regulier") {
                check(out.generated, where + " : pas de prediction");
                const double p = Psnr(shown, half), h = Psnr(pic, half);
                if (k == size_t(g_saveK)) { // savek=N: that prediction and the truth, for a look
                    SavePpm(g_outName + "_prediction.ppm", shown);
                    SavePpm(g_outName + "_truth.ppm", half);
                }
                sumP += p;
                sumH += h;
                ++nP;
                check(p > h + 3.0, where + " : prediction a " + std::to_string(p) + " dB, image tenue a " + std::to_string(h));
                if (k >= 10) { // the overlays are known after a few pictures
                    sumText += Psnr(shown, half, kTextX0 - 4, kTextY0 - 4, kTextX1 + 4, kTextY1 + 4);
                    sumHud += Psnr(shown, half, 60, 50, 520, 170);
                    ++nText;
                }
            }
            if (f == 2 && game[k].frames == 3) {
                const auto next = Render(bg, bg, pos + 1.0f, 1e9f);
                check(out.generated, where + " : rien de nouveau pour l'image en retard");
                check(Psnr(shown, next) > Psnr(half, next), where + " : l'image en retard n'avance pas");
            }
            if (game[k].frames == 30 && f >= 20) check(real, where + " : le jeu est arrete, la vraie image doit etre revenue");
        }
        std::printf("%s ", line.c_str());
    }
    std::printf("\n  Camera reguliere : prediction %.2f dB, image tenue %.2f dB\n", sumP / std::max(1, nP), sumH / std::max(1, nP));
    std::printf("  Texte fixe : %.2f dB, HUD : %.2f dB\n", sumText / std::max(1, nText), sumHud / std::max(1, nText));
    std::printf("  Mouvement bien devine : %.0f %%, images restees une fois de plus : %llu, RIFE en retard ou refuse : %llu "
                "(resultats abimes : %llu)\n",
        fg.PredictMoved() > 0 ? 100.0 * (1.0 - fg.PredictMissed() / fg.PredictMoved()) : 0.0,
        static_cast<unsigned long long>(fg.Held()), static_cast<unsigned long long>(fg.RifeLate()),
        static_cast<unsigned long long>(rife.InvalidResults()));
    std::printf(bad ? "%d ERREUR(S)\n" : "tout est correct\n", bad);
    return bad ? 1 : 0;
}

// fgtest flows <dir> [t=<timestep>] : RIFE's raw output for dir\previous.ppm and dir\next.ppm (shrunk to the
// work size on the CPU, 2x2 box), written to dir\flows.bin: width, height, padded width, padded height
// (4 x uint32), then the 4 motion planes and the mask plane as float32. For studying other uses of the
// motion (extrapolation) outside the app.
uint16_t FloatToHalf(float f)
{
    const uint32_t x = std::bit_cast<uint32_t>(f);
    const uint32_t sign = (x >> 16) & 0x8000u;
    int32_t e = static_cast<int32_t>((x >> 23) & 0xFF) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) return static_cast<uint16_t>(sign); // tiny: 0 (inputs are 0..1)
    if (e >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    uint32_t h = sign | (static_cast<uint32_t>(e) << 10) | (m >> 13);
    if (m & 0x1000u) ++h; // round half up
    return static_cast<uint16_t>(h);
}

float HalfToFloat(uint16_t h)
{
    const uint32_t sign = (h & 0x8000u) << 16;
    const uint32_t e = (h >> 10) & 0x1F, m = h & 0x3FF;
    if (e == 0) return std::bit_cast<float>(sign) + (m ? std::ldexp(static_cast<float>(m), -24) : 0.0f);
    if (e == 31) return std::bit_cast<float>(sign | 0x7F800000u | (m << 13));
    return std::bit_cast<float>(sign | ((e - 15 + 127) << 23) | (m << 13));
}

int FlowsMain(const wchar_t* dirW, float t)
{
    char dir[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, dirW, -1, dir, MAX_PATH, nullptr, nullptr);
    const std::string base = std::string(dir) + "\\";
    std::vector<uint8_t> a, b;
    int wa = 0, ha = 0, wb = 0, hb = 0;
    if (!LoadPpm(base + "previous.ppm", a, wa, ha) || !LoadPpm(base + "next.ppm", b, wb, hb) || wa != wb || ha != hb) {
        std::printf("cannot load previous.ppm / next.ppm\n");
        return 1;
    }
    pv::RifeEngine rife;
    if (!StartRife(rife)) return 1;
    uint32_t w = 0, h = 0;
    rife.WorkSize(static_cast<uint32_t>(wa), static_cast<uint32_t>(ha), w, h);
    const uint32_t pw = rife.Padded(w), ph = rife.Padded(h);
    auto shrink = [&](const std::vector<uint8_t>& src, std::vector<uint16_t>& planes) {
        planes.assign(size_t(pw) * ph * 3, 0);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                // Box over the source pixels this work pixel covers.
                const int x0 = int(uint64_t(x) * wa / w), x1 = std::max(x0 + 1, int(uint64_t(x + 1) * wa / w));
                const int y0 = int(uint64_t(y) * ha / h), y1 = std::max(y0 + 1, int(uint64_t(y + 1) * ha / h));
                float sum[3] = {};
                for (int yy = y0; yy < y1; ++yy)
                    for (int xx = x0; xx < x1; ++xx)
                        for (int c = 0; c < 3; ++c) sum[c] += src[(size_t(yy) * wa + xx) * 4 + c];
                const float n = float((x1 - x0) * (y1 - y0)) * 255.0f;
                for (int c = 0; c < 3; ++c) planes[size_t(c) * pw * ph + size_t(y) * pw + x] = FloatToHalf(sum[c] / n);
            }
    };
    pv::RifeEngine::Job job;
    job.id = 1;
    job.width = w;
    job.height = h;
    job.timestep = t;
    shrink(a, job.a);
    shrink(b, job.b);
    rife.Submit(job);
    pv::RifeEngine::Result r;
    if (!rife.Take(1, r, 5000.0) || r.flow.size() != size_t(pw) * ph * 4) {
        std::printf("pas de resultat RIFE\n");
        return 1;
    }
    FILE* f = nullptr;
    if (fopen_s(&f, (base + "flows.bin").c_str(), "wb") || !f) return 1;
    const uint32_t head[4] = {w, h, pw, ph};
    std::fwrite(head, sizeof head, 1, f);
    std::vector<float> plane(size_t(pw) * ph);
    for (int p = 0; p < 5; ++p) {
        const uint16_t* src = p < 4 ? r.flow.data() + size_t(p) * pw * ph : r.mask.data();
        for (size_t i = 0; i < plane.size(); ++i) plane[i] = HalfToFloat(src[i]);
        std::fwrite(plane.data(), sizeof(float), plane.size(), f);
    }
    std::fclose(f);
    std::printf("flows.bin ecrit : %ux%u (planes %ux%u), t=%.2f, %.1f ms, %zu valeur(s) invalide(s)\n", w, h, pw, ph, t, r.ms,
        r.invalid);
    return 0;
}

// fgtest cadence: the detection of the game's pace (pv::Cadence) against simulated games, seen frame by
// frame as a 60 Hz capture card sends them. No GPU. Returns 1 when one of them is not as expected.
// The detection of PassView 1.3.4 and before runs on the same games, for comparison.
struct Game {
    const char* name;
    // The scene at captured frame f: which game picture it is, and how far the scene has moved (brightness levels).
    void (*at)(int f, int& picture, double& moved);
    double noise;      // difference between two copies (compressed pictures)
    float minLimit;    // Cadence::SetMinLimit
    int minStarts, maxStarts;
    double minActive, maxActive; // share of the time generation must be on
};

constexpr int kCadenceFrames = 60 * 60; // a minute

// Games told frame by frame: is captured frame f a new picture? The scene moves 25 levels per picture.
template <bool (*Fresh)(int)>
void Sequence(int f, int& p, double& m)
{
    static std::vector<int> pictures;
    if (pictures.empty()) {
        int n = 0;
        for (int i = 0; i < kCadenceFrames; ++i) pictures.push_back(n += Fresh(i) ? 1 : 0);
    }
    p = pictures[std::clamp(f, 0, kCadenceFrames - 1)];
    m = p * 25.0;
}

uint32_t g_seed = 12345;
int Random(int lo, int hi) // deterministic: the same games every run
{
    g_seed = g_seed * 1664525u + 1013904223u;
    return lo + static_cast<int>((g_seed >> 8) % static_cast<uint32_t>(hi - lo + 1));
}

// A game at 30 images/s whose frames come out at once now and then, for 5 to 9 captured frames (the
// pattern of a player's log: "NNNNNNNNNcNcNcNc"), every 0.5 to 2 s.
bool BurstsFresh(int f)
{
    static std::vector<bool> fresh;
    if (fresh.empty()) {
        g_seed = 777;
        int i = 0;
        while (i < kCadenceFrames) {
            for (int k = Random(30, 120); k > 0 && i < kCadenceFrames; --k, ++i) fresh.push_back(i % 2 == 0);
            for (int k = Random(5, 9); k > 0 && i < kCadenceFrames; --k, ++i) fresh.push_back(true);
        }
    }
    return fresh[f];
}
// The same with a burst of 9 every second.
bool Burst9Fresh(int f) { const int s = f % 60; return s < 9 || s % 2 == 1; }
// A game at 30 images/s with short moments without motion (0.2 to 1 s) every 1 to 3 s ("cccccccccccNcNcN").
bool ShortStillsFresh(int f)
{
    static std::vector<bool> fresh;
    if (fresh.empty()) {
        g_seed = 4242;
        int i = 0;
        while (i < kCadenceFrames) {
            for (int k = Random(60, 180); k > 0 && i < kCadenceFrames; --k, ++i) fresh.push_back(i % 2 == 0);
            for (int k = Random(12, 60); k > 0 && i < kCadenceFrames; --k, ++i) fresh.push_back(false);
        }
    }
    return fresh[f];
}
// A menu at 60 images/s for 3 s, then the game at 30 images/s for 9 s.
bool MenuFresh(int f) { const int s = f % 720; return s < 180 || s % 2 == 0; }
// A game whose pace wanders between 40 and 50 images/s.
bool Wander40Fresh(int f)
{
    static std::vector<bool> fresh;
    if (fresh.empty()) {
        g_seed = 99;
        double t = 0;
        int last = -1;
        while (static_cast<int>(fresh.size()) < kCadenceFrames) {
            t += 60.0 / Random(40, 50); // captured frames until the next game picture
            const int at = static_cast<int>(t);
            while (static_cast<int>(fresh.size()) < std::min(at, kCadenceFrames)) fresh.push_back(false);
            if (at != last && at < kCadenceFrames) fresh.push_back(true);
            last = at;
        }
    }
    return fresh[f];
}
// A game at 30 images/s with uneven frame pacing: now and then a picture stays 3 frames and the next one 1.
bool PacingFresh(int f)
{
    static std::vector<bool> fresh;
    if (fresh.empty()) {
        g_seed = 31337;
        while (static_cast<int>(fresh.size()) < kCadenceFrames) {
            for (int k = Random(5, 30); k > 0; --k) fresh.insert(fresh.end(), {true, false});
            fresh.insert(fresh.end(), {true, false, false, true});
        }
        fresh.resize(kCadenceFrames);
    }
    return fresh[f];
}

// PassView 1.3.4's detection, for comparison: a copy when at most one block changed by more than 10 levels.
struct OldCadence {
    uint32_t history = 0;
    uint64_t seen = 0;
    bool active = false;
    bool Add(bool dup) // returns true when generation starts
    {
        history = (history << 1) | (dup ? 1u : 0u);
        ++seen;
        const int window = static_cast<int>(std::min<uint64_t>(seen, 16));
        const int dups = std::popcount(history & 0xFFFFu);
        const int fresh = window - dups;
        const uint32_t freshBits = ~history & 0xFFu;
        const int fastDups = std::popcount(history & 0xFFu);
        const bool fastRhythm = seen >= 8 && fastDups >= 3 && 8 - fastDups >= 3 && (freshBits & (freshBits >> 1)) == 0;
        const uint32_t dup16 = history & 0xFFFFu, fresh16 = ~history & 0xFFFFu;
        const int rhythm = std::popcount((fresh16 >> 1) & dup16);
        if (!active && ((window >= 16 && dups >= 7 && fresh >= 4 && rhythm >= 6) || fastRhythm)) return active = true;
        if (active && window >= 16 && !fastRhythm && (dups <= 5 || fresh <= 1)) active = false;
        return false;
    }
};

// fgtest cadence <file>: replays a game's pace written one char per captured frame (N = new picture,
// c = copy), as rebuilt from a player's log. Prints how often generation starts and how its pauses last.
int CadenceReplay(const wchar_t* path)
{
    using C = pv::Cadence;
    std::string seq;
    if (FILE* f = _wfopen(path, L"rb")) {
        char buf[1 << 16];
        for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) seq.append(buf, n);
        std::fclose(f);
    }
    if (seq.empty()) {
        std::printf("cannot read the pace file\n");
        return 1;
    }
    C cadence;
    cadence.SetMinLimit(C::kMinLimitRaw);
    double stored = -1e9, moved = 0;
    int starts = 0, fast = 0, still = 0, shortPauses = 0;
    uint64_t active = 0, pausedAt = 0;
    bool paused = false;
    for (size_t f = 0; f < seq.size(); ++f) {
        if (seq[f] == 'N') moved += 25.0;
        const float change = static_cast<float>(std::min(200.0, std::abs(moved - stored)));
        const bool copy = cadence.IsCopy(change);
        if (!copy) stored = moved;
        const C::Event e = cadence.Add(copy, change);
        if (e == C::Event::Started) {
            ++starts;
            if (paused && f - pausedAt < 120) ++shortPauses;
            paused = false;
        } else if (e == C::Event::TooFast || e == C::Event::Still) {
            ++(e == C::Event::TooFast ? fast : still);
            paused = true;
            pausedAt = f;
        }
        active += cadence.Active();
    }
    std::printf("%.0f min : %d demarrages, %d pauses (jeu a plus de 30 i/s : %d, image fixe : %d), dont %d de moins de 2 s, "
                "active %.1f %% du temps\n",
        seq.size() / 59.94 / 60.0, starts, fast + still, fast, still, shortPauses, 100.0 * double(active) / double(seq.size()));
    return 0;
}

int CadenceMain()
{
    using C = pv::Cadence;
    constexpr int kFrames = kCadenceFrames;
    static const Game games[] = {
        {"30 i/s, mouvement rapide", [](int f, int& p, double& m) { p = f / 2; m = p * 40.0; }, 0, C::kMinLimitRaw, 1, 1, 0.99, 1},
        {"30 i/s, mouvement lent", [](int f, int& p, double& m) { p = f / 2; m = p * 4.0; }, 0, C::kMinLimitRaw, 1, 1, 0.95, 1},
        {"30 i/s, lent puis rapide (1 s)", [](int f, int& p, double& m) { p = f / 2; m = p * (f / 60 % 2 ? 30.0 : 4.0) + f / 60 * 1000; }, 0, C::kMinLimitRaw, 1, 1, 0.95, 1},
        {"30 i/s, pauses de 3 s", [](int f, int& p, double& m) { const int s = f % 360; p = f / 360 * 90 + std::min(s, 180) / 2; m = p * 20.0; }, 0, C::kMinLimitRaw, 1, 1, 0.95, 1},
        {"30 i/s, pauses courtes (0,2 a 1 s)", Sequence<ShortStillsFresh>, 0, C::kMinLimitRaw, 1, 1, 0.95, 1},
        {"30 i/s, MJPEG bruite", [](int f, int& p, double& m) { p = f / 2; m = p * 25.0; }, 6, C::kMaxLimit, 1, 1, 0.95, 1},
        {"30 i/s, MJPEG copies exactes, lent", [](int f, int& p, double& m) { p = f / 2; m = p * 6.0; }, 0, C::kMaxLimit, 1, 1, 0.95, 1},
        {"30 i/s, MJPEG copies exactes, lent puis rapide", [](int f, int& p, double& m) { p = f / 2; m = p * (f / 60 % 2 ? 30.0 : 5.0) + f / 60 * 1000; }, 0, C::kMaxLimit, 1, 1, 0.95, 1},
        {"30 i/s, MJPEG bruite (3), lent", [](int f, int& p, double& m) { p = f / 2; m = p * 12.0; }, 3, C::kMaxLimit, 1, 1, 0.95, 1},
        {"60 i/s MJPEG, mouvement lent", [](int f, int& p, double& m) { p = f; m = p * 4.0; }, 0, C::kMaxLimit, 0, 0, 0, 0},
        {"30 i/s, une copie perdue sur 20", [](int f, int& p, double& m) { const int g = f + f / 19; p = g / 2; m = p * 25.0; }, 0, C::kMinLimitRaw, 1, 1, 0.95, 1},
        {"30 i/s, rythme irregulier", Sequence<PacingFresh>, 0, C::kMinLimitRaw, 1, 1, 0.95, 1},
        {"30 i/s, rafales a 60 i/s (0,2 s)", [](int f, int& p, double& m) { const int b = f / 120 * 6 + std::clamp(f % 120 - 108, 0, 12) / 2; p = f / 2 + b; m = p * 25.0; }, 0, C::kMinLimitRaw, 1, 1, 0.95, 1},
        {"30 i/s, rafales de 9 images chaque s", Sequence<Burst9Fresh>, 0, C::kMinLimitRaw, 1, 1, 0.95, 1},
        {"30 i/s, rafales de 5-9 images (journal)", Sequence<BurstsFresh>, 0, C::kMinLimitRaw, 1, 1, 0.95, 1},
        {"24 i/s", [](int f, int& p, double& m) { p = f * 2 / 5; m = p * 30.0; }, 0, C::kMinLimitRaw, 1, 1, 0.95, 1},
        {"20 i/s", [](int f, int& p, double& m) { p = f / 3; m = p * 30.0; }, 0, C::kMinLimitRaw, 1, 1, 0.95, 1},
        {"40 i/s", [](int f, int& p, double& m) { p = f * 2 / 3; m = p * 30.0; }, 0, C::kMinLimitRaw, 0, 0, 0, 0},
        {"45 i/s", [](int f, int& p, double& m) { p = f * 3 / 4; m = p * 30.0; }, 0, C::kMinLimitRaw, 0, 0, 0, 0},
        {"40 a 50 i/s, variable", Sequence<Wander40Fresh>, 0, C::kMinLimitRaw, 0, 0, 0, 0},
        {"60 i/s, mouvement rapide", [](int f, int& p, double& m) { p = f; m = p * 30.0; }, 0, C::kMinLimitRaw, 0, 0, 0, 0},
        {"60 i/s, mouvement lent", [](int f, int& p, double& m) { p = f; m = p * 4.0; }, 0, C::kMinLimitRaw, 0, 0, 0, 0},
        {"60 i/s, chutes a 30 i/s (0,15 s)", [](int f, int& p, double& m) { const int s = f % 90; p = f / 90 * 86 + (s < 81 ? s : 81 + (s - 81) / 2); m = p * 30.0; }, 0, C::kMinLimitRaw, 0, 1, 0, 0.05},
        {"30 puis 60 i/s, 1 s chacun", [](int f, int& p, double& m) { const int s = f % 120; p = f / 120 * 90 + (s < 60 ? s / 2 : 30 + s - 60); m = p * 30.0; }, 0, C::kMinLimitRaw, 0, 15, 0, 1},
        {"menu a 60 i/s 3 s, jeu a 30 i/s 9 s", Sequence<MenuFresh>, 0, C::kMinLimitRaw, 4, 5, 0.65, 0.85},
        {"image fixe", [](int, int& p, double& m) { p = 0; m = 0; }, 0, C::kMinLimitRaw, 0, 0, 0, 0},
        {"menu fixe, curseur qui clignote", [](int f, int& p, double& m) { p = f / 15; m = (p % 2) * 40.0; }, 0, C::kMinLimitRaw, 0, 0, 0, 0},
    };
    bool ok = true;
    for (const Game& g : games) {
        C cadence;
        cadence.SetMinLimit(g.minLimit);
        OldCadence old;
        double stored = -1e9, oldStored = -1e9; // the newest picture
        int picture = -1, starts = 0, active = 0, wrong = 0, oldStarts = 0, oldActive = 0;
        for (int f = 0; f < kFrames; ++f) {
            int p = 0;
            double m = 0;
            g.at(f, p, m);
            m += f % 2 ? g.noise : 0.0;
            const float change = static_cast<float>(std::min(200.0, std::abs(m - stored)));
            const bool copy = cadence.IsCopy(change);
            if (f > 4 && copy != (p == picture)) ++wrong;
            if (!copy) stored = m;
            if (cadence.Add(copy, change) == C::Event::Started) ++starts;
            active += cadence.Active();
            const bool oldCopy = std::min(200.0, std::abs(m - oldStored)) <= 10.0;
            if (!oldCopy) oldStored = m;
            oldStarts += old.Add(oldCopy);
            oldActive += old.active;
            picture = p;
        }
        const double share = double(active) / kFrames;
        const bool good = starts >= g.minStarts && starts <= g.maxStarts && share >= g.minActive && share <= g.maxActive;
        ok &= good;
        std::printf("%-6s %-40s demarrages %3d (1.3.4 : %3d), active %3.0f %% du temps (1.3.4 : %3.0f %%), %d images mal reconnues\n",
            good ? "ok" : "ERREUR", g.name, starts, oldStarts, share * 100.0, 100.0 * oldActive / kFrames, wrong);
    }
    return ok ? 0 : 1;
}

// fgtest bench [work=<width>] : RIFE's time per picture at a 30 images/s game's pace (the GPU rests
// between two pictures, as in real use, so its clocks are the real ones).
int g_benchMix = 0; // bench mix=N: every Nth picture at half the work size (as FrameGen in a very fast camera turn)
int g_benchInvalid = 0; // results with infinities / NaNs (RifeEngine::Result::invalid): noise input gives them

int BenchMain()
{
    pv::RifeEngine rife;
    if (!StartRife(rife)) return 1;
    uint32_t w = 0, h = 0;
    rife.WorkSize(1920, 1080, w, h);
    auto makeJob = [&](uint32_t jw, uint32_t jh) {
        const size_t n = size_t(rife.Padded(jw)) * rife.Padded(jh) * 3;
        pv::RifeEngine::Job job;
        job.width = jw;
        job.height = jh;
        job.a.resize(n);
        job.b.resize(n);
        for (size_t i = 0; i < n; ++i) {
            job.a[i] = static_cast<uint16_t>(0x3000 + (i * 2654435761u >> 22)); // half floats, 0.1 .. 0.5
            job.b[i] = static_cast<uint16_t>(0x3000 + ((i + 3) * 2654435761u >> 22));
        }
        return job;
    };
    const pv::RifeEngine::Job job = makeJob(w, h);
    pv::RifeEngine::Job halfJob = makeJob((w + 1) / 2, (h + 1) / 2);
    halfJob.nextWidth = w;
    halfJob.nextHeight = h;
    std::vector<double> ms, msHalf, msAfterHalf;
    bool lastHalf = false;
    pv::RifeEngine::Job j;
    pv::RifeEngine::Result r;
    for (int i = 0; i < 180; ++i) {
        const ULONGLONG t0 = GetTickCount64();
        const bool half = g_benchMix > 0 && i % g_benchMix == g_benchMix - 1;
        j = half ? halfJob : job;
        j.id = i + 1;
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        rife.Submit(j);
        if (!rife.Take(i + 1, r, 1000.0)) return 1;
        if (r.invalid) ++g_benchInvalid;
        QueryPerformanceCounter(&b);
        if (i >= 30) {
            const double t = double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart);
            (half ? msHalf : lastHalf ? msAfterHalf : ms).push_back(t);
        }
        lastHalf = half;
        const ULONGLONG spent = GetTickCount64() - t0;
        if (spent < 33) Sleep(static_cast<DWORD>(33 - spent));
    }
    double sum = 0;
    for (double v : ms) sum += v;
    std::sort(ms.begin(), ms.end());
    if (!ms.empty())
        std::printf("resultats avec valeurs invalides : %d\n", g_benchInvalid);
        std::printf("RIFE %ux%d : moy %.1f ms, mediane %.1f, 95 %% sous %.1f, max %.1f\n", w, int(h), sum / ms.size(),
            ms[ms.size() / 2], ms[ms.size() * 95 / 100], ms.back());
    auto show = [](const char* what, std::vector<double>& v) {
        if (v.empty()) return;
        double s = 0;
        for (double x : v) s += x;
        std::sort(v.begin(), v.end());
        std::printf("%s : moy %.1f ms, max %.1f (%zu images)\n", what, s / v.size(), v.back(), v.size());
    };
    show("  en demi-taille", msHalf);
    show("  juste apres une demi-taille", msAfterHalf);
    return 0;
}

} // namespace

// The renderer's NV12 conversion (VSFullscreen + PSNv12, BT.709 limited range) of a raw yuv420p picture
// (Y plane, then U, then V), with the GPU time of the draw.
int Nv12Main(wchar_t** argv)
{
    auto utf8 = [](const wchar_t* w) {
        char v[MAX_PATH]{};
        WideCharToMultiByte(CP_UTF8, 0, w, -1, v, MAX_PATH, nullptr, nullptr);
        return std::string(v);
    };
    const int w = _wtoi(argv[3]), h = _wtoi(argv[4]);
    const size_t ySize = size_t(w) * h, cSize = size_t(w / 2) * (h / 2);
    std::vector<uint8_t> raw(ySize + 2 * cSize);
    FILE* in = nullptr;
    if (fopen_s(&in, utf8(argv[2]).c_str(), "rb") || !in || std::fread(raw.data(), 1, raw.size(), in) != raw.size()) {
        std::printf("Lecture impossible : %s\n", utf8(argv[2]).c_str());
        return 1;
    }
    std::fclose(in);
    std::vector<uint8_t> uv(cSize * 2);
    for (size_t i = 0; i < cSize; ++i) {
        uv[2 * i] = raw[ySize + i];
        uv[2 * i + 1] = raw[ySize + cSize + i];
    }
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
        return 1;
    D3D11_TEXTURE2D_DESC td{};
    td.MipLevels = td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> yTex, uvTex, outTex, staging;
    ComPtr<ID3D11ShaderResourceView> srv[2];
    td.Width = w;
    td.Height = h;
    td.Format = DXGI_FORMAT_R8_UNORM;
    D3D11_SUBRESOURCE_DATA yInit{raw.data(), UINT(w), 0};
    if (FAILED(dev->CreateTexture2D(&td, &yInit, &yTex))) return 1;
    td.Width = w / 2;
    td.Height = h / 2;
    td.Format = DXGI_FORMAT_R8G8_UNORM;
    D3D11_SUBRESOURCE_DATA uvInit{uv.data(), UINT(w / 2 * 2), 0};
    if (FAILED(dev->CreateTexture2D(&td, &uvInit, &uvTex))) return 1;
    dev->CreateShaderResourceView(yTex.Get(), nullptr, &srv[0]);
    dev->CreateShaderResourceView(uvTex.Get(), nullptr, &srv[1]);
    td.Width = w;
    td.Height = h;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &outTex))) return 1;
    dev->CreateRenderTargetView(outTex.Get(), nullptr, &rtv);
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &staging);
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    dev->CreateVertexShader(g_VSFullscreen, sizeof(g_VSFullscreen), nullptr, &vs);
    dev->CreatePixelShader(g_PSNv12, sizeof(g_PSNv12), nullptr, &ps);
    // ColorParams as Renderer::SetColorParams sets them for BT.709, limited range.
    const float cp[20] = {1.f, 0.f, 1.5748f, 0.f, 1.f, -0.187324f, -0.468124f, 0.f, 1.f, 1.8556f, 0.f, 0.f,
        16.f / 255.f, 255.f / 219.f, 128.f / 255.f, 255.f / 224.f, float(w), float(h), float(w / 2), 0.f};
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof cp;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cbData{cp, 0, 0};
    ComPtr<ID3D11Buffer> cb;
    dev->CreateBuffer(&bd, &cbData, &cb);
    D3D11_SAMPLER_DESC samp{};
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    ComPtr<ID3D11SamplerState> sampler;
    dev->CreateSamplerState(&samp, &sampler);
    ID3D11RenderTargetView* rt = rtv.Get();
    ctx->OMSetRenderTargets(1, &rt, nullptr);
    D3D11_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ID3D11Buffer* cbs = cb.Get();
    ctx->PSSetConstantBuffers(0, 1, &cbs);
    ID3D11ShaderResourceView* srvs[2] = {srv[0].Get(), srv[1].Get()};
    ctx->PSSetShaderResources(0, 2, srvs);
    ID3D11SamplerState* ss = sampler.Get();
    ctx->PSSetSamplers(0, 1, &ss);
    D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    ComPtr<ID3D11Query> disjoint, t0, t1;
    dev->CreateQuery(&qd, &disjoint);
    qd.Query = D3D11_QUERY_TIMESTAMP;
    dev->CreateQuery(&qd, &t0);
    dev->CreateQuery(&qd, &t1);
    for (int i = 0; i < 20; ++i) ctx->Draw(3, 0); // warm-up (clocks up)
    ctx->Begin(disjoint.Get());
    ctx->End(t0.Get());
    for (int i = 0; i < 200; ++i) ctx->Draw(3, 0);
    ctx->End(t1.Get());
    ctx->End(disjoint.Get());
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    while (ctx->GetData(disjoint.Get(), &dj, sizeof dj, 0) != S_OK) Sleep(1);
    UINT64 a = 0, b = 0;
    while (ctx->GetData(t0.Get(), &a, sizeof a, 0) != S_OK) Sleep(1);
    while (ctx->GetData(t1.Get(), &b, sizeof b, 0) != S_OK) Sleep(1);
    ctx->CopyResource(staging.Get(), outTex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return 1;
    FILE* f = nullptr;
    if (fopen_s(&f, utf8(argv[5]).c_str(), "wb") || !f) return 1;
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) std::fwrite(static_cast<uint8_t*>(m.pData) + size_t(m.RowPitch) * y + x * 4, 1, 3, f);
    std::fclose(f);
    ctx->Unmap(staging.Get(), 0);
    std::printf("NV12 %dx%d : %.4f ms GPU par image\n", w, h, double(b - a) / double(dj.Frequency) * 1000.0 / 200.0);
    return 0;
}

// "Nettoyer la compression" (CSDeblock) on one 8-bit plane: writes the result as float32 (0..255) and the GPU time.
int DeblockMain(int argc, wchar_t** argv)
{
    auto utf8 = [](const wchar_t* w) {
        char v[MAX_PATH]{};
        WideCharToMultiByte(CP_UTF8, 0, w, -1, v, MAX_PATH, nullptr, nullptr);
        return std::string(v);
    };
    const int w = _wtoi(argv[3]), h = _wtoi(argv[4]);
    const float threshold = argc >= 8 ? static_cast<float>(_wtof(argv[7])) : 0.4f;
    std::vector<uint8_t> plane(size_t(w) * h);
    FILE* in = nullptr;
    if (fopen_s(&in, utf8(argv[2]).c_str(), "rb") || !in || std::fread(plane.data(), 1, plane.size(), in) != plane.size()) {
        std::printf("Lecture impossible : %s\n", utf8(argv[2]).c_str());
        return 1;
    }
    std::fclose(in);
    struct Params {
        float quant[64];
        uint32_t size[2];
        float threshold;
        float unused;
    } params{};
    FILE* qf = nullptr;
    if (fopen_s(&qf, utf8(argv[5]).c_str(), "r") || !qf) return 1;
    for (float& q : params.quant)
        if (std::fscanf(qf, "%f", &q) != 1) return 1;
    std::fclose(qf);
    params.size[0] = uint32_t(w);
    params.size[1] = uint32_t(h);
    params.threshold = threshold;

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
        return 1;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{plane.data(), UINT(w), 0};
    ComPtr<ID3D11Texture2D> inTex, outTex, staging;
    if (FAILED(dev->CreateTexture2D(&td, &init, &inTex))) return 1;
    td.Format = DXGI_FORMAT_R16_FLOAT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &outTex))) return 1;
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &staging))) return 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    dev->CreateShaderResourceView(inTex.Get(), nullptr, &srv);
    dev->CreateUnorderedAccessView(outTex.Get(), nullptr, &uav);
    ComPtr<ID3D11ComputeShader> cs;
    if (FAILED(dev->CreateComputeShader(g_CSDeblock, sizeof(g_CSDeblock), nullptr, &cs))) return 1;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof params;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cbData{&params, 0, 0};
    ComPtr<ID3D11Buffer> cb;
    if (FAILED(dev->CreateBuffer(&bd, &cbData, &cb))) return 1;
    ctx->CSSetShader(cs.Get(), nullptr, 0);
    ID3D11Buffer* cbs = cb.Get();
    ctx->CSSetConstantBuffers(0, 1, &cbs);
    ID3D11ShaderResourceView* srvs = srv.Get();
    ctx->CSSetShaderResources(0, 1, &srvs);
    ID3D11UnorderedAccessView* uavs = uav.Get();
    ctx->CSSetUnorderedAccessViews(0, 1, &uavs, nullptr);
    const UINT gx = UINT((w + 31) / 32), gy = UINT((h + 31) / 32);
    D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    ComPtr<ID3D11Query> disjoint, t0, t1;
    dev->CreateQuery(&qd, &disjoint);
    qd.Query = D3D11_QUERY_TIMESTAMP;
    dev->CreateQuery(&qd, &t0);
    dev->CreateQuery(&qd, &t1);
    for (int i = 0; i < 20; ++i) ctx->Dispatch(gx, gy, 1); // warm-up (clocks up)
    ctx->Begin(disjoint.Get());
    ctx->End(t0.Get());
    for (int i = 0; i < 200; ++i) ctx->Dispatch(gx, gy, 1);
    ctx->End(t1.Get());
    ctx->End(disjoint.Get());
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    while (ctx->GetData(disjoint.Get(), &dj, sizeof dj, 0) != S_OK) Sleep(1);
    UINT64 a = 0, b = 0;
    while (ctx->GetData(t0.Get(), &a, sizeof a, 0) != S_OK) Sleep(1);
    while (ctx->GetData(t1.Get(), &b, sizeof b, 0) != S_OK) Sleep(1);
    ctx->CopyResource(staging.Get(), outTex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return 1;
    std::vector<float> out(size_t(w) * h);
    for (int y = 0; y < h; ++y) {
        const auto* row = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(m.pData) + size_t(m.RowPitch) * y);
        for (int x = 0; x < w; ++x) {
            // IEEE half → float (finite values only: the shader writes 0..1)
            const uint32_t hbits = row[x], e = (hbits >> 10) & 31, f = hbits & 1023;
            const float v = e == 0 ? std::ldexp(float(f), -24) : std::ldexp(float(f | 1024), int(e) - 25);
            out[size_t(y) * w + x] = v * 255.0f;
        }
    }
    ctx->Unmap(staging.Get(), 0);
    FILE* f = nullptr;
    if (fopen_s(&f, utf8(argv[6]).c_str(), "wb") || !f) return 1;
    std::fwrite(out.data(), sizeof(float), out.size(), f);
    std::fclose(f);
    std::printf("Nettoyage %dx%d : %.4f ms GPU par plan\n", w, h, double(b - a) / double(dj.Frequency) * 1000.0 / 200.0);
    return 0;
}

// One JPEG through PassView's MJPEG path: decoding in bands (JpegStripDecoder, 6 threads) against the
// one-thread decode, byte for byte and timed; then CSDeblock on each plane and PSPlanar, without and with
// the cleanup. Writes <prefix>_y.raw, _cb.raw, _cr.raw (decoded planes), _q.txt (each plane's steps, one
// line per plane), _plain.ppm and _clean.ppm.
int JpegMain(int argc, wchar_t** argv)
{
    const int bands = argc >= 5 ? _wtoi(argv[4]) : 6;
    auto utf8 = [](const wchar_t* w) {
        char v[MAX_PATH]{};
        WideCharToMultiByte(CP_UTF8, 0, w, -1, v, MAX_PATH, nullptr, nullptr);
        return std::string(v);
    };
    const std::string prefix = utf8(argv[3]);
    std::vector<uint8_t> jpg;
    {
        FILE* f = nullptr;
        if (fopen_s(&f, utf8(argv[2]).c_str(), "rb") || !f) {
            std::printf("Lecture impossible : %s\n", utf8(argv[2]).c_str());
            return 1;
        }
        std::fseek(f, 0, SEEK_END);
        jpg.resize(size_t(std::ftell(f)));
        std::fseek(f, 0, SEEK_SET);
        if (std::fread(jpg.data(), 1, jpg.size(), f) != jpg.size()) return 1;
        std::fclose(f);
    }
    pv::JpegInfo info;
    if (!pv::ParseJpegInfo(jpg.data(), jpg.size(), info)) {
        std::printf("JPEG non reconnu\n");
        return 1;
    }
    tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
    if (!tj || tj3DecompressHeader(tj, jpg.data(), jpg.size()) != 0) return 1;
    const int w = tj3Get(tj, TJPARAM_JPEGWIDTH), h = tj3Get(tj, TJPARAM_JPEGHEIGHT), subsamp = tj3Get(tj, TJPARAM_SUBSAMP);
    tj3Destroy(tj);
    const int planeCount = subsamp == TJSAMP_GRAY ? 1 : 3;
    int pw[3]{1, 1, 1}, ph[3]{1, 1, 1};
    std::vector<uint8_t> one[3], four[3];
    uint8_t* pOne[3]{};
    uint8_t* pFour[3]{};
    for (int p = 0; p < planeCount; ++p) {
        pw[p] = tj3YUVPlaneWidth(p, w, subsamp);
        ph[p] = tj3YUVPlaneHeight(p, h, subsamp);
        one[p].assign(size_t(pw[p]) * ph[p], 0);
        four[p].assign(size_t(pw[p]) * ph[p], 1);
        pOne[p] = one[p].data();
        pFour[p] = four[p].data();
    }
    std::printf("%dx%d, %d plan(s), sous-échantillonnage %d, intervalle de reprise %d, échantillonnage Y %dx%d\n", w, h,
        planeCount, subsamp, info.restartInterval, info.hSamp[0], info.vSamp[0]);
    pv::JpegStripDecoder dec1(1), dec4(bands);
    auto timed = [&](pv::JpegStripDecoder& d, uint8_t* const* planes, int& rc) {
        rc = d.Decode(jpg.data(), jpg.size(), info, subsamp, planes, pw);
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 30; ++i) rc = d.Decode(jpg.data(), jpg.size(), info, subsamp, planes, pw);
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 30.0;
    };
    int rc1 = 0, rc4 = 0;
    const double ms1 = timed(dec1, pOne, rc1), ms4 = timed(dec4, pFour, rc4);
    bool same = true;
    for (int p = 0; p < planeCount; ++p) same &= one[p] == four[p];
    std::printf("Décodage : %.3f ms en une fois (code %d), %.3f ms en %d bandes (code %d) : %s\n", ms1, rc1, ms4,
        dec4.LastStrips(), rc4, same ? "identique à l'octet près" : "DIFFÉRENT");

    static const char* names[3] = {"_y.raw", "_cb.raw", "_cr.raw"};
    float steps[3][64]{};
    FILE* qf = nullptr;
    if (fopen_s(&qf, (prefix + "_q.txt").c_str(), "w") || !qf) return 1;
    for (int p = 0; p < planeCount; ++p) {
        FILE* f = nullptr;
        if (fopen_s(&f, (prefix + names[p]).c_str(), "wb") || !f) return 1;
        std::fwrite(one[p].data(), 1, one[p].size(), f);
        std::fclose(f);
        if (!info.QuantOf(p, steps[p])) std::printf("pas de table pour le plan %d\n", p);
        for (float q : steps[p]) std::fprintf(qf, "%g ", q);
        std::fprintf(qf, "\n");
    }
    std::fclose(qf);
    std::printf("plans : %dx%d, %dx%d, %dx%d\n", pw[0], ph[0], pw[1], ph[1], pw[2], ph[2]);

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
        return 1;
    ComPtr<ID3D11Texture2D> inTex[3], outTex[3];
    ComPtr<ID3D11ShaderResourceView> inSrv[3], outSrv[3];
    ComPtr<ID3D11UnorderedAccessView> outUav[3];
    for (int p = 0; p < planeCount; ++p) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = UINT(pw[p]);
        td.Height = UINT(ph[p]);
        td.MipLevels = td.ArraySize = 1;
        td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R8_UNORM;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{one[p].data(), UINT(pw[p]), 0};
        if (FAILED(dev->CreateTexture2D(&td, &init, &inTex[p]))) return 1;
        dev->CreateShaderResourceView(inTex[p].Get(), nullptr, &inSrv[p]);
        td.Format = DXGI_FORMAT_R16_FLOAT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &outTex[p]))) return 1;
        dev->CreateShaderResourceView(outTex[p].Get(), nullptr, &outSrv[p]);
        dev->CreateUnorderedAccessView(outTex[p].Get(), nullptr, &outUav[p]);
    }
    struct DeblockParams {
        float quant[64];
        uint32_t size[2];
        float threshold;
        float unused;
    };
    ComPtr<ID3D11Buffer> dcb[3];
    for (int p = 0; p < planeCount; ++p) {
        DeblockParams dp{};
        std::memcpy(dp.quant, steps[p], sizeof dp.quant);
        dp.size[0] = UINT(pw[p]);
        dp.size[1] = UINT(ph[p]);
        dp.threshold = 0.4f;
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof dp;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA cbData{&dp, 0, 0};
        if (FAILED(dev->CreateBuffer(&bd, &cbData, &dcb[p]))) return 1;
    }
    ComPtr<ID3D11ComputeShader> cs;
    if (FAILED(dev->CreateComputeShader(g_CSDeblock, sizeof(g_CSDeblock), nullptr, &cs))) return 1;
    auto deblockAll = [&] {
        ctx->CSSetShader(cs.Get(), nullptr, 0);
        for (int p = 0; p < planeCount; ++p) {
            ID3D11Buffer* b = dcb[p].Get();
            ctx->CSSetConstantBuffers(0, 1, &b);
            ID3D11ShaderResourceView* sv = inSrv[p].Get();
            ctx->CSSetShaderResources(0, 1, &sv);
            ID3D11UnorderedAccessView* uv = outUav[p].Get();
            ctx->CSSetUnorderedAccessViews(0, 1, &uv, nullptr);
            ctx->Dispatch(UINT((pw[p] + 31) / 32), UINT((ph[p] + 31) / 32), 1);
        }
        ID3D11UnorderedAccessView* nullUav = nullptr;
        ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
        ID3D11ShaderResourceView* nullSrv = nullptr;
        ctx->CSSetShaderResources(0, 1, &nullSrv);
    };

    // PSPlanar into an RGBA target, BT.601 full range as Renderer::SubmitYuv sets it.
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w);
    td.Height = UINT(h);
    td.MipLevels = td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> rgbTex, staging;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &rgbTex))) return 1;
    dev->CreateRenderTargetView(rgbTex.Get(), nullptr, &rtv);
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &staging);
    const float cp[20] = {1.f, 0.f, 1.402f, 0.f, 1.f, -0.344136f, -0.714136f, 0.f, 1.f, 1.772f, 0.f, 0.f,
        0.f, 1.f, 128.f / 255.f, 1.f, float(w), float(h), float(w / 2), 0.f};
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof cp;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cbData{cp, 0, 0};
    ComPtr<ID3D11Buffer> ccb;
    dev->CreateBuffer(&bd, &cbData, &ccb);
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    dev->CreateVertexShader(g_VSFullscreen, sizeof(g_VSFullscreen), nullptr, &vs);
    dev->CreatePixelShader(g_PSPlanar, sizeof(g_PSPlanar), nullptr, &ps);
    // 1x1 neutral colour, as the renderer gives a grayscale JPEG
    const uint8_t neutral = 128;
    D3D11_TEXTURE2D_DESC nd{};
    nd.Width = nd.Height = nd.MipLevels = nd.ArraySize = 1;
    nd.SampleDesc.Count = 1;
    nd.Format = DXGI_FORMAT_R8_UNORM;
    nd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA ninit{&neutral, 1, 0};
    ComPtr<ID3D11Texture2D> ntex;
    ComPtr<ID3D11ShaderResourceView> nsrv;
    dev->CreateTexture2D(&nd, &ninit, &ntex);
    dev->CreateShaderResourceView(ntex.Get(), nullptr, &nsrv);
    auto convert = [&](ComPtr<ID3D11ShaderResourceView>* planes) {
        ID3D11RenderTargetView* rt = rtv.Get();
        ctx->OMSetRenderTargets(1, &rt, nullptr);
        D3D11_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11Buffer* b = ccb.Get();
        ctx->PSSetConstantBuffers(0, 1, &b);
        ID3D11ShaderResourceView* srvs[3] = {planes[0].Get(), planeCount == 3 ? planes[1].Get() : nsrv.Get(),
            planeCount == 3 ? planes[2].Get() : nsrv.Get()};
        ctx->PSSetShaderResources(0, 3, srvs);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* nulls[3]{};
        ctx->PSSetShaderResources(0, 3, nulls);
    };
    auto save = [&](const std::string& path) {
        ctx->CopyResource(staging.Get(), rgbTex.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), "wb") || !f) return false;
        std::fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) std::fwrite(static_cast<uint8_t*>(m.pData) + size_t(m.RowPitch) * y + x * 4, 1, 3, f);
        std::fclose(f);
        ctx->Unmap(staging.Get(), 0);
        return true;
    };
    convert(inSrv);
    if (!save(prefix + "_plain.ppm")) return 1;
    deblockAll();
    convert(outSrv);
    if (!save(prefix + "_clean.ppm")) return 1;

    D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    ComPtr<ID3D11Query> disjoint, t0, t1, t2;
    dev->CreateQuery(&qd, &disjoint);
    qd.Query = D3D11_QUERY_TIMESTAMP;
    dev->CreateQuery(&qd, &t0);
    dev->CreateQuery(&qd, &t1);
    dev->CreateQuery(&qd, &t2);
    for (int i = 0; i < 20; ++i) {
        deblockAll();
        convert(outSrv);
    }
    ctx->Begin(disjoint.Get());
    ctx->End(t0.Get());
    for (int i = 0; i < 100; ++i) deblockAll();
    ctx->End(t1.Get());
    for (int i = 0; i < 100; ++i) convert(outSrv);
    ctx->End(t2.Get());
    ctx->End(disjoint.Get());
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    while (ctx->GetData(disjoint.Get(), &dj, sizeof dj, 0) != S_OK) Sleep(1);
    UINT64 a = 0, b = 0, c = 0;
    while (ctx->GetData(t0.Get(), &a, sizeof a, 0) != S_OK) Sleep(1);
    while (ctx->GetData(t1.Get(), &b, sizeof b, 0) != S_OK) Sleep(1);
    while (ctx->GetData(t2.Get(), &c, sizeof c, 0) != S_OK) Sleep(1);
    const double f = double(dj.Frequency) / 1000.0;
    std::printf("GPU : nettoyage %.4f ms (%d plans), conversion %.4f ms par image\n", double(b - a) / f / 100.0, planeCount,
        double(c - b) / f / 100.0);
    return 0;
}

// The renderer's sharpened draw (VSFullscreen + PSBlitSharp) of a picture into a target of any size.
int SharpenMain(int argc, wchar_t** argv)
{
    auto utf8 = [](const wchar_t* w) {
        char v[MAX_PATH]{};
        WideCharToMultiByte(CP_UTF8, 0, w, -1, v, MAX_PATH, nullptr, nullptr);
        return std::string(v);
    };
    std::vector<uint8_t> src;
    int sw = 0, sh = 0;
    if (!LoadPpm(utf8(argv[2]), src, sw, sh)) {
        std::printf("Lecture impossible : %s\n", utf8(argv[2]).c_str());
        return 1;
    }
    const float amount = static_cast<float>(_wtof(argv[4]));
    const int ow = argc >= 7 ? _wtoi(argv[5]) : sw, oh = argc >= 7 ? _wtoi(argv[6]) : sh;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
        return 1;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = sw;
    td.Height = sh;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{src.data(), UINT(sw * 4), 0};
    ComPtr<ID3D11Texture2D> inTex, outTex, staging;
    ComPtr<ID3D11ShaderResourceView> inSrv;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(dev->CreateTexture2D(&td, &init, &inTex))) return 1;
    dev->CreateShaderResourceView(inTex.Get(), nullptr, &inSrv);
    td.Width = ow;
    td.Height = oh;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &outTex))) return 1;
    dev->CreateRenderTargetView(outTex.Get(), nullptr, &rtv);
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &staging);
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    dev->CreateVertexShader(g_VSFullscreen, sizeof(g_VSFullscreen), nullptr, &vs);
    dev->CreatePixelShader(g_PSBlitSharp, sizeof(g_PSBlitSharp), nullptr, &ps);
    float p[4]{};
    if (!pv::SharpenParams(amount, sw, sh, p)) {
        std::printf("Nettete a 0 : PassView dessine alors sans ce shader\n");
        return 1;
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof p;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cbData{p, 0, 0};
    ComPtr<ID3D11Buffer> cb;
    dev->CreateBuffer(&bd, &cbData, &cb);
    ID3D11RenderTargetView* rt = rtv.Get();
    ctx->OMSetRenderTargets(1, &rt, nullptr);
    D3D11_VIEWPORT vp{0, 0, float(ow), float(oh), 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ID3D11Buffer* cbs = cb.Get();
    ctx->PSSetConstantBuffers(1, 1, &cbs);
    ID3D11ShaderResourceView* srv = inSrv.Get();
    ctx->PSSetShaderResources(0, 1, &srv);
    // GPU time of the draw: timestamps around 50 draws.
    D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    ComPtr<ID3D11Query> disjoint, t0, t1;
    dev->CreateQuery(&qd, &disjoint);
    qd.Query = D3D11_QUERY_TIMESTAMP;
    dev->CreateQuery(&qd, &t0);
    dev->CreateQuery(&qd, &t1);
    ctx->Draw(3, 0); // warm-up
    ctx->Begin(disjoint.Get());
    ctx->End(t0.Get());
    for (int i = 0; i < 50; ++i) ctx->Draw(3, 0);
    ctx->End(t1.Get());
    ctx->End(disjoint.Get());
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    while (ctx->GetData(disjoint.Get(), &dj, sizeof dj, 0) != S_OK) Sleep(1);
    UINT64 a = 0, b = 0;
    while (ctx->GetData(t0.Get(), &a, sizeof a, 0) != S_OK) Sleep(1);
    while (ctx->GetData(t1.Get(), &b, sizeof b, 0) != S_OK) Sleep(1);
    ctx->CopyResource(staging.Get(), outTex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return 1;
    FILE* f = nullptr;
    if (fopen_s(&f, utf8(argv[3]).c_str(), "wb") || !f) return 1;
    std::fprintf(f, "P6\n%d %d\n255\n", ow, oh);
    for (int y = 0; y < oh; ++y)
        for (int x = 0; x < ow; ++x) std::fwrite(static_cast<uint8_t*>(m.pData) + size_t(m.RowPitch) * y + x * 4, 1, 3, f);
    std::fclose(f);
    ctx->Unmap(staging.Get(), 0);
    std::printf("Nettete %.2f : %dx%d -> %dx%d, %.3f ms GPU par image%s\n", amount, sw, sh, ow, oh,
        dj.Disjoint ? 0.0 : double(b - a) / double(dj.Frequency) * 1000.0 / 50.0, dj.Disjoint ? " (mesure invalide)" : "");
    return 0;
}

// fgtest jpeggpu <file.jpg>... : decodes each JPEG on the CPU (libjpeg-turbo, as PassView) and on the GPU
// (JpegDecode.hlsl), compares the planes byte for byte and times both.
int JpegGpuMain(int argc, wchar_t** argv)
{
    auto utf8 = [](const wchar_t* w) {
        char v[MAX_PATH]{};
        WideCharToMultiByte(CP_UTF8, 0, w, -1, v, MAX_PATH, nullptr, nullptr);
        return std::string(v);
    };
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
        return 1;
    pv::JpegGpuDecoder gpu;
    if (!gpu.Init(dev.Get())) {
        std::printf("Shaders JPEG impossibles\n");
        return 1;
    }
    pv::JpegStripDecoder cpu(6);
    int failures = 0;
    for (int a = 2; a < argc; ++a) {
        const std::string name = utf8(argv[a]);
        std::vector<uint8_t> jpg;
        {
            FILE* f = nullptr;
            if (fopen_s(&f, name.c_str(), "rb") || !f) { std::printf("%s : lecture impossible\n", name.c_str()); ++failures; continue; }
            std::fseek(f, 0, SEEK_END);
            jpg.resize(size_t(std::ftell(f)));
            std::fseek(f, 0, SEEK_SET);
            const size_t got = std::fread(jpg.data(), 1, jpg.size(), f);
            std::fclose(f);
            if (got != jpg.size()) { ++failures; continue; }
        }
        pv::JpegInfo info;
        tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
        if (!pv::ParseJpegInfo(jpg.data(), jpg.size(), info) || !tj || tj3DecompressHeader(tj, jpg.data(), jpg.size()) != 0) {
            std::printf("%s : JPEG non reconnu\n", name.c_str());
            if (tj) tj3Destroy(tj);
            continue;
        }
        const int w = tj3Get(tj, TJPARAM_JPEGWIDTH), h = tj3Get(tj, TJPARAM_JPEGHEIGHT), subsamp = tj3Get(tj, TJPARAM_SUBSAMP);
        tj3Destroy(tj);
        const int planeCount = subsamp == TJSAMP_GRAY ? 1 : 3;
        int pw[3]{1, 1, 1}, ph[3]{1, 1, 1};
        std::vector<uint8_t> ref[3];
        uint8_t* pr[3]{};
        for (int p = 0; p < planeCount; ++p) {
            pw[p] = tj3YUVPlaneWidth(p, w, subsamp);
            ph[p] = tj3YUVPlaneHeight(p, h, subsamp);
            ref[p].assign(size_t(pw[p]) * ph[p], 0);
            pr[p] = ref[p].data();
        }
        auto t0 = std::chrono::steady_clock::now();
        const int rc = cpu.Decode(jpg.data(), jpg.size(), info, subsamp, pr, pw);
        for (int i = 0; i < 9; ++i) cpu.Decode(jpg.data(), jpg.size(), info, subsamp, pr, pw);
        const double cpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 10.0;

        pv::JpegGpuJob job;
        t0 = std::chrono::steady_clock::now();
        bool prepared = false;
        for (int i = 0; i < 10; ++i) prepared = pv::PrepareJpegGpu(jpg.data(), jpg.size(), info, job);
        const double prepMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 10.0;
        if (!prepared) {
            std::printf("%s : pas décodable sur la carte graphique (décodage CPU, code %d)\n", name.c_str(), rc);
            continue;
        }
        // Block means for the fingerprint: the light reader against libjpeg-turbo's 1/8 size decode.
        std::string meansNote;
        {
            const int sw = (w + 7) / 8, sh = (h + 7) / 8;
            int sst[3]{1, 1, 1};
            std::vector<uint8_t> tiny[3];
            uint8_t* sp[3]{};
            for (int p = 0; p < planeCount; ++p) {
                sst[p] = tj3YUVPlaneWidth(p, sw, subsamp);
                tiny[p].assign(size_t(sst[p]) * tj3YUVPlaneHeight(p, sh, subsamp), 0);
                sp[p] = tiny[p].data();
            }
            auto t1 = std::chrono::steady_clock::now();
            for (int i = 0; i < 10; ++i) cpu.Decode(jpg.data(), jpg.size(), info, subsamp, sp, sst, 8);
            const double ms8 = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count() / 10.0;
            std::vector<uint8_t> means(size_t(job.blocksW[0]) * job.blocksH[0], 0);
            t1 = std::chrono::steady_clock::now();
            for (int i = 0; i < 10; ++i) pv::LumaBlockMeans(job, 0, ~0u, means.data());
            const double msL = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count() / 10.0;
            size_t bad = 0;
            for (int y = 0; y < h / 8; ++y)
                for (int x = 0; x < w / 8; ++x) bad += means[size_t(y) * job.blocksW[0] + x] != tiny[0][size_t(y) * sst[0] + x];
            char note[160];
            std::snprintf(note, sizeof note, " | moyennes : 1/8 libjpeg %.3f ms, lecteur %.3f ms, %s", ms8, msL,
                bad ? (std::to_string(bad) + " différentes").c_str() : "identiques");
            meansNote = note;
            if (bad) ++failures;
        }
        D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        ComPtr<ID3D11Query> dq, qa, qb;
        dev->CreateQuery(&qd, &dq);
        qd.Query = D3D11_QUERY_TIMESTAMP;
        dev->CreateQuery(&qd, &qa);
        dev->CreateQuery(&qd, &qb);
        gpu.Decode(ctx.Get(), job, pw, ph); // warm up
        ctx->Begin(dq.Get());
        ctx->End(qa.Get());
        bool ok = true;
        for (int i = 0; i < 20; ++i) ok &= gpu.Decode(ctx.Get(), job, pw, ph);
        ctx->End(qb.Get());
        ctx->End(dq.Get());
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        uint64_t ta = 0, tb = 0;
        while (ctx->GetData(dq.Get(), &dj, sizeof dj, 0) == S_FALSE) {}
        while (ctx->GetData(qa.Get(), &ta, sizeof ta, 0) == S_FALSE) {}
        while (ctx->GetData(qb.Get(), &tb, sizeof tb, 0) == S_FALSE) {}
        const double gpuMs = dj.Disjoint ? -1.0 : double(tb - ta) / double(dj.Frequency) * 1000.0 / 20.0;

        size_t diff = 0, maxd = 0;
        for (int p = 0; p < planeCount && ok; ++p) {
            D3D11_TEXTURE2D_DESC td{};
            gpu.PlaneTexture(p)->GetDesc(&td);
            td.Usage = D3D11_USAGE_STAGING;
            td.BindFlags = 0;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> st;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &st))) { ok = false; break; }
            ctx->CopyResource(st.Get(), gpu.PlaneTexture(p));
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) { ok = false; break; }
            for (int y = 0; y < ph[p]; ++y) {
                const uint8_t* g = static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
                const uint8_t* r = ref[p].data() + size_t(y) * pw[p];
                for (int x = 0; x < pw[p]; ++x) {
                    const size_t d = size_t(std::abs(int(g[x]) - int(r[x])));
                    if (d) { ++diff; maxd = std::max(maxd, d); }
                }
            }
            ctx->Unmap(st.Get(), 0);
        }
        if (!ok || diff) ++failures;
        std::printf("%s : %dx%d, %zu intervalles | CPU %.3f ms (code %d) | préparation %.3f ms + GPU %.3f ms%s | %s\n",
            name.c_str(), w, h, job.intervals.size() / 2, cpuMs, rc, prepMs, gpuMs, meansNote.c_str(),
            !ok ? "ÉCHEC GPU" : diff ? ("DIFFÉRENT : " + std::to_string(diff) + " octets, écart max " + std::to_string(maxd)).c_str()
                                     : "identique à l'octet près");
    }
    return failures ? 2 : 0;
}

int wmain(int argc, wchar_t** argv)
{
    if (argc >= 5 && !wcscmp(argv[1], L"sharpen")) return SharpenMain(argc, argv);
    if (argc >= 6 && !wcscmp(argv[1], L"nv12")) return Nv12Main(argv);
    if (argc >= 7 && !wcscmp(argv[1], L"deblock")) return DeblockMain(argc, argv);
    if (argc >= 4 && !wcscmp(argv[1], L"jpeg")) return JpegMain(argc, argv);
    if (argc >= 3 && !wcscmp(argv[1], L"jpeggpu")) return JpegGpuMain(argc, argv);
    if (argc >= 2 && (!wcsncmp(argv[1], L"predict", 7) || !wcscmp(argv[1], L"play"))) g_work = 640;
    for (int i = 2; i < argc; ++i) { // network options, both modes
        char v[MAX_PATH];
        WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, v, MAX_PATH, nullptr, nullptr);
        const std::string a = v;
        if (a.rfind("model=", 0) == 0) g_modelDir = a.substr(6);
        else if (a.rfind("pad=", 0) == 0) g_pad = static_cast<uint32_t>(std::atoi(a.c_str() + 4));
        else if (a.rfind("work=", 0) == 0) g_work = static_cast<uint32_t>(std::atoi(a.c_str() + 5));
        else if (a.rfind("out=", 0) == 0) g_outName = a.substr(4);
        else if (a.rfind("fastShift=", 0) == 0) g_fastShift = static_cast<float>(std::atof(a.c_str() + 10));
        else if (a.rfind("mix=", 0) == 0) g_benchMix = std::atoi(a.c_str() + 4);
        else if (a == "layers=1") g_layers = true;
        else if (a.rfind("step=", 0) == 0) g_step = static_cast<float>(std::atof(a.c_str() + 5));
        else if (a == "truth=1") g_truth = true;
        else if (a.rfind("savek=", 0) == 0) g_saveK = std::atoi(a.c_str() + 6);
        else if (a.rfind("from=", 0) == 0) g_from = std::atoi(a.c_str() + 5);
        else if (a.rfind("count=", 0) == 0) g_count = std::atoi(a.c_str() + 6);
    }
    if (argc >= 3 && !wcscmp(argv[1], L"predict")) return PredictMain(argc, argv);
    if (argc >= 2 && !wcscmp(argv[1], L"doubles")) return DoublesMain();
    if (argc >= 3 && !wcscmp(argv[1], L"layers")) return LayersMain(argv[2]);
    if (argc >= 3 && !wcscmp(argv[1], L"predictor")) return PredictorMain(argv[2], argc >= 4 && !wcscmp(argv[3], L"warp=1"));
    if (argc >= 4 && !wcscmp(argv[1], L"play") && !wcscmp(argv[3], L"jpeg=1")) {
        char dir[MAX_PATH];
        WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, dir, MAX_PATH, nullptr, nullptr);
        return PlayCardMain(dir, g_outName == "generated.ppm" ? dir : g_outName);
    }
    if (argc >= 3 && !wcscmp(argv[1], L"play")) return PlayMain(argv[2]);
    if (argc >= 3 && !wcscmp(argv[1], L"predictseq")) return PredictSeqMain(argv[2], argc < 4 || wcscmp(argv[3], L"paced=0"));
    if (argc >= 3 && !wcscmp(argv[1], L"flows")) return FlowsMain(argv[2], argc >= 4 && !wcsncmp(argv[3], L"t=", 2) ? static_cast<float>(_wtof(argv[3] + 2)) : 1.0f);
    if (argc >= 3 && !wcscmp(argv[1], L"pair")) return PairMain(argv[2]);
    if (argc >= 3 && !wcscmp(argv[1], L"cadence")) return CadenceReplay(argv[2]);
    if (argc >= 2 && !wcscmp(argv[1], L"cadence")) return CadenceMain();
    if (argc >= 2 && !wcscmp(argv[1], L"bench")) {
        timeBeginPeriod(1);
        return BenchMain();
    }
    if (argc < 4) {
        std::printf("usage: fgtest <background.jpg> <cut.jpg> <out-dir> [w=1920 h=1080 speed=1 ...]\n");
        return 2;
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Image bg, cut;
    if (!LoadImage(argv[1], bg) || !LoadImage(argv[2], cut)) {
        std::printf("cannot load images\n");
        return 1;
    }
    char outDir[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, argv[3], -1, outDir, MAX_PATH, nullptr, nullptr);

    for (int i = 4; i < argc; ++i) { // picture size first: the GPU textures depend on it
        if (!wcsncmp(argv[i], L"w=", 2)) W = std::max(64, _wtoi(argv[i] + 2));
        if (!wcsncmp(argv[i], L"h=", 2)) H = std::max(64, _wtoi(argv[i] + 2));
    }
    std::printf("Image %dx%d\n", W, H);

    Gpu gpu;
    pv::FrameGen fg;
    if (!gpu.Init() || !fg.Init(gpu.dev.Get(), gpu.ctx.Get())) {
        std::printf("GPU init failed\n");
        return 1;
    }
    // Optional tuning overrides: name=value ...
    for (int i = 4; i < argc; ++i) {
        const std::wstring arg = argv[i];
        const size_t eq = arg.find(L'=');
        if (eq == std::wstring::npos) continue;
        const std::wstring name = arg.substr(0, eq);
        const float v = static_cast<float>(_wtof(arg.c_str() + eq + 1));
        if (name == L"speed") g_speed = v;
        else if (name == L"savek") g_saveK = static_cast<int>(v);
        else if (name == L"rifeWait") g_rifeWait = v;
        else if (name == L"smooth") g_smooth = v != 0;
        else if (name == L"late") g_late = static_cast<int>(v);
        else if (name == L"vstep") g_vstep = v != 0;
        else if (name == L"frames") g_frames = std::max(4, static_cast<int>(v));
        else if (name == L"paced") g_paced = v != 0;
        else continue;
        std::printf("reglage %ls = %g\n", name.c_str(), v);
    }

    pv::RifeEngine rife;
    if (!StartRife(rife)) return 1;
    fg.SetRife(&rife);
    fg.TuningParams().rifeWaitMs = g_rifeWait; // default: no real time here, always wait for RIFE
    fg.TuningParams().fastWorkShift = g_fastShift;
    fg.SetSmooth(g_smooth);
    fg.SetDeferredStore(g_paced);
    fg.SetPacedByDisplay(g_paced);

    // GPU timing of one interpolation.
    ComPtr<ID3D11Query> qd, q0, q1;
    D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    gpu.dev->CreateQuery(&d, &qd);
    d.Query = D3D11_QUERY_TIMESTAMP;
    gpu.dev->CreateQuery(&d, &q0);
    gpu.dev->CreateQuery(&d, &q1);

    // ---- 1. 30 fps game, every picture twice (+ a scene cut at game frame 16)
    const int frames = g_frames;
    const float cutAt = 16.0f;
    std::printf("Sequence 30 i/s doublee (coupure de scene a l'image %d)%s%s%s:\n  ", int(cutAt),
        g_smooth ? ", fluidite max" : "", g_late > 0 ? ", une image sur N reste 3 trames" : "",
        g_vstep ? ", le jeu avance selon le temps" : "");
    std::string pattern;
    // Per game picture: the capture frame it arrived with, and the moment of the game it shows.
    std::vector<double> arrival, posOf;
    int held = 0, gen13 = 0;
    double sum13 = 0;
    double sumGen = 0, sumRepeat = 0, sumFade = 0, sumHud = 0, worst = 99;
    int nGen = 0;
    // Text over the scene, measured once the generation has seen it a few pictures in a row.
    constexpr int kSettled = 9;
    double sumText = 0, worstText = 99;
    int nText = 0;
    double gpuMsTotal = 0;
    int gpuSamples = 0;
    bool saved = false;
    int worstK = -1;
    uint64_t seq = 0;
    for (int k = 0; k < frames; ++k) {
        const int reps = g_late > 0 && k % g_late == g_late - 1 ? 3 : 2;
        arrival.push_back(double(seq + 1));
        posOf.push_back(g_vstep ? (arrival.back() - arrival.front()) / 2.0 : double(k));
        const auto pic = Render(bg, cut, float(posOf.back()), cutAt);
        const auto sig = Signature(pic);
        for (int rep = 0; rep < reps; ++rep) {
            gpu.Upload(pic);
            pv::FrameTiming t;
            t.seq = ++seq;
            t.tArrival = k; // game frame index, to check which picture is shown
            gpu.ctx->Begin(qd.Get());
            gpu.ctx->End(q0.Get());
            auto out = fg.Process(gpu.frame.Get(), gpu.frameSrv.Get(), W, H, sig, t);
            if (out.inBetweenDue) {
                // As PassView while it waits for the screen: RIFE starts as soon as its input is back.
                for (int i = 0; i < 100 && !fg.TryFlush(); ++i) Sleep(1);
                out = fg.FinishInBetween(gpu.frameSrv.Get(), t, g_rifeWait);
            }
            gpu.ctx->End(q1.Get());
            gpu.ctx->End(qd.Get());
            const auto shown = gpu.Read(out.srv);
            fg.AfterPresent();
            if (out.generated) {
                D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
                UINT64 a = 0, b = 0;
                while (gpu.ctx->GetData(qd.Get(), &dj, sizeof dj, 0) != S_OK) {}
                gpu.ctx->GetData(q0.Get(), &a, sizeof a, 0);
                gpu.ctx->GetData(q1.Get(), &b, sizeof b, 0);
                if (!dj.Disjoint && dj.Frequency) {
                    gpuMsTotal += double(b - a) * 1000.0 / double(dj.Frequency);
                    ++gpuSamples;
                }
                // Its moment (capture frames), the two pictures around it, and where between them.
                const double c = g_smooth ? fg.LastShownWhen() : k > 0 ? (arrival[k - 1] + arrival[k]) / 2.0 : arrival[0];
                int ka = 0;
                while (ka + 2 < int(arrival.size()) && arrival[ka + 1] <= c) ++ka;
                const double frac = (c - arrival[ka]) / (arrival[ka + 1] - arrival[ka]);
                const double truthPos = posOf[ka] + frac * (posOf[ka + 1] - posOf[ka]);
                char label[16];
                std::snprintf(label, sizeof label, "G%.2f ", frac);
                pattern += label;
                const bool crossesCut = posOf[ka] < cutAt && posOf[ka + 1] >= cutAt;
                if (crossesCut) {
                    std::printf("[coupure: PSNR vs image %d = %.1f dB] ", ka + 1, Psnr(shown, Render(bg, cut, float(posOf[ka + 1]), cutAt)));
                    continue;
                }
                const auto truth = Render(bg, cut, float(truthPos), cutAt);
                const auto prev = Render(bg, cut, float(posOf[ka]), cutAt);
                const auto next = ka + 1 == k ? pic : Render(bg, cut, float(posOf[ka + 1]), cutAt);
                const double g = Psnr(shown, truth), r = Psnr(prev, truth), f = Psnr(Blend(prev, next), truth);
                const double hud = Psnr(shown, truth, 60, 50, 520, 170);
                const double text = Psnr(shown, truth, kTextX0 - 4, kTextY0 - 4, kTextX1 + 4, kTextY1 + 4);
                if (k >= kSettled) {
                    sumText += text;
                    worstText = std::min(worstText, text);
                    ++nText;
                }
                if (std::abs(frac - 0.5) > 0.01) {
                    sum13 += g;
                    ++gen13;
                }
                sumGen += g;
                sumRepeat += r;
                sumFade += f;
                sumHud += hud;
                worst = std::min(worst, g);
                ++nGen;
                if (g_saveK >= 0 ? k == g_saveK : g <= worst) { // the worst picture (or savek=N)
                    std::string base = std::string(outDir) + "\\";
                    SavePpm(base + "generated.ppm", shown);
                    SavePpm(base + "truth.ppm", truth);
                    SavePpm(base + "previous.ppm", prev);
                    SavePpm(base + "next.ppm", next);
                    SavePpm(base + "crossfade.ppm", Blend(prev, next));
                    worstK = ka + 1;
                    saved = true;
                }
            } else {
                pattern += out.showsReal ? ("R" + std::to_string(out.timing.tArrival) + " ") : "= ";
                if (out.repeat && fg.Active()) ++held;
            }
        }
    }
    std::printf("\n  Affichage : %s\n", pattern.c_str());
    std::printf("  Images restees une fois de plus (a-coups) : %d (compteur FrameGen : %llu)\n", held,
        static_cast<unsigned long long>(fg.Held()));
    if (gen13) std::printf("  Images generees ailleurs qu'au milieu : %d, PSNR moyen %.2f dB\n", gen13, sum13 / gen13);
    if (nGen) {
        std::printf("  Images generees : %d, PSNR moyen %.2f dB (pire %.2f)\n", nGen, sumGen / nGen, worst);
        std::printf("  Sans generation (image repetee) : %.2f dB | fondu simple : %.2f dB\n", sumRepeat / nGen, sumFade / nGen);
        std::printf("  HUD fixe : %.2f dB\n", sumHud / nGen);
        if (nText) std::printf("  Texte fixe sur le decor : %.2f dB (pire %.2f)\n", sumText / nText, worstText);
    }
    if (gpuSamples) std::printf("  Temps GPU par image generee (dessin a partir de RIFE) : %.2f ms\n", gpuMsTotal / gpuSamples);
    std::printf("  RIFE : %llu images, %llu en retard (image reelle montree)\n", static_cast<unsigned long long>(fg.RifeFrames()),
        static_cast<unsigned long long>(fg.RifeLate()));

    if (saved) std::printf("  Pire image generee (enregistree) : entre les images %d et %d\n", worstK - 1, worstK);
    if (g_sigCount) std::printf("  Empreinte CPU (avant affichage) : %.3f ms par image\n", g_sigMs / g_sigCount);

    // ---- 2. 60 fps game: nothing must be generated, nothing delayed
    fg.Reset();
    std::string pattern60;
    for (int k = 0; k < 16; ++k) {
        const auto pic = Render(bg, cut, float(k) * 0.5f, 1e9f);
        gpu.Upload(pic);
        pv::FrameTiming t;
        t.tArrival = k;
        const auto out = fg.Process(gpu.frame.Get(), gpu.frameSrv.Get(), W, H, Signature(pic), t);
        pattern60 += out.generated ? "G " : (out.showsReal && out.srv == gpu.frameSrv.Get() ? "direct " : "? ");
    }
    std::printf("Sequence 60 i/s : %s\n", pattern60.c_str());
    std::printf("Generation active a la fin : %s\n", fg.Active() ? "oui (ERREUR)" : "non (correct)");
    CoUninitialize();
    return 0;
}
