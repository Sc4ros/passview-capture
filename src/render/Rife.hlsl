// Generated frames: the D3D11 side of RIFE.
//
// CSRifeDown: shrinks a captured picture to RIFE's work size (about 960x540), averaging 4x4 samples
//             per pixel, straight into the network's input format: red, green and blue planes in
//             half floats, padded with black to multiples of 32. The CPU reads it back and hands it
//             to the RIFE thread as it is.
// CSRifeWarp: builds the full-resolution in-between picture from RIFE's answer: for every pixel, two
//             motion vectors (where it comes from in picture A and in picture B) and a mix weight,
//             all computed at the small size and interpolated here. Same arithmetic as RIFE's own last
//             layers (backward warp, then A * m + B * (1 - m)), only at full resolution, and A and B
//             are read with a sharper filter than RIFE's bilinear one (SampleSharp) wherever the two
//             agree: a bilinear read between two pixels averages them, which blurs every moved
//             picture a little (measured: generated pictures had 60-80 % of the true picture's fine
//             detail, 70-90 % now, with the same accuracy). Where they disagree (RIFE's motion is
//             a little off), the soft read stays: a sharp double edge would look worse.
//
// CSPredict... ("Fluidité : Prédiction"): the next frame guessed from the newest picture alone, so nothing
//             waits for the picture after it (no added delay). See CSPredictMotionX.
//
// Text and HUD that stay put while the scene moves behind them (score, ammo, subtitles, names):
// RIFE sees the picture at half size, where thin letters weigh little against the moving scene
// around them, so its motion vectors carry the letters along with the scene and they wobble at
// 60 Hz. CSRifeOverlay keeps, for every pixel, how sure it is that the pixel is such an overlay
// (one value per pixel, kept from one in-between to the next), then CSRifeWarp uses it:
//   - it grows while the pixel stays the same in A and B and shows some detail (an edge, a
//     letter), while the scene a few pixels around it changes or RIFE moves the pixel anyway
//     (its vectors spill over from the moving scene nearby, even by a pixel or two, which is
//     what bends the letters): still while things move = drawn on top of them;
//   - it drops to zero as soon as the pixel really changes (a line of the scene sliding along
//     itself looks still too, but never quite: it stops growing there, and then drops).
// Sure pixels are taken from A and B in place instead of being moved, and a pixel of the moving
// scene never takes its colour from an overlay pixel (the overlay hides that part of the scene in
// that picture: the other picture is used). Growing takes 2-3 pictures in a row, so a thin
// object that only passes once over a still background is never frozen.

cbuffer RifeParams : register(b0)
{
    float2 OutSize;    // full-resolution picture
    float2 InvOutSize;
    float2 LowSize;    // RIFE work size
    float2 InvLowSize;
    float2 FlowScale;  // full-resolution pixels per work-size pixel
    float2 PadSize;    // RIFE's planes: work size rounded up to multiples of 32
    float4 Predict;    // prediction: x = 1 when FlowPrev holds the previous pair's motion, y = share of the
                       // motion from A to B to push B by (0.5: half a game picture further)
};

SamplerState Linear : register(s0);

Texture2D<float4> ColorA : register(t0);
Texture2D<float4> ColorB : register(t1);
Texture2D<float> Flow : register(t2); // 4 planes stacked vertically: A.x, A.y, B.x, B.y
Texture2D<float> Mask : register(t3); // weight of A, before the sigmoid
Texture2D<float> Overlay : register(t4); // how sure each pixel is a still overlay (see CSRifeOverlay)
Texture2D<float> FlowPrev : register(t5); // prediction: the previous pair's motion, as Flow
Texture2D<float4> Field : register(t6);   // prediction: motion (xy, full-resolution pixels) and how sure (z),
                                          // at the work size

RWTexture2D<unorm float4> Output : register(u0);
RWTexture2D<float> Planes : register(u1); // 3 planes stacked vertically: R, G, B
RWTexture2D<unorm float> OverlayOut : register(u2); // CSRifeOverlay: the same, updated with this pair
RWTexture2D<float4> FieldOut : register(u3);        // prediction: the next Field

static const float kStillLo = 0.012;    // colour change between A and B below which a pixel is still (3 levels)...
static const float kStillHi = 0.035;    // ...and above which it no longer counts as still (9 levels)
static const float kChanged = 0.08;     // change above which the pixel is no overlay at all (20 levels: more
                                        // than capture noise, MJPEG included)
static const float kDetailLo = 0.08;    // brightness range around the pixel that counts as detail...
static const float kDetailHi = 0.20;    // ...fully (letters, outlines)
static const float kAroundLo = 0.08;    // colour change a few pixels away that counts as "the scene moves"...
static const float kAroundHi = 0.16;    // ...fully
static const float kMovedLo = 0.5;      // RIFE moving this pixel by this many full-resolution pixels...
static const float kMovedHi = 1.5;      // ...fully counts as well
static const float kGrow = 0.25;        // sureness gained per pair of pictures with all three
static const float kSureLo = 0.30;      // sureness from which the pixel starts being kept in place...
static const float kSureHi = 0.60;      // ...and is fully kept (after 3 pairs: 1/10 s at 30 images/s)
static const float kSharpLo = 0.04;     // A and B moved to this pixel differing less than this: read sharp...
static const float kSharpHi = 0.10;     // ...and from this on, as RIFE (10 to 25 levels)

[numthreads(8, 8, 1)]
void CSRifeDown(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)PadSize.x || id.y >= (uint)PadSize.y) return;
    const uint planeH = (uint)PadSize.y;
    if (id.x >= (uint)LowSize.x || id.y >= (uint)LowSize.y) { // padding: black, as rife-ncnn-vulkan
        Planes[id.xy] = 0;
        Planes[uint2(id.x, id.y + planeH)] = 0;
        Planes[uint2(id.x, id.y + 2 * planeH)] = 0;
        return;
    }
    float4 sum = 0;
    [unroll] for (int j = 0; j < 4; ++j) {
        [unroll] for (int i = 0; i < 4; ++i) {
            const float2 p = (float2(id.xy) + (float2(i, j) + 0.5) * 0.25) * FlowScale; // full-resolution position
            sum += ColorA.SampleLevel(Linear, p * InvOutSize, 0);
        }
    }
    sum /= 16.0;
    Planes[id.xy] = sum.r;
    Planes[uint2(id.x, id.y + planeH)] = sum.g;
    Planes[uint2(id.x, id.y + 2 * planeH)] = sum.b;
}

// Bilinear read of a work-size texture at a position in work-size pixels (pixel centres at +0.5),
// with Load so the arithmetic is exact and the same on every GPU.
float PlaneAt(Texture2D<float> tex, int plane, float2 p)
{
    const float2 q = clamp(p - 0.5, 0.0, LowSize - 1.0);
    const int2 i0 = int2(floor(q));
    const int2 i1 = min(i0 + 1, int2(LowSize) - 1);
    const float2 t = q - float2(i0);
    const int dy = plane * int(PadSize.y);
    const float a = lerp(tex.Load(int3(i0.x, i0.y + dy, 0)), tex.Load(int3(i1.x, i0.y + dy, 0)), t.x);
    const float b = lerp(tex.Load(int3(i0.x, i1.y + dy, 0)), tex.Load(int3(i1.x, i1.y + dy, 0)), t.x);
    return lerp(a, b, t.y);
}

float4 FlowAt(float2 p)
{
    return float4(PlaneAt(Flow, 0, p), PlaneAt(Flow, 1, p), PlaneAt(Flow, 2, p), PlaneAt(Flow, 3, p));
}

float MaskAt(float2 p)
{
    return 1.0 / (1.0 + exp(-PlaneAt(Mask, 0, p))); // RIFE's sigmoid
}

float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// Catmull-Rom (bicubic) read of a full-resolution picture at a position in pixels (pixel centres at
// +0.5): 4x4 pixels in 9 bilinear reads. Kept within the 2x2 pixels around the position, so sharp
// edges get no halo.
float3 SampleSharp(Texture2D<float4> tex, float2 p)
{
    const float2 s = p - 0.5; // in pixel indices
    const float2 t = floor(s);
    const float2 f = s - t;
    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    const float2 w3 = f * f * (-0.5 + 0.5 * f);
    const float2 w12 = w1 + w2;
    const float2 u0 = (t - 0.5) * InvOutSize;              // pixel t - 1
    const float2 u12 = (t + 0.5 + w2 / w12) * InvOutSize;  // between pixels t and t + 1
    const float2 u3 = (t + 2.5) * InvOutSize;              // pixel t + 2
    float3 c = tex.SampleLevel(Linear, float2(u0.x, u0.y), 0).rgb * (w0.x * w0.y);
    c += tex.SampleLevel(Linear, float2(u12.x, u0.y), 0).rgb * (w12.x * w0.y);
    c += tex.SampleLevel(Linear, float2(u3.x, u0.y), 0).rgb * (w3.x * w0.y);
    c += tex.SampleLevel(Linear, float2(u0.x, u12.y), 0).rgb * (w0.x * w12.y);
    c += tex.SampleLevel(Linear, float2(u12.x, u12.y), 0).rgb * (w12.x * w12.y);
    c += tex.SampleLevel(Linear, float2(u3.x, u12.y), 0).rgb * (w3.x * w12.y);
    c += tex.SampleLevel(Linear, float2(u0.x, u3.y), 0).rgb * (w0.x * w3.y);
    c += tex.SampleLevel(Linear, float2(u12.x, u3.y), 0).rgb * (w12.x * w3.y);
    c += tex.SampleLevel(Linear, float2(u3.x, u3.y), 0).rgb * (w3.x * w3.y);
    const int2 last = int2(OutSize) - 1;
    const int2 i0 = clamp(int2(t), int2(0, 0), last), i1 = clamp(int2(t) + 1, int2(0, 0), last);
    const float3 q00 = tex.Load(int3(i0, 0)).rgb, q10 = tex.Load(int3(i1.x, i0.y, 0)).rgb;
    const float3 q01 = tex.Load(int3(i0.x, i1.y, 0)).rgb, q11 = tex.Load(int3(i1, 0)).rgb;
    return clamp(c, min(min(q00, q10), min(q01, q11)), max(max(q00, q10), max(q01, q11)));
}

// First pass for each in-between: updates the sureness of every pixel (Overlay: previous pairs,
// OverlayOut: with this pair too).
[numthreads(8, 8, 1)]
void CSRifeOverlay(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)OutSize.x || id.y >= (uint)OutSize.y) return;
    const float2 low = (float2(id.xy) + 0.5) / FlowScale;
    const float4 f = FlowAt(low) * FlowScale.xyxy;

    // Same colour in A and B, some detail around (5x5, every other pixel), and the scene changing
    // a few pixels away (8 places, 6 pixels around) or RIFE moving the pixel.
    const int2 last = int2(OutSize) - 1;
    const float3 change = abs(ColorA.Load(int3(id.xy, 0)).rgb - ColorB.Load(int3(id.xy, 0)).rgb);
    const float diff = max(change.r, max(change.g, change.b));
    if (diff >= kChanged) {
        OverlayOut[id.xy] = 0.0; // changed: not an overlay (or no longer: new text, scene cut)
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
    static const int2 kRing[8] = {int2(6, 0), int2(-6, 0), int2(0, 6), int2(0, -6), int2(4, 4), int2(-4, 4), int2(4, -4),
        int2(-4, -4)};
    float around = 0.0;
    [unroll] for (int k = 0; k < 8; ++k) {
        const int3 q = int3(clamp(int2(id.xy) + kRing[k], int2(0, 0), last), 0);
        const float3 c = abs(ColorA.Load(q).rgb - ColorB.Load(q).rgb);
        around = max(around, max(c.r, max(c.g, c.b)));
    }
    const float still = 1.0 - smoothstep(kStillLo, kStillHi, diff);
    const float detail = smoothstep(kDetailLo, kDetailHi, hi - lo);
    const float moving = max(smoothstep(kAroundLo, kAroundHi, around),
        smoothstep(kMovedLo, kMovedHi, max(length(f.xy), length(f.zw))));
    OverlayOut[id.xy] = saturate(Overlay.Load(int3(id.xy, 0)) + kGrow * still * detail * moving);
}

// How much a pixel is kept in place (Overlay: this pair's sureness, from CSRifeOverlay).
float KeptAt(int2 q) { return smoothstep(kSureLo, kSureHi, Overlay.Load(int3(q, 0))); }

// Whether a sample taken at this full-resolution position may touch a pixel kept in place: the
// most sure of the 4x4 pixels around it, so the 2x2 the sample reads plus a pixel of margin
// (letters' soft edges).
float OverlayNear(float2 p)
{
    float4 g = Overlay.Gather(Linear, (p + float2(-1.0, -1.0)) * InvOutSize);
    g = max(g, Overlay.Gather(Linear, (p + float2(1.0, -1.0)) * InvOutSize));
    g = max(g, Overlay.Gather(Linear, (p + float2(-1.0, 1.0)) * InvOutSize));
    g = max(g, Overlay.Gather(Linear, (p + float2(1.0, 1.0)) * InvOutSize));
    return smoothstep(kSureLo, kSureHi, max(max(g.x, g.y), max(g.z, g.w)));
}

[numthreads(8, 8, 1)]
void CSRifeWarp(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)OutSize.x || id.y >= (uint)OutSize.y) return;
    const float2 p = float2(id.xy) + 0.5;        // full-resolution pixel centre
    const float2 low = p / FlowScale;            // same place at the work size
    const float4 f = FlowAt(low) * FlowScale.xyxy;
    const float m = saturate(MaskAt(low));

    // RIFE's picture, where a sample landing on an overlay gives way to the other picture (when
    // both do, RIFE's own mix).
    const float2 pa = p + f.xy, pb = p + f.zw;
    // Read sharp where A and B agree (RIFE's motion is right there), as RIFE where they do not (a soft
    // mix hides a motion slightly off better than a sharp double edge).
    const float3 la = ColorA.SampleLevel(Linear, pa * InvOutSize, 0).rgb;
    const float3 lb = ColorB.SampleLevel(Linear, pb * InvOutSize, 0).rgb;
    const float3 sa = SampleSharp(ColorA, pa);
    const float3 sb = SampleSharp(ColorB, pb);
    const float3 gap = abs(sa - sb);
    const float agree = 1.0 - smoothstep(kSharpLo, kSharpHi, max(gap.r, max(gap.g, gap.b)));
    const float3 a = lerp(la, sa, agree), b = lerp(lb, sb, agree);
    const float wa = m * (1.0 - OverlayNear(pa)), wb = (1.0 - m) * (1.0 - OverlayNear(pb));
    const float3 moved = wa + wb > 1e-3 ? (a * wa + b * wb) / (wa + wb) : a * m + b * (1.0 - m);

    // The overlay itself stays where it is.
    const float keep = KeptAt(int2(id.xy));
    const float3 still = 0.5 * (ColorA.Load(int3(id.xy, 0)).rgb + ColorB.Load(int3(id.xy, 0)).rgb);
    Output[id.xy] = float4(lerp(moved, still, keep), 1.0);
}

// ---- "Fluidité : Prédiction" ------------------------------------------------------------------------------
//
// B (the newest real picture) is on screen at once. The frames after it, until the next picture comes, show B
// pushed further along the motion that led from A to it. RIFE gives that motion (as seen halfway between A and
// B); how much of it goes on is judged from the motion before it, Z -> A, read where the content was then.
// Measured on 70 moments of 60 images/s game recordings: a motion goes on at about the same pace whether it just
// started, speeds up or slows down by up to half; it does not when it turns, reverses, or nearly stops.
// Comparing speeds (the first version) stopped most predictions for nothing.
//
// Four small passes at the work size: the motion smoothed (X, then Y, where the sureness is worked out), then
// the sureness smoothed (X, Y): neighbours are pushed alike, so straight lines stay straight. Then CSRifePredict
// draws the picture.

static const float kGoesOn = 2.0;       // the motion before may have been this many times as long: slowing down by half
static const float kOffBase = 2.5;      // beyond that, or sideways, how far it may be off: pixels...
static const float kOffAlong = 0.40;    // ...plus this share of the motion's length, along it...
static const float kOffSide = 0.45;     // ...and sideways
static const float kLongest = 240.0;    // motions longer than this (pixels) are pushed as if this long
static const int kMotionReach = 4;      // smoothing of the motion: work-size pixels on each side (sigma 1.5)
static const float kMotionSigma = 1.5;
static const int kSureReach = 24;       // ...and of the sureness (sigma 10)
static const float kSureSigma = 10.0;

float2 MotionHere(int2 q) // from A to B, full-resolution pixels
{
    const int h = int(PadSize.y);
    return float2(Flow.Load(int3(q.x, q.y + 2 * h, 0)) - Flow.Load(int3(q.x, q.y, 0)),
               Flow.Load(int3(q.x, q.y + 3 * h, 0)) - Flow.Load(int3(q.x, q.y + h, 0))) * FlowScale;
}

float2 MotionBefore(float2 p) // from Z to A, at a work-size position
{
    return float2(PlaneAt(FlowPrev, 2, p) - PlaneAt(FlowPrev, 0, p), PlaneAt(FlowPrev, 3, p) - PlaneAt(FlowPrev, 1, p)) * FlowScale;
}

float Bell(int i, float sigma) { return exp(-0.5 * float(i * i) / (sigma * sigma)); }

[numthreads(8, 8, 1)]
void CSPredictMotionX(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)LowSize.x || id.y >= (uint)LowSize.y) return;
    float2 sum = 0;
    float all = 0;
    for (int i = -kMotionReach; i <= kMotionReach; ++i) {
        const float w = Bell(i, kMotionSigma);
        sum += MotionHere(int2(clamp(int(id.x) + i, 0, int(LowSize.x) - 1), id.y)) * w;
        all += w;
    }
    FieldOut[id.xy] = float4(sum / all, 0, 0);
}

[numthreads(8, 8, 1)]
void CSPredictMotionY(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)LowSize.x || id.y >= (uint)LowSize.y) return;
    float2 d = 0;
    float all = 0;
    for (int i = -kMotionReach; i <= kMotionReach; ++i) {
        const float w = Bell(i, kMotionSigma);
        d += Field.Load(int3(id.x, clamp(int(id.y) + i, 0, int(LowSize.y) - 1), 0)).xy * w;
        all += w;
    }
    d /= all;
    float sure = 0.0;
    if (Predict.x > 0.5) {
        const float2 before = MotionBefore(float2(id.xy) + 0.5 - d / FlowScale);
        const float len = max(length(d), 1e-3);
        const float2 dir = d / len;
        const float along = dot(before, dir); // of the motion before, along this one...
        const float side = length(before - along * dir); // ...and across it
        const float off = max(max(along - kGoesOn * len, -along), 0.0);
        const float a = off / (kOffBase + kOffAlong * len), b = side / (kOffBase + kOffSide * len);
        sure = exp(-(a * a + b * b));
    }
    FieldOut[id.xy] = float4(d, sure, 0);
}

[numthreads(8, 8, 1)]
void CSPredictSureX(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)LowSize.x || id.y >= (uint)LowSize.y) return;
    float sum = 0, all = 0;
    for (int i = -kSureReach; i <= kSureReach; ++i) {
        const float w = Bell(i, kSureSigma);
        sum += Field.Load(int3(clamp(int(id.x) + i, 0, int(LowSize.x) - 1), id.y, 0)).z * w;
        all += w;
    }
    FieldOut[id.xy] = float4(Field.Load(int3(id.xy, 0)).xy, sum / all, 0);
}

// Leaves what CSRifePredict pushes B by, for a whole game picture (xy).
[numthreads(8, 8, 1)]
void CSPredictSureY(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)LowSize.x || id.y >= (uint)LowSize.y) return;
    float sum = 0, all = 0;
    for (int i = -kSureReach; i <= kSureReach; ++i) {
        const float w = Bell(i, kSureSigma);
        sum += Field.Load(int3(id.x, clamp(int(id.y) + i, 0, int(LowSize.y) - 1), 0)).z * w;
        all += w;
    }
    const float2 push = Field.Load(int3(id.xy, 0)).xy * (sum / all);
    FieldOut[id.xy] = float4(push * min(1.0, kLongest / max(length(push), 1e-3)), sum / all, 0);
}

// The picture itself. Still overlays (text, HUD) stay in place, and no pixel takes its colour from one.
[numthreads(8, 8, 1)]
void CSRifePredict(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)OutSize.x || id.y >= (uint)OutSize.y) return;
    const float2 p = float2(id.xy) + 0.5;
    const float2 src = p - Predict.y * Field.SampleLevel(Linear, p * InvOutSize, 0).xy;
    const float keep = max(KeptAt(int2(id.xy)), OverlayNear(src));
    Output[id.xy] = float4(lerp(SampleSharp(ColorB, src), ColorB.Load(int3(id.xy, 0)).rgb, keep), 1.0);
}
