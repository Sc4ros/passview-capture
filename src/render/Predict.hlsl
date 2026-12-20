// "Fluidité : Prédiction": the frame after the newest game picture B, guessed from it and the picture before (A), so
// that nothing waits for the picture after it (no added delay).
//
// B is on screen at once. The next frame shows B pushed further along the motion that led from A to it, which RIFE
// gives (seen halfway between A and B). Pushing the whole picture along it would not do: RIFE's motion is smooth, so a
// character standing in front of a turning camera is dragged with the scenery, its outline smeared, and the scenery
// around it bends; at the edge where new scenery comes in there is nothing to show; thin letters are carried along.
// So the picture is drawn in layers, from back to front:
//   - the scenery, pushed along its own motion right up to the outlines (SceneLayers told it from the rest). Where it
//     would have to show what B does not (behind a character, beyond the screen's edge), its motion dies out towards
//     that place instead: it is drawn out a little, never smeared;
//   - what stands in front, pushed along its own motion, or left in place when it hardly moves compared with the scenery;
//   - the game's display (score, map, subtitles), which stays where it is.
// Which pixel belongs to what: whichever motion takes A's pixels to B's there (CSPredictFront). Where neither says
// (nothing to see there, or scenery that was hidden in A), neighbours of the same colour decide (CSPredictHandOn).
// When in doubt next to something in front, the pixel stays in place: a still patch for one frame goes unseen, a
// character with a piece missing does not.
//
// Once per picture: CSPredictSmall. Once per pair: CSPredictMotionX, MotionY, Overlay, Front, HandOn (4 times), Mask,
// Outline. Then for each frame to show: CSPredictShorten, ShortenSmooth, Draw.

cbuffer PredictParams : register(b0)
{
    float2 OutSize; // the picture
    float2 InvOutSize;
    float2 SmallSize; // its small version, where the layers are told apart (960x540 for 1080p)
    float2 InvSmallSize;
    float2 SmallScale;  // picture pixels per small pixel
    float2 FlowScale;   // picture pixels per pixel of RIFE's work size
    float2 LowSize;     // RIFE's work size
    float2 PadSize;     // RIFE's planes: the work size rounded up to multiples of 32
    float2 InvGridSize; // 1 / the size SceneLayers' grid covers, in work-size pixels
    float Share;        // how much of the scenery's motion goes on
    float Step;         // how long after B, as a share of the time from A to B
    int Reach;          // CSPredictHandOn: distance between the pixels read
    float Memory;       // 1: MaskBefore holds the front of the pair before
    float2 Unused;
};

SamplerState Linear : register(s0);

Texture2D<float4> ColorA : register(t0);
Texture2D<float4> ColorB : register(t1);
Texture2D<float> Flow : register(t2); // RIFE's motion, 4 planes stacked vertically: A.x, A.y, B.x, B.y
Texture2D<float4> SmallA : register(t3);
Texture2D<float4> SmallB : register(t4);
Texture2D<float2> Motion : register(t5);     // from A to B, in picture pixels, smoothed a little (work size)
Texture2D<float4> Scene : register(t6);      // the scenery's motion (xy), how near something in front is (z), how much of
                                             // the front's motion goes on (w) (work size)
Texture2D<float4> SceneGrid : register(t7);  // the same on SceneLayers' grid, without RIFE's detail
Texture2D<float4> FrontGrid : register(t8);  // the front's motion (xy), on that grid
Texture2D<float> Overlay : register(t9);     // how sure each pixel is the game's display
Texture2D<float4> Evidence : register(t10);  // for the front (x), for the scenery (y), where the two differ at all (z)
Texture2D<float> Mask : register(t11);       // how much each small pixel of B belongs to the front
Texture2D<float> MaskBefore : register(t12); // ...and of A
Texture2D<float> Outline : register(t13);    // Mask at the picture's size, following its outlines
Texture2D<float2> Short : register(t14);     // how much shorter the scenery's push is at each place, in small pixels

RWTexture2D<unorm float4> PictureOut : register(u0);
RWTexture2D<unorm float> LevelOut : register(u1);
RWTexture2D<float2> MotionOut : register(u2);
RWTexture2D<float2> ShortOut : register(u4);
RWTexture2D<float4> ValuesOut : register(u3);

#include "SampleSharp.hlsli"

float Largest(float3 c) { return max(c.r, max(c.g, c.b)); }
float Largest(float4 c) { return max(max(c.x, c.y), max(c.z, c.w)); }
float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
float Bell(int i, float sigma) { return exp(-0.5 * float(i * i) / (sigma * sigma)); }

// ---- Motions, for a position of B, in picture pixels (pixel centres at +0.5) ----------------------------------------
// The fields are as seen halfway between A and B: a place of B was half its motion back then.

float4 SceneAt(float2 p) { return Scene.SampleLevel(Linear, p * InvOutSize, 0); }

float2 SceneMotion(float2 p)
{
    float2 m = SceneAt(p).xy;
    m = SceneAt(p - 0.5 * m).xy;
    return SceneAt(p - 0.5 * m).xy;
}

float2 FrontMotion(float2 p)
{
    const float2 uv = InvGridSize / FlowScale;
    float2 m = FrontGrid.SampleLevel(Linear, p * uv, 0).xy;
    m = FrontGrid.SampleLevel(Linear, (p - 0.5 * m) * uv, 0).xy;
    return FrontGrid.SampleLevel(Linear, (p - 0.5 * m) * uv, 0).xy;
}

// Nearly still in front of a scenery that moves (a character's arms, a weapon swaying): left in place.
float2 FrontMoves(float2 front, float2 scene)
{
    return front * smoothstep(0.15, 0.40, length(front) / max(length(scene), 1.0));
}

// ---- Once per picture ------------------------------------------------------------------------------------------------

[numthreads(8, 8, 1)]
void CSPredictSmall(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)SmallSize.x || id.y >= (uint)SmallSize.y) return;
    const float2 p = (float2(id.xy) + 0.5) * SmallScale;
    const float2 d = SmallScale * 0.25;
    float3 c = ColorB.SampleLevel(Linear, (p + float2(-d.x, -d.y)) * InvOutSize, 0).rgb;
    c += ColorB.SampleLevel(Linear, (p + float2(d.x, -d.y)) * InvOutSize, 0).rgb;
    c += ColorB.SampleLevel(Linear, (p + float2(-d.x, d.y)) * InvOutSize, 0).rgb;
    c += ColorB.SampleLevel(Linear, (p + float2(d.x, d.y)) * InvOutSize, 0).rgb;
    PictureOut[id.xy] = float4(c * 0.25, 1.0);
}

// ---- Once per pair ---------------------------------------------------------------------------------------------------

static const int kMotionReach = 4; // smoothing of RIFE's motion: work-size pixels on each side
static const float kMotionSigma = 1.5;

[numthreads(8, 8, 1)]
void CSPredictMotionX(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)LowSize.x || id.y >= (uint)LowSize.y) return;
    const int h = int(PadSize.y);
    float2 sum = 0;
    float all = 0;
    for (int i = -kMotionReach; i <= kMotionReach; ++i) {
        const int2 q = int2(clamp(int(id.x) + i, 0, int(LowSize.x) - 1), id.y);
        const float w = Bell(i, kMotionSigma);
        sum += w * float2(Flow.Load(int3(q.x, q.y + 2 * h, 0)) - Flow.Load(int3(q, 0)),
                       Flow.Load(int3(q.x, q.y + 3 * h, 0)) - Flow.Load(int3(q.x, q.y + h, 0)));
        all += w;
    }
    MotionOut[id.xy] = sum / all * FlowScale;
}

// ...and the scenery's motion: RIFE's, except around what is in front, where SceneLayers carried it on.
[numthreads(8, 8, 1)]
void CSPredictMotionY(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)LowSize.x || id.y >= (uint)LowSize.y) return;
    float2 d = 0;
    float all = 0;
    for (int i = -kMotionReach; i <= kMotionReach; ++i) {
        const float w = Bell(i, kMotionSigma);
        d += w * Motion.Load(int3(id.x, clamp(int(id.y) + i, 0, int(LowSize.y) - 1), 0));
        all += w;
    }
    d /= all;
    MotionOut[id.xy] = d;
    const float4 s = SceneGrid.SampleLevel(Linear, (float2(id.xy) + 0.5) * InvGridSize, 0);
    ValuesOut[id.xy] = float4(lerp(d, s.xy, smoothstep(0.0, 0.25, s.z)), s.z, s.w);
}

// The game's display: as in Rife.hlsl (CSRifeOverlay), it stays the same in A and B and shows some detail while the
// scene moves around it, for 3 pairs in a row. Here two are enough when the pixel also clearly does not go with the
// scene: A's pixel, moved as the scene does, is another one. (One would not do: white sky seen between leaves sliding
// by looks like white letters, once.)
float KeptLevel(float level) { return smoothstep(0.30, 0.60, level); }

float MovedDiffers(float2 p, float2 motion, float3 b) // with some tolerance: a pixel, and more for a fast motion
{
    static const float2 kAround[8] = {float2(1, 0), float2(-1, 0), float2(0, 1), float2(0, -1), float2(0.7, 0.7), float2(-0.7, 0.7),
        float2(0.7, -0.7), float2(-0.7, -0.7)};
    const float wide = 1.0 + 0.05 * length(motion);
    float least = Largest(abs(ColorA.SampleLevel(Linear, (p - motion) * InvOutSize, 0).rgb - b));
    [unroll] for (int i = 0; i < 8; ++i) {
        least = min(least, Largest(abs(ColorA.SampleLevel(Linear, (p - motion + kAround[i]) * InvOutSize, 0).rgb - b)));
        least = min(least, Largest(abs(ColorA.SampleLevel(Linear, (p - motion + kAround[i] * wide) * InvOutSize, 0).rgb - b)));
    }
    return least;
}

[numthreads(8, 8, 1)]
void CSPredictOverlay(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)OutSize.x || id.y >= (uint)OutSize.y) return;
    const int2 last = int2(OutSize) - 1;
    const float3 b = ColorB.Load(int3(id.xy, 0)).rgb;
    const float change = Largest(abs(ColorA.Load(int3(id.xy, 0)).rgb - b));
    if (change >= 0.08) {
        LevelOut[id.xy] = 0.0;
        return;
    }
    float lo = 1.0, hi = 0.0;
    [unroll] for (int j = -2; j <= 2; j += 2) {
        [unroll] for (int i = -2; i <= 2; i += 2) {
            const float l = Luma(ColorA.Load(int3(clamp(int2(id.xy) + int2(i, j), int2(0, 0), last), 0)).rgb);
            lo = min(lo, l);
            hi = max(hi, l);
        }
    }
    const float detail = smoothstep(0.08, 0.20, hi - lo);
    float grow = 0.0;
    [branch] if (detail > 0.0) {
        static const int2 kRing[8] = {int2(6, 0), int2(-6, 0), int2(0, 6), int2(0, -6), int2(4, 4), int2(-4, 4), int2(4, -4),
            int2(-4, -4)};
        float around = 0.0;
        [unroll] for (int k = 0; k < 8; ++k) {
            const int3 q = int3(clamp(int2(id.xy) + kRing[k], int2(0, 0), last), 0);
            around = max(around, Largest(abs(ColorA.Load(q).rgb - ColorB.Load(q).rgb)));
        }
        const float2 p = float2(id.xy) + 0.5;
        const float moved = 0.5 * length(Motion.SampleLevel(Linear, p * InvOutSize, 0));
        const float2 scene = SceneMotion(p), front = FrontMotion(p);
        const float sceneLen = length(scene), frontLen = length(front);
        float other = MovedDiffers(p, scene, b) * smoothstep(4.0, 8.0, sceneLen);
        if (SceneAt(p).z > 0.05 && frontLen > 6.0) { // over something that moves in front: it must not go with it either
            const float f = MovedDiffers(p, front, b) * smoothstep(4.0, 8.0, frontLen);
            other = sceneLen > 6.0 ? min(other, f) : f;
        }
        // Letters are strokes: the same in A and B over a good part of the pixels around. In leaves or gravel sliding by, a
        // pixel now and then happens to be the same.
        // Letters the scene shows through change a little with it: far less than if they moved with it.
        const float through = smoothstep(0.06, 0.14, other), limit = clamp(0.4 * other, 0.03, 0.05);
        float same = 0.0;
        [unroll] for (int n = 0; n < 25; ++n) {
            const int3 q = int3(clamp(int2(id.xy) + int2(n % 5, n / 5) - 2, int2(0, 0), last), 0);
            same += Largest(abs(ColorA.Load(q).rgb - ColorB.Load(q).rgb)) < limit ? 0.04 : 0.0;
        }
        const float still = 1.0 - smoothstep(0.012, 0.035, change);
        const float stays = max(still, through * (1.0 - smoothstep(0.25, 0.50, change / max(other, 0.001))) *
                                           (1.0 - smoothstep(0.04, 0.06, change)));
        grow = detail * max(0.25 * still * smoothstep(0.10, 0.18, same) * max(smoothstep(0.08, 0.16, around), smoothstep(0.5, 1.5, moved)),
            0.3 * stays * smoothstep(0.26, 0.40, same) * through);
    }
    LevelOut[id.xy] = saturate(Overlay.Load(int3(id.xy, 0)) + grow);
}

// Front or scenery: for each small pixel of B, whether A matches it where it would have been in the front (in place,
// or moved as the front does), and where it would have been in the scenery. RIFE's own motion there counts as well,
// and what the pixel was in the pair before.
[numthreads(8, 8, 1)]
void CSPredictFront(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)SmallSize.x || id.y >= (uint)SmallSize.y) return;
    const float2 s = float2(id.xy) + 0.5, p = s * SmallScale;
    const float2 scene = SceneMotion(p);
    const float near = smoothstep(0.02, 0.20, SceneAt(p - 0.5 * scene).z);
    if (near <= 0.0) { // only scenery around here
        ValuesOut[id.xy] = float4(0.0, 1.0, 0.0, 0.0);
        return;
    }
    const float2 front = FrontMotion(p);
    const int2 last = int2(SmallSize) - 1;
    float3 b[9];
    float3 mean = 0;
    int n = 0;
    [unroll] for (int j = -1; j <= 1; ++j) {
        [unroll] for (int i = -1; i <= 1; ++i) {
            b[n] = SmallB.Load(int3(clamp(int2(id.xy) + int2(i, j), int2(0, 0), last), 0)).rgb;
            mean += b[n++];
        }
    }
    mean /= 9.0;
    float contrast = 0, inPlace = 0, withFront = 0, withScene = 0;
    n = 0;
    [unroll] for (int y = -1; y <= 1; ++y) {
        [unroll] for (int x = -1; x <= 1; ++x) {
            const float2 q = s + float2(x, y);
            const float3 c = b[n++];
            contrast += Largest(abs(c - mean));
            inPlace += Largest(abs(c - SmallA.SampleLevel(Linear, q * InvSmallSize, 0).rgb));
            withFront += Largest(abs(c - SmallA.SampleLevel(Linear, (q - front / SmallScale) * InvSmallSize, 0).rgb));
            withScene += Largest(abs(c - SmallA.SampleLevel(Linear, (q - scene / SmallScale) * InvSmallSize, 0).rgb));
        }
    }
    contrast /= 9.0;
    const float offScene = withScene / 9.0, offFront = min(inPlace, withFront) / 9.0;
    // Compared with the detail there is: 0 = the same picture, 1 and more = another one.
    const float likeFront = 1.0 - smoothstep(0.35, 0.80, offFront / (contrast + 0.006));
    const float likeScene = 1.0 - smoothstep(0.35, 0.80, offScene / (contrast + 0.006));
    const float apart = length(scene - front);
    const float2 moves = FrontMoves(front, scene);
    float differ = near * smoothstep(4.0, 9.0, max(apart, length(scene - moves)));
    if (inPlace <= withFront) differ = max(differ, smoothstep(8.0, 14.0, length(scene)));
    // RIFE: does its motion there go with the front, with the scenery?
    const float unit = max(apart, 4.0);
    const float rifeFront = near * (1.0 - saturate(length(Motion.SampleLevel(Linear, (p - 0.5 * front) * InvOutSize, 0) - front) / unit));
    const float rifeScene = 1.0 - near * saturate(length(Motion.SampleLevel(Linear, (p - 0.5 * scene) * InvOutSize, 0) - scene) / unit);

    const float telling = smoothstep(0.010, 0.035, contrast) * smoothstep(0.015, 0.050, abs(offScene - offFront));
    float f = offScene > offFront ? telling * likeFront * (1.0 - likeScene) : 0.0;
    float g = offFront > offScene ? telling * likeScene * (1.0 - likeFront) : 0.0;
    const float clear = f * smoothstep(0.05, 0.10, offScene - offFront) * (1.0 - smoothstep(0.30, 0.45, offFront / (contrast + 0.006)));
    f = max(max(f * smoothstep(-0.10, 0.15, rifeFront), clear), smoothstep(0.90, 0.98, rifeFront) * (1.0 - g));
    g = max(g, smoothstep(0.90, 0.98, rifeScene) * (1.0 - smoothstep(0.02, 0.30, rifeFront)) * (1.0 - max(f, clear)) *
                (1.0 - smoothstep(0.06, 0.15, offScene))); // (RIFE says scenery, the picture does not: undecided)
    if (Memory > 0.5) {
        const float was = MaskBefore.SampleLevel(Linear, (p - moves) * InvOutSize, 0);
        f = max(f, 0.5 * smoothstep(0.80, 0.95, was) * (1.0 - g) * max(smoothstep(0.0, 0.10, rifeFront),
            smoothstep(0.02, 0.06, offScene) * (1.0 - smoothstep(0.02, 0.05, offFront))));
    }
    ValuesOut[id.xy] = float4(f + 0.02 * rifeFront, g + 0.02 * (1.0 - rifeFront), differ * near, 0.0);
}

// Undecided pixels take the side of the neighbours that look like them. Run 4 times, reading 1, 2, 4, then 8 pixels
// apart: up to 60 pixels of the picture away.
[numthreads(8, 8, 1)]
void CSPredictHandOn(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)SmallSize.x || id.y >= (uint)SmallSize.y) return;
    static const float kFall[3] = {1.0, 0.6, 0.15};
    const int2 last = int2(SmallSize) - 1;
    const float3 here = SmallB.Load(int3(id.xy, 0)).rgb;
    float2 sum = 0;
    float all = 0;
    [unroll] for (int j = -2; j <= 2; ++j) {
        [unroll] for (int i = -2; i <= 2; ++i) {
            const int3 q = int3(clamp(int2(id.xy) + int2(i, j) * Reach, int2(0, 0), last), 0);
            const float d = Largest(abs(SmallB.Load(q).rgb - here)) / 0.07;
            const float w = kFall[abs(i)] * kFall[abs(j)] * exp(-d * d);
            sum += w * Evidence.Load(q).xy;
            all += w;
        }
    }
    ValuesOut[id.xy] = float4(sum / all, Evidence.Load(int3(id.xy, 0)).z, 0.0);
}

[numthreads(8, 8, 1)]
void CSPredictMask(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)SmallSize.x || id.y >= (uint)SmallSize.y) return;
    const float4 e = Evidence.Load(int3(id.xy, 0));
    LevelOut[id.xy] = e.x / max(e.x + e.y, 1e-5) * e.z;
}

// The mask at the picture's size: each pixel follows the small pixels around that look like it.
[numthreads(8, 8, 1)]
void CSPredictOutline(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)OutSize.x || id.y >= (uint)OutSize.y) return;
    const float2 q = (float2(id.xy) + 0.5) / SmallScale - 0.5;
    const int2 b = int2(floor(q));
    const int2 last = int2(SmallSize) - 1;
    float m[16];
    float lo = 1.0, hi = 0.0;
    [unroll] for (int k = 0; k < 16; ++k) {
        m[k] = Mask.Load(int3(clamp(b + int2(k & 3, k >> 2) - 1, int2(0, 0), last), 0));
        lo = min(lo, m[k]);
        hi = max(hi, m[k]);
    }
    if (hi - lo < 0.02) { // no outline here
        LevelOut[id.xy] = hi;
        return;
    }
    const float3 here = ColorB.Load(int3(id.xy, 0)).rgb;
    float sum = 0, all = 0;
    [unroll] for (int i = 0; i < 16; ++i) {
        const int2 s = b + int2(i & 3, i >> 2) - 1;
        const float2 d = q - float2(s);
        const float c = Largest(abs(SmallB.Load(int3(clamp(s, int2(0, 0), last), 0)).rgb - here)) / 0.06;
        const float w = exp(-c * c - dot(d, d) / 1.2) + 1e-4 * exp(-dot(d, d));
        sum += w * m[i];
        all += w;
    }
    LevelOut[id.xy] = sum / all;
}

// ---- Once per frame --------------------------------------------------------------------------------------------------

static const float kRoom = 2.0; // the scenery is drawn out over this many times its push...
static const int kSteps = 16;   // ...looked along in this many steps

// How much shorter the scenery's push is at each place (small pixels), so that it never takes what is in front for
// scenery and never has to make up pixels: where it comes out from behind something, or from beyond the screen's edge,
// less and less of it goes on towards that edge. Only the part that comes out: what slides along the edge goes on, or
// upright lines would bend beside a ceiling.
[numthreads(8, 8, 1)]
void CSPredictShorten(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)SmallSize.x || id.y >= (uint)SmallSize.y) return;
    const float2 s = float2(id.xy) + 0.5, p = s * SmallScale;
    const float2 scene = SceneMotion(p), front = FrontMotion(p);
    const float2 push = Step * Share * scene / SmallScale;
    const float2 beside = Step * SceneAt(p - 0.5 * front).w * FrontMoves(front, scene) / SmallScale;
    float2 less = 0;
    [branch] if (dot(push, push) > 0.01) {
        for (int i = 1; i <= kSteps; ++i) {
            const float k = kRoom * float(i) / float(kSteps);
            const float2 from = s - k * push, seen = s - beside - k * (push - beside);
            const bool2 outside = from < 0.5 || from > SmallSize - 0.5;
            if (any(outside)) {
                less = push * float2(outside) * (1.0 - (float(i) - 0.5) / float(kSteps));
                break;
            }
            if (Largest(Mask.Gather(Linear, seen * InvSmallSize)) > 0.5) {
                // Which way the edge faces there: the scenery comes straight out from most of them, all of its push counts.
                float2 across = 0;
                [unroll] for (int n = 0; n < 9; ++n) {
                    const float2 o = float2(n % 3, n / 3) - 1.0;
                    across += o * Mask.SampleLevel(Linear, (seen + o * 6.0) * InvSmallSize, 0);
                }
                const float2 slides = push - beside;
                const float2 facing = across / max(length(across), 0.001);
                const float comesOut = dot(slides, facing);
                less = lerp(comesOut * facing, slides, smoothstep(0.35, 0.70, abs(comesOut) / max(length(slides), 0.001))) *
                       (1.0 - (float(i) - 0.5) / float(kSteps));
                break;
            }
        }
    }
    ShortOut[id.xy] = less;
}

[numthreads(8, 8, 1)]
void CSPredictShortenSmooth(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)SmallSize.x || id.y >= (uint)SmallSize.y) return;
    // 7x7 pixels, two by two.
    static const float kAt[4] = {-2.5, -0.5, 1.5, 3.0};
    static const float kOf[4] = {2.0, 2.0, 2.0, 1.0};
    float2 sum = 0;
    [unroll] for (int j = 0; j < 4; ++j)
        [unroll] for (int i = 0; i < 4; ++i)
            sum += kOf[i] * kOf[j] * Short.SampleLevel(Linear, (float2(id.xy) + 0.5 + float2(kAt[i], kAt[j])) * InvSmallSize, 0);
    ShortOut[id.xy] = sum / 49.0;
}

// The highest level among the 4x4 pixels around a position: the 2x2 a read there touches, plus a pixel of margin.
float HighestAround(Texture2D<float> tex, float2 p)
{
    float4 g = tex.Gather(Linear, (p + float2(-1.0, -1.0)) * InvOutSize);
    g = max(g, tex.Gather(Linear, (p + float2(1.0, -1.0)) * InvOutSize));
    g = max(g, tex.Gather(Linear, (p + float2(-1.0, 1.0)) * InvOutSize));
    g = max(g, tex.Gather(Linear, (p + float2(1.0, 1.0)) * InvOutSize));
    return Largest(g);
}

[numthreads(8, 8, 1)]
void CSPredictDraw(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)OutSize.x || id.y >= (uint)OutSize.y) return;
    const float2 p = float2(id.xy) + 0.5;
    const float3 here = ColorB.Load(int3(id.xy, 0)).rgb;
    const float keep = KeptLevel(Overlay.Load(int3(id.xy, 0)));
    float3 c = here;
    [branch] if (keep < 1.0) {
        const float2 scene = SceneMotion(p), front = FrontMotion(p);
        // What is in front covers the scenery.
        const float2 fromFront = p - Step * SceneAt(p - 0.5 * front).w * FrontMoves(front, scene);
        const float cover = smoothstep(0.35, 0.60, Outline.SampleLevel(Linear, fromFront * InvOutSize, 0));
        [branch] if (cover < 1.0) {
            const float2 from = p - Step * Share * scene + Short.SampleLevel(Linear, p * InvOutSize, 0) * SmallScale;
            c = SampleSharp(ColorB, from);
            // Hidden by the game's display in B: that piece of scenery, from A, unless something was in front of it there.
            const float hidden = KeptLevel(HighestAround(Overlay, from));
            [branch] if (hidden > 0.0) {
                const float2 before = from - scene;
                const bool inside = Memory > 0.5 && all(before > 1.0) && all(before < OutSize - 1.0);
                const float seen = inside ? (1.0 - KeptLevel(HighestAround(Overlay, before))) *
                                                (1.0 - smoothstep(0.15, 0.40, MaskBefore.SampleLevel(Linear, before * InvOutSize, 0)))
                                          : 0.0;
                c = lerp(c, lerp(here, ColorA.SampleLevel(Linear, before * InvOutSize, 0).rgb, seen), hidden);
            }
            c = lerp(c, here, smoothstep(0.35, 0.60, HighestAround(Outline, from))); // still the front: what is here stays
        }
        [branch] if (cover > 0.0)
            c = lerp(c, lerp(SampleSharp(ColorB, fromFront), here, KeptLevel(HighestAround(Overlay, fromFront))), cover);
        c = lerp(c, here, keep);
    }
    PictureOut[id.xy] = float4(c, 1.0);
}
