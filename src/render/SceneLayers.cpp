#include "render/SceneLayers.h"

#include <emmintrin.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

#include "util/Half.h"

namespace pv {
namespace {

// The motion goes on at about the same pace whether it just started, speeds up or slows down by up to half; it does
// not when it turns, reverses, or nearly stops (measured on 70 moments of 60 images/s game recordings).
constexpr float kGoesOn = 2.0f;                      // the motion before may have been this many times as long
constexpr float kOffBase = 2.5f;                     // beyond that, or sideways, how far it may be off: pixels...
constexpr float kOffAlong = 0.40f, kOffSide = 0.45f; // ...plus these shares of the motion's length, along and across it

constexpr float kLongest = 0.4f; // a scene that moved by more than this share of the picture's width: RIFE is lost

// What moves otherwise than the scenery around it: its motion differs from it by this share of it (plus 8 pixels: small
// differences of small motions drag nothing).
constexpr float kApartLo = 0.45f, kApartHi = 0.70f, kApartBase = 8.0f;
constexpr int kNear = 3;      // cells around it where RIFE's motion is a mix of both (24 work-size pixels)
constexpr int kTopReach = 2;  // cells: the front's own motion is the one that differs most around there

float Len(float x, float y) { return std::sqrt(x * x + y * y); }
float Step(float lo, float hi, float x)
{
    const float t = std::clamp((x - lo) / (hi - lo), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
// Hardly any of it goes on, as far as one can tell: none of it then (a picture that stays is better than a wrong one).
float Sure(float share) { return share * Step(0.1f, 0.4f, share); }

// About exp(-x), for x >= 0 (a little less, and 0 from 8 on), without calling it some 10000 times per pair.
float Fade(float x)
{
    const float a = std::max(0.0f, 1.0f - x * 0.125f), b = a * a, c = b * b;
    return c * c;
}

// The largest value within reach, each way.
void Largest(std::vector<float>& g, std::vector<float>& tmp, int w, int h, int reach)
{
    tmp.resize(g.size());
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const float* row = &g[size_t(y) * w];
            tmp[size_t(y) * w + x] = *std::max_element(row + std::max(0, x - reach), row + std::min(w, x + reach + 1));
        }
    for (int y = 0; y < h; ++y) {
        float* out = &g[size_t(y) * w];
        const int y0 = std::max(0, y - reach), y1 = std::min(h - 1, y + reach);
        std::copy_n(&tmp[size_t(y0) * w], w, out);
        for (int k = y0 + 1; k <= y1; ++k) {
            const float* in = &tmp[size_t(k) * w];
            for (int x = 0; x < w; ++x) out[x] = std::max(out[x], in[x]);
        }
    }
}

// A little, over 3 cells each way.
void Soften(std::vector<float>& g, std::vector<float>& tmp, int w, int h)
{
    static constexpr float k[3] = {0.16f, 0.68f, 0.16f};
    tmp.resize(g.size());
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float s = 0;
            for (int i = -1; i <= 1; ++i) s += k[i + 1] * g[size_t(y) * w + std::clamp(x + i, 0, w - 1)];
            tmp[size_t(y) * w + x] = s;
        }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float s = 0;
            for (int i = -1; i <= 1; ++i) s += k[i + 1] * tmp[size_t(std::clamp(y + i, 0, h - 1)) * w + x];
            g[size_t(y) * w + x] = s;
        }
}

} // namespace

void SceneLayers::Reset()
{
    known_ = false;
    share_ = 0;
}

void SceneLayers::ReadMotion(const Flow& f)
{
    const int w = static_cast<int>(f.width), h = static_cast<int>(f.height);
    cols_ = (w + kCell - 1) / kCell;
    rows_ = (h + kCell - 1) / kCell;
    cellX_ = f.scaleX * kCell;
    cellY_ = f.scaleY * kCell;
    motion_.assign(size_t(cols_) * rows_, Vec{});
    row_.resize(size_t(w) * 4);
    const size_t plane = size_t(f.planeWidth) * f.planeHeight;
    count_.assign(motion_.size(), 0.0f);
    for (int y = 0; y < h; y += 2) { // every other pixel and row: RIFE's motion is smooth
        float* p[4];
        for (int k = 0; k < 4; ++k) {
            p[k] = &row_[size_t(k) * w];
            HalvesToFloats(f.planes + k * plane + size_t(y) * f.planeWidth, p[k], w);
        }
        Vec* out = &motion_[size_t(y / kCell) * cols_];
        float* n = &count_[size_t(y / kCell) * cols_];
        for (int x = 0; x < w; x += 2) {
            Vec& m = out[x / kCell];
            m.x += p[2][x] - p[0][x];
            m.y += p[3][x] - p[1][x];
            n[x / kCell] += 1.0f;
        }
    }
    for (size_t i = 0; i < motion_.size(); ++i) {
        motion_[i].x *= f.scaleX / count_[i];
        motion_[i].y *= f.scaleY / count_[i];
    }
}

// A motion that varies smoothly over the picture (a quadratic in x and y: what a turning camera does, or a flat ground
// sliding by), fitted to one cell in 4 so that the largest part of the picture that agrees on one decides.
void SceneLayers::FitCamera()
{
    constexpr int kTerms = 6;
    const auto dist = [](double x, double y) { return std::sqrt(x * x + y * y); };
    const auto terms = [&](int cx, int cy) {
        const double x = (cx + 0.5) / cols_ * 2.0 - 1.0, y = (cy + 0.5) / rows_ * 2.0 - 1.0;
        return std::array<double, kTerms>{1.0, x, y, x * y, x * x, y * y};
    };
    struct Point {
        std::array<double, kTerms> t;
        double x, y, off;
    };
    std::vector<Point> pts;
    for (int y = std::min(1, rows_ - 1); y < rows_; y += 2)
        for (int x = std::min(1, cols_ - 1); x < cols_; x += 2) {
            const Vec m = motion_[size_t(y) * cols_ + x];
            pts.push_back({terms(x, y), m.x, m.y, 0.0});
        }
    std::vector<double> v(pts.size());
    const auto middle = [&](auto value) {
        for (size_t i = 0; i < pts.size(); ++i) v[i] = value(pts[i]);
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        return v[v.size() / 2];
    };
    const double mx = middle([](const Point& p) { return p.x; }), my = middle([](const Point& p) { return p.y; });
    for (Point& p : pts) p.off = dist(p.x - mx, p.y - my);
    std::array<double, kTerms> ax{}, ay{};
    ax[0] = mx;
    ay[0] = my;
    for (int pass = 0; pass < 10; ++pass) {
        const double s = std::max(3.0, 1.5 * middle([](const Point& p) { return p.off; }));
        double a[kTerms][kTerms + 2]{}, all = 0;
        for (const Point& p : pts) {
            const double q = 1.0 + (p.off / s) * (p.off / s), w = 1.0 / (q * q);
            all += w;
            for (int i = 0; i < kTerms; ++i) {
                for (int j = i; j < kTerms; ++j) a[i][j] += w * p.t[i] * p.t[j];
                a[i][kTerms] += w * p.t[i] * p.x;
                a[i][kTerms + 1] += w * p.t[i] * p.y;
            }
        }
        for (int i = 0; i < kTerms; ++i) {
            for (int j = 0; j < i; ++j) a[i][j] = a[j][i];
            a[i][i] += 1e-3 * all * (i == 0 ? 1e-6 : i < 3 ? 0.1 : 1.0); // no wild curve where few points say something
        }
        for (int i = 0; i < kTerms; ++i) { // elimination (symmetric positive: no pivoting needed)
            for (int r = i + 1; r < kTerms; ++r) {
                const double m = a[r][i] / a[i][i];
                for (int c = i; c < kTerms + 2; ++c) a[r][c] -= m * a[i][c];
            }
        }
        for (int i = kTerms - 1; i >= 0; --i) {
            double x = a[i][kTerms], y = a[i][kTerms + 1];
            for (int c = i + 1; c < kTerms; ++c) {
                x -= a[i][c] * ax[c];
                y -= a[i][c] * ay[c];
            }
            ax[i] = x / a[i][i];
            ay[i] = y / a[i][i];
        }
        for (Point& p : pts) {
            double x = 0, y = 0;
            for (int i = 0; i < kTerms; ++i) {
                x += ax[i] * p.t[i];
                y += ay[i] * p.t[i];
            }
            p.off = dist(p.x - x, p.y - y);
        }
    }
    camera_.resize(motion_.size());
    for (int y = 0; y < rows_; ++y)
        for (int x = 0; x < cols_; ++x) {
            const auto t = terms(x, y);
            double vx = 0, vy = 0;
            for (int i = 0; i < kTerms; ++i) {
                vx += ax[i] * t[i];
                vy += ay[i] * t[i];
            }
            camera_[size_t(y) * cols_ + x] = {static_cast<float>(vx), static_cast<float>(vy)};
        }
}

// A pyramid: the weighted values averaged down to a few cells, then back up, each level taking over where enough weight
// is found at its scale. So values spread smoothly from where they are known into any hole, whatever its size.
void SceneLayers::CarryOn(const std::vector<Sum>& in, std::vector<Sum>& out)
{
    static_assert(sizeof(Sum) == 16);
    const auto load = [](const Sum& s) { return _mm_loadu_ps(&s.x); };
    const auto store = [](Sum& s, __m128 v) { _mm_storeu_ps(&s.x, v); };
    int w = cols_, h = rows_, n = 0;
    std::array<std::pair<int, int>, 16> size{};
    if (levels_.empty()) levels_.resize(size.size());
    levels_[0].resize(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        const Sum& s = in[i];
        levels_[0][i] = {s.x * s.w, s.y * s.w, s.z * s.w, s.w};
    }
    size[0] = {w, h};
    const __m128 quarter = _mm_set1_ps(0.25f);
    while (std::min(w, h) > 2 && n + 1 < static_cast<int>(size.size())) {
        const int nw = (w + 1) / 2, nh = (h + 1) / 2;
        const std::vector<Sum>& a = levels_[n];
        std::vector<Sum>& b = levels_[n + 1];
        b.resize(size_t(nw) * nh);
        for (int y = 0; y < nh; ++y) {
            const Sum* r0 = &a[size_t(2 * y) * w];
            const Sum* r1 = &a[size_t(std::min(2 * y + 1, h - 1)) * w];
            for (int x = 0; x < nw; ++x) {
                const int x0 = 2 * x, x1 = std::min(2 * x + 1, w - 1);
                store(b[size_t(y) * nw + x],
                    _mm_mul_ps(_mm_add_ps(_mm_add_ps(load(r0[x0]), load(r0[x1])), _mm_add_ps(load(r1[x0]), load(r1[x1]))), quarter));
            }
        }
        w = nw;
        h = nh;
        size[++n] = {w, h};
    }
    const __m128 side = _mm_set1_ps(0.23899f), mid = _mm_set1_ps(0.52202f); // 3 cells, sigma 0.8
    out.clear();
    int ow = 0, oh = 0;
    for (; n >= 0; --n) {
        w = size[n].first;
        h = size[n].second;
        std::vector<Sum>& t = levels_[n];
        blurred_.resize(t.size());
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const Sum* r = &t[size_t(y) * w];
                store(blurred_[size_t(y) * w + x], _mm_add_ps(_mm_mul_ps(load(r[x]), mid),
                    _mm_mul_ps(_mm_add_ps(load(r[std::max(0, x - 1)]), load(r[std::min(w - 1, x + 1)])), side)));
            }
        for (int y = 0; y < h; ++y) {
            const Sum* up = &blurred_[size_t(std::max(0, y - 1)) * w];
            const Sum* at = &blurred_[size_t(y) * w];
            const Sum* dn = &blurred_[size_t(std::min(h - 1, y + 1)) * w];
            for (int x = 0; x < w; ++x)
                store(t[size_t(y) * w + x], _mm_add_ps(_mm_mul_ps(load(at[x]), mid), _mm_mul_ps(_mm_add_ps(load(up[x]), load(dn[x])), side)));
        }
        below_.swap(out);
        out.resize(t.size());
        for (int y = 0; y < h; ++y) {
            const float sy = std::clamp((y + 0.5f) * oh / h - 0.5f, 0.0f, float(std::max(0, oh - 1)));
            const int y0 = static_cast<int>(sy), y1 = std::min(y0 + 1, std::max(0, oh - 1));
            for (int x = 0; x < w; ++x) {
                const Sum s = t[size_t(y) * w + x];
                const __m128 val = _mm_mul_ps(_mm_loadu_ps(&s.x), _mm_set1_ps(1.0f / std::max(s.w, 1e-6f)));
                __m128 r = val;
                if (oh > 0) {
                    const float k = Step(0.02f, 0.35f, s.w);
                    const float sx = std::clamp((x + 0.5f) * ow / w - 0.5f, 0.0f, float(ow - 1));
                    const int x0 = static_cast<int>(sx), x1 = std::min(x0 + 1, ow - 1);
                    const __m128 fx = _mm_set1_ps(sx - x0), fy = _mm_set1_ps(sy - y0);
                    const auto mix = [](__m128 p, __m128 q, __m128 f) { return _mm_add_ps(p, _mm_mul_ps(_mm_sub_ps(q, p), f)); };
                    const __m128 a = mix(load(below_[size_t(y0) * ow + x0]), load(below_[size_t(y0) * ow + x1]), fx);
                    const __m128 b = mix(load(below_[size_t(y1) * ow + x0]), load(below_[size_t(y1) * ow + x1]), fx);
                    r = mix(mix(a, b, fy), val, _mm_set1_ps(k));
                }
                store(out[size_t(y) * w + x], r);
            }
        }
        ow = w;
        oh = h;
    }
}

SceneLayers::Vec SceneLayers::At(const std::vector<Vec>& m, int cols, int rows, float x, float y)
{
    x = std::clamp(x, 0.0f, static_cast<float>(cols - 1));
    y = std::clamp(y, 0.0f, static_cast<float>(rows - 1));
    const int x0 = static_cast<int>(x), y0 = static_cast<int>(y), x1 = std::min(x0 + 1, cols - 1), y1 = std::min(y0 + 1, rows - 1);
    const float fx = x - x0, fy = y - y0;
    const Vec &a = m[size_t(y0) * cols + x0], &b = m[size_t(y0) * cols + x1], &c = m[size_t(y1) * cols + x0], &d = m[size_t(y1) * cols + x1];
    return {(a.x * (1 - fx) + b.x * fx) * (1 - fy) + (c.x * (1 - fx) + d.x * fx) * fy,
        (a.y * (1 - fx) + b.y * fx) * (1 - fy) + (c.y * (1 - fx) + d.y * fx) * fy};
}

// What the pair before told of this pair's motion: how far each cell's content really moved, against how far it was
// pushed (shareBefore of the motion it had then).
void SceneLayers::Score(const std::vector<Vec>& before, float shareBefore, float ratio)
{
    double total = 0, missed = 0;
    for (int y = 0; y < rows_; ++y)
        for (int x = 0; x < cols_; ++x) {
            const Vec n = motion_[size_t(y) * cols_ + x];
            const Vec d = At(before, cols_, rows_, x - n.x / cellX_, y - n.y / cellY_);
            total += Len(n.x, n.y);
            missed += Len(n.x - shareBefore * ratio * d.x, n.y - shareBefore * ratio * d.y);
        }
    if (total < double(cols_) * rows_) return; // less than a pixel on average: nothing moves
    moved_ += total;
    missed_ += missed;
}

void SceneLayers::Update(const Flow& flow, bool follows, int frames)
{
    const size_t had = motion_.size();
    const int hadCols = cols_;
    before_.swap(motion_);
    ReadMotion(flow);
    const size_t count = motion_.size();
    frames = std::clamp(frames, 1, 4);
    const bool known = follows && known_ && had == count && hadCols == cols_;
    const float ratio = static_cast<float>(frames) / static_cast<float>(frames_);
    if (known) Score(before_, share_, ratio);
    frames_ = frames;
    known_ = true;

    // The scenery: what goes with the camera, carried on everywhere else. What differs from it stands in front (or far
    // behind: both only matter at the edges between them).
    FitCamera();
    in_.resize(count);
    for (size_t i = 0; i < count; ++i) {
        const Vec m = motion_[i], c = camera_[i];
        const float off = Len(m.x - c.x, m.y - c.y) / (3.0f + 0.12f * Len(c.x, c.y));
        in_[i] = {m.x, m.y, 0, Fade(off * off)};
    }
    CarryOn(in_, around_);
    apart_.resize(count);
    differs_.resize(count);
    near_.resize(count);
    for (size_t i = 0; i < count; ++i) {
        const Vec m = motion_[i];
        const Sum& g = around_[i];
        const float rel = Len(m.x - g.x, m.y - g.y) / (Len(g.x, g.y) + kApartBase);
        near_[i] = apart_[i] = Step(kApartLo, kApartHi, rel);
        differs_[i] = rel;
    }
    Largest(near_, tmp_, cols_, rows_, kNear);
    Soften(near_, tmp_, cols_, rows_);

    // The scenery's motion again, from everything but the surroundings of what is in front.
    for (size_t i = 0; i < count; ++i) {
        near_[i] = std::clamp(near_[i], 0.0f, 1.0f);
        const float w = 1.0f - near_[i];
        in_[i] = {motion_[i].x, motion_[i].y, 0, w * w + 1e-6f};
    }
    CarryOn(in_, around_);

    // How much of each cell's motion goes on, judged from where its content was in the pair before.
    sure_.assign(count, 0.0f);
    double sum = 0, all = 0, now = 0, then = 0;
    if (known) {
        for (int y = 0; y < rows_; ++y)
            for (int x = 0; x < cols_; ++x) {
                const size_t i = size_t(y) * cols_ + x;
                const Vec d = motion_[i];
                Vec b = At(before_, cols_, rows_, x - d.x / cellX_, y - d.y / cellY_);
                b = {b.x * ratio, b.y * ratio};
                const float len = std::max(Len(d.x, d.y), 1e-3f);
                const float along = (b.x * d.x + b.y * d.y) / len;
                const float side = Len(b.x - along * d.x / len, b.y - along * d.y / len);
                const float p = std::max({along - kGoesOn * len, -along, 0.0f}) / (kOffBase + kOffAlong * len);
                const float q = side / (kOffBase + kOffSide * len);
                sure_[i] = Fade(p * p + q * q);
                const double n = double(Len(d.x, d.y)) * (1.0 - near_[i]) + 1e-6;
                sum += sure_[i] * n;
                all += n;
                now += sure_[i] * n * len;
                then += sure_[i] * n * std::max(along, 0.0f);
            }
    }
    share_ = all > 0 ? Sure(static_cast<float>(sum / all)) : 0.0f;
    // Slowing down: a camera turned with a stick seldom stops at once, it slows down first, and keeps slowing down. Pushed as
    // far as it just went, the frame would overshoot, and the next picture would come back (a jolt). It goes on as much slower
    // as it just got (speeding up is not pushed further: the stick may already be let go).
    if (then > 0.0) share_ *= std::clamp(static_cast<float>(now / then), 0.0f, 1.0f);
    if (all > double(kLongest) * cols_ * cellX_ * double(count)) share_ = 0.0f;

    // The front's motion, from where it is purest.
    top_.resize(count);
    for (size_t i = 0; i < count; ++i) top_[i] = apart_[i] > 0.5f ? differs_[i] : 0.0f;
    Largest(top_, tmp_, cols_, rows_, kTopReach);
    for (size_t i = 0; i < count; ++i) {
        const float core = apart_[i] * Step(0.6f, 0.85f, differs_[i] / std::max(top_[i], 0.1f));
        in_[i] = {motion_[i].x, motion_[i].y, sure_[i], core + 1e-6f};
    }
    CarryOn(in_, out_);

    scene_.resize(count * 4);
    front_.resize(count * 4);
    for (size_t i = 0; i < count; ++i) {
        float* s = &scene_[i * 4];
        s[0] = around_[i].x;
        s[1] = around_[i].y;
        s[2] = near_[i];
        s[3] = Sure(std::clamp(out_[i].z, 0.0f, 1.0f));
        float* f = &front_[i * 4];
        f[0] = out_[i].x;
        f[1] = out_[i].y;
        f[2] = f[3] = 0.0f;
    }
}

} // namespace pv
