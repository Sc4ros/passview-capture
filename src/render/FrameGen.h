#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <vector>

#include "pipeline/DisplayTracker.h"
#include "pipeline/LatencyStats.h"
#include "render/Cadence.h"
#include "render/FrameSignature.h"
#include "render/RifeEngine.h"

namespace pv {

// "Images générées": turns a game running at 30 images/s into 60 on screen.
//
// On a 60 Hz HDMI signal a 30 images/s game sends every picture twice. PassView spots the
// copies (FrameSignature) and shows a picture computed halfway between two real ones instead.
// The in-between picture of A and B is computed by RIFE (RifeEngine), a neural network, while A
// stays on screen one more frame, then shown one frame later:
//
//   arrives:  A   A   B   B   C   C
//   shown:    ·   ·   A  A|B  B  B|C                (+2 capture frames, about 33 ms at 60 Hz)
//
// That is the price, and it is why this is an option, off by default. When the game already
// sends 60 different pictures per second, PassView detects it and shows them straight away:
// nothing is added. Until RIFE is ready (or if it cannot run), pictures go straight through too.
// If RIFE is late for one picture, the real picture B is shown instead of A|B (no in-between
// for that picture, never a wait).
//
// "Fluidité : Prédiction" (SetPredict, experimental): no delay at all. Each new picture is shown the moment
// it arrives, and the frame after it shows that picture pushed half a step further along the motion that led
// to it (a guess, see Rife.hlsl): smooth while the motion goes on, wrong for one frame when it stops or turns
// at once. Where the motion looks about to end, the real picture stays.
//
//   arrives:  A   A   B   B   C   C
//   shown:    A  A+½  B  B+½  C  C+½                (no delay)
//
// "Fluidité max" (SetSmooth): one more capture frame of delay (+3 frames, about 50 ms). Each frame then
// shows the game as it was 3 frames earlier, so a game picture that stays 3 frames (the game was late)
// gets two in-betweens (at 1/3 and 2/3) instead of being shown twice, and RIFE has two frames for a
// regular in-between instead of one (see ProcessSmooth).
class FrameGen {
public:
    struct Output {
        ID3D11ShaderResourceView* srv = nullptr; // picture to show now
        bool generated = false;                  // srv is a computed picture
        bool showsReal = false;                  // a real picture reaches the screen now...
        FrameTiming timing;                      // ...and this is its timing (for the F3 stats)
        bool inBetweenDue = false;               // paced by the screen: the rest comes from FinishInBetween()
        // The same picture as the one given last time (a copy, a held picture): not presenting it
        // changes nothing on screen (VSync catch-up).
        bool repeat = false;
    };

    FrameGen() = default;
    FrameGen(const FrameGen&) = delete;
    FrameGen& operator=(const FrameGen&) = delete;

    bool Init(ID3D11Device* device, ID3D11DeviceContext* context);
    void Release();
    void Reset(); // forget the history (source changed, option toggled)

    // Called for every captured frame, after the renderer converted it to RGBA.
    Output Process(ID3D11Texture2D* frame, ID3D11ShaderResourceView* frameSrv, uint32_t width, uint32_t height,
        const FrameSignature& signature, const FrameTiming& timing);

    // With deferred storing on, keeping a copy of the new picture (and preparing it for RIFE, which
    // waits for the GPU) happens in AfterPresent() instead of in Process() whenever the picture is
    // not needed on screen right away: the picture shown now reaches Present sooner. AfterPresent()
    // must then be called after every Process(), before `frame` receives the next picture.
    void SetDeferredStore(bool on) { deferStore_ = on; }
    void AfterPresent();
    // VSync on, with Process() called before waiting for the screen. The new picture's copy and its
    // small version for RIFE are then queued on the GPU in Process(), and TryFlush(), called while
    // the screen is awaited, starts RIFE as soon as they are done. And when an in-between is due,
    // Process() does not wait for RIFE: it sets Output::inBetweenDue, and once the screen is ready
    // FinishInBetween() waits for RIFE and says what to show instead.
    void SetPacedByDisplay(bool on) { pacedByDisplay_ = on; }
    // `frameSrv` and `timing`: as given to Process(). RIFE may take waitMs more.
    Output FinishInBetween(ID3D11ShaderResourceView* frameSrv, const FrameTiming& timing, double waitMs);
    // Starts RIFE now if its input is back from the GPU, without ever waiting for the GPU. Returns
    // false while that input is still on its way (call again a little later; AfterPresent() then
    // does the rest anyway), true when nothing is left that could start sooner.
    bool TryFlush();

    // A 30 images/s game was detected and RIFE is ready: pictures are held back and in-betweens shown.
    bool Active() const { return cadence_.Active() && generating_; }
    uint64_t Generated() const { return generated_; }
    // "Fluidité : Prédiction": the game's motion so far, and how much of it the predictions missed (any unit,
    // only their ratio counts; still scenes are left out).
    double PredictMoved() const { return moved_; }
    double PredictMissed() const { return missed_; }
    // "Fluidité max" (see the class comment). Changing it starts again from the next picture.
    void SetSmooth(bool on);
    bool Smooth() const { return smooth_; }
    // "Fluidité : Prédiction" (see the class comment). Changing it starts again from the next picture.
    void SetPredict(bool on);
    bool Predict() const { return predict_; }
    // Capture frames each picture is held back while Active(): 2, 3 with "Fluidité max", 0 with the prediction.
    int DelayFrames() const { return predict_ ? 0 : smooth_ ? kSmoothLag : 2; }
    // Pictures shown again while generating, because nothing newer was ready for that frame (the game
    // picture lasted longer, or RIFE was late): each one is a small stutter on screen.
    uint64_t Held() const { return held_; }
    // Tests: the moment of the game the last picture given shows, in capture frames (FrameTiming::seq;
    // between two for an in-between), with "Fluidité max".
    double LastShownWhen() const { return last_.when; }

    // The engine computing the in-between pictures. It belongs to the caller and must outlive this
    // object's use of it. Without it (or until it is ready), pictures go straight through.
    void SetRife(RifeEngine* engine);
    uint64_t RifeFrames() const { return rifeFrames_; } // in-between pictures made by RIFE
    uint64_t RifeLate() const { return rifeLate_; }     // ...and those where RIFE was late (real picture shown)
    // ...and those RIFE finished less than 1 ms before the frame they are shown with arrived, or late:
    // with VSync, had no picture been waiting ahead for the screen, such an in-between could have missed
    // its refresh. (Measured on an RX 9060 XT in Normale, GPU otherwise idle: done 0.3 ms before on
    // average, 1.7 ms after for the slowest 1 %: the picture ahead is still needed.)
    uint64_t RifeTight() const { return rifeTight_; }
    StatSummary RifeReady() const { return rifeReady_.Summary(); } // RIFE done, ms after that frame arrived
    // In-betweens of a very fast camera turn, computed at half the work size (see StartRife).
    uint64_t FastPairs() const { return fastPairs_; }
    // How long after a new picture's arrival RIFE got it, and how long in-betweens waited for RIFE.
    StatSummary RifeStartDelay() const { return rifeStartDelay_.Summary(); }
    StatSummary RifeWaited() const { return rifeWaited_.Summary(); }

    // Tuning knobs (exposed for the offline test tool).
    struct Tuning {
        // How long the in-between may wait for RIFE when it is due. RIFE started a whole capture
        // frame (~17 ms) earlier, so it is normally done; past this, the real picture is shown.
        float rifeWaitMs = 6.0f;
        // VSync on, when the wait for the screen ended at a refresh (the previous picture just went
        // on screen): this picture is shown at the next refresh whenever it is presented before it,
        // so RIFE may take this long without delaying anything. (When the screen was ready at once,
        // rifeWaitMs as above.)
        float rifeWaitVsyncMs = 11.0f;
        // The scene sliding at least this far between two game pictures (in RIFE work-size pixels:
        // 250 picture pixels at 1080p in Normale, 220 in Haute): RIFE works at half its size for that
        // in-between. At its full size RIFE tears such pictures apart (wrong pixels on photos sliding
        // 320 / 480 pixels: 8 % / 49 %, at half size 3 % / 12 %); below about 250 pixels the full size
        // is the more accurate.
        float fastWorkShift = 125.0f;
    };
    Tuning& TuningParams() { return tuning_; }

    // The card sends compressed pictures: two copies of a picture may differ a little (see Cadence).
    void SetCompressedSource(bool compressed) { cadence_.SetMinLimit(compressed ? Cadence::kMaxLimit : Cadence::kMinLimitRaw); }
    float CopyChangeMax() const { return copyChangeMax_; } // how much copies differ, at most (since the last switch)
    uint64_t Starts() const { return starts_; } // how many times generation switched on

    // For the test tool: the RIFE in-between of two frames (waits for the engine), at moment t (0 = a,
    // 1 = b). Null on failure.
    ID3D11ShaderResourceView* InterpolateRifeForTest(ID3D11Texture2D* a, ID3D11Texture2D* b, uint32_t width, uint32_t height,
        const FrameSignature* sigA = nullptr, const FrameSignature* sigB = nullptr, float t = 0.5f);
    // For the test tool: b pushed on by `step` of the motion a -> b, from the pictures z, a, b of a game (the motion
    // z -> a tells whether a -> b's goes on). Null on failure.
    ID3D11ShaderResourceView* PredictForTest(ID3D11Texture2D* z, ID3D11Texture2D* a, ID3D11Texture2D* b, uint32_t width,
        uint32_t height, float step = 0.5f);

private:
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> color;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> colorSrv;
        FrameSignature signature;
        FrameTiming timing;
        std::vector<uint16_t> low; // RIFE work-size copy (fp16 planes, see RifeEngine::Job), while generating
        uint64_t id = 0;           // which picture it holds (see NoteShown)
        bool kept = false;         // "Fluidité max": part of the pictures still to be shown or interpolated
        bool forRife = false;      // ...and stored with its RIFE copy (or about to be)
    };
    // A RIFE job: its id (0 = none started) and whether it runs at half the work size.
    struct Ticket {
        uint64_t id = 0;
        bool half = false;
    };
    // "Fluidité max": an in-between to show with a given capture frame.
    struct Planned {
        bool valid = false;
        uint64_t showSeq = 0;      // the capture frame (FrameTiming::seq) it is shown with
        int a = -1, b = -1;        // slots of the pictures around it...
        uint64_t aId = 0, bId = 0; // ...still holding these pictures
        float t = 0.5f;            // its moment between them (RifeEngine::Job::timestep)
        double when = 0;           // the same in capture frames
        Ticket job;
    };
    static constexpr int kSlots = 4;      // 3 used without "Fluidité max"
    static constexpr int kSmoothLag = 3;  // capture frames each picture waits with "Fluidité max"
    static constexpr uint64_t kSmoothMaxGap = 8; // pictures further apart (a pause, a loading): no in-between

    Output ProcessFrame(ID3D11Texture2D* frame, ID3D11ShaderResourceView* frameSrv, uint32_t width, uint32_t height,
        const FrameSignature& signature, const FrameTiming& timing);
    // "Fluidité max" (see the class comment), from ProcessFrame once the picture is known to be new or a copy.
    Output ProcessSmooth(ID3D11Texture2D* frame, const FrameSignature& signature, const FrameTiming& timing, bool duplicate,
        Output out);
    // "Fluidité : Prédiction", from ProcessFrame once the picture is known to be new or a copy.
    Output ProcessPredict(ID3D11Texture2D* frame, const FrameSignature& signature, const FrameTiming& timing, bool duplicate,
        Output out);
    void ShowPrediction(const FrameTiming& timing, double waitMs, Output& out); // a frame after the newest picture
    float PredictStep(int after) const;
    void MakeField();                                  // from RIFE's motion just taken: what to push along (GPU)
    void DrawPrediction(const Slot& b, float step);    // into outSrv_
    void ScorePrediction();
    void ResetPrediction();
    Output ShowSmooth(const FrameTiming& timing, Output out);  // what goes on screen with this capture frame
    Output HoldSmooth(int p, Output out);                     // nothing new for this frame
    Output FinishSmooth(ID3D11ShaderResourceView* frameSrv, const FrameTiming& timing, double waitMs);
    bool FinishPlanned(int i, double waitMs, int64_t dueQpc, Output& out); // the planned in-between, if RIFE made it
    void ShowSmoothSlot(int slot, Output& out);
    int SmoothAt(uint64_t tau, int* next) const; // newest kept picture at or before tau (and the one after)
    int SmoothFreeSlot(uint64_t tau) const;
    void PlanInBetweens(int a, int b, uint64_t seq);
    void StartPlanned(int i);
    void DropSmooth();
    // Sets out.repeat from the id of the picture given (smooth path), and counts held pictures.
    void ShowId(Output& out, uint64_t id);
    // Sets out.repeat: is out.srv the picture given last time? frameSrv: the captured frame as it is.
    void NoteShown(Output& out, ID3D11ShaderResourceView* frameSrv);
    bool EnsureSize(uint32_t width, uint32_t height);
    int FreeSlot() const;
    void StoreFrame(int slot, ID3D11Texture2D* frame, const FrameSignature& sig, const FrameTiming& timing, bool shrink = false);
    void CopyPicture(int slot, ID3D11Texture2D* frame, bool shrink); // the GPU side of StoreFrame
    void FlushStore();                    // does a deferred CopyPicture now (the picture is needed now)
    void QueueRife(int a, int b);         // StartRife, once b is stored
    void Unbind();
    bool EnsureRifeSize();
    bool Shrink(Slot& s) { return QueueShrink(s) && ReadShrunk(s, true) > 0; } // fills s.low
    bool QueueShrink(Slot& s);            // GPU downscale of s into lowStaging_
    int ReadShrunk(Slot& s, bool wait);   // lowStaging_ -> s.low: 1 done, 0 failed, -1 not ready yet
    void StartRife(int a, int b);         // queues the in-between of slots a and b on the RIFE thread
    // The in-between of slots a and b at moment t, on the RIFE thread: replacing the jobs still waiting,
    // or after them. No job (id 0) when a picture has no RIFE copy (a downscale failed).
    Ticket SubmitRife(int a, int b, float t, bool replace);
    // Waits for RIFE, then draws into outSrv_. dueQpc: arrival of the frame the in-between is shown
    // with (0 = unknown), to see how early RIFE was done. newPair: the first in-between of these two
    // pictures (the still-overlay sureness grows once per pair).
    bool FinishRife(const Slot& a, const Slot& b, Ticket job, double waitMs, int64_t dueQpc = 0, bool newPair = true);
    // Its first half: RIFE's answer, awaited and put on the GPU, and the still overlays updated.
    bool TakeRife(const Slot& a, const Slot& b, Ticket job, double waitMs, int64_t dueQpc, bool newPair);
    // lw x lh: RIFE's answer size (0: the work size). predict: Rife.hlsl's Predict (null: zeros).
    void SetRifeParams(uint32_t lw = 0, uint32_t lh = 0, const float* predict = nullptr);

    ID3D11Device* device_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;

    uint32_t width_ = 0, height_ = 0;
    uint32_t failedW_ = 0, failedH_ = 0; // size whose resources could not be created (not retried)
    std::array<Slot, kSlots> slots_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> outSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> outUav_;

    // RIFE
    RifeEngine* rife_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csRifeDown_, csRifeOverlay_, csRifeWarp_, csRifePredict_, csPredict_[4];
    Microsoft::WRL::ComPtr<ID3D11Buffer> rifeParams_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> lowTex_, lowStaging_, flowTex_, maskTex_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> lowUav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> flowSrv_, maskSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> flowTexHalf_, maskTexHalf_; // the same at half the work size
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> flowSrvHalf_, maskSrvHalf_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> flowPrevTex_; // the prediction: the previous pair's motion
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> flowPrevSrv_;
    bool flowPrevValid_ = false;          // ...is there, and belongs to the pair just before
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> fieldSrv_[2]; // ...what to push the newest picture along
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> fieldUav_[2];
    // Still text/HUD detection (Rife.hlsl): per-pixel sureness, read from one, written to the other.
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> overlaySrv_[2];
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> overlayUav_[2];
    int overlayCur_ = 0;          // the one holding the latest values
    bool overlayClear_ = true;    // forget them before the next in-between (Reset, new size)
    uint32_t lowW_ = 0, lowH_ = 0;        // RIFE work size of the current picture size (0 = not ready)
    uint32_t halfW_ = 0, halfH_ = 0;      // half that, for very fast camera turns (0 = not available)
    uint32_t lowForW_ = 0, lowForH_ = 0;  // picture size those resources were made for
    uint32_t lowWantW_ = 0, lowWantH_ = 0; // work size asked for then (RifeEngine::WorkSize)
    bool lowFailed_ = false;
    bool generating_ = false;             // RIFE ready for this picture size (see Active())
    bool pairRife_ = false;               // the pending pair is computed by RIFE
    bool midShown_ = false;               // the in-between of (prev_, pending_) was shown (or skipped)
    uint64_t jobId_ = 0;                  // RIFE job of the pending pair
    bool jobHalf_ = false;                // ...computed at half the work size
    uint64_t fastPairs_ = 0;
    uint64_t nextJobId_ = 1;
    RifeEngine::Job rifeJob_;             // kept only for their memory, reused from one pair to the next
    RifeEngine::Result rifeResult_;
    uint64_t rifeFrames_ = 0, rifeLate_ = 0, rifeTight_ = 0;
    SampleStats rifeStartDelay_, rifeWaited_, rifeReady_;

    struct DeferredStore {
        int slot = -1;                    // slot waiting for its picture (-1 = none)
        ID3D11Texture2D* frame = nullptr; // the renderer's texture holding it until the next frame
        bool shrink = false;
        bool queued = false;              // copy and downscale already queued: only the readback is left
        int rifeFrom = -1;                // RIFE in-between (rifeFrom, slot) to start once stored
        std::array<int, 3> plans{};       // "Fluidité max": planned_ in-betweens to start once stored
        int planCount = 0;
    };
    bool deferStore_ = false;
    bool pacedByDisplay_ = false;
    DeferredStore deferred_;

    int prev_ = -1;    // last real picture on screen
    int pending_ = -1; // newest real picture, not shown yet
    // "Fluidité : Prédiction": prev_ is the newest picture (B), pending_ the one before it (A) until RIFE's
    // motion between them is taken.
    bool predict_ = false;
    bool predictDue_ = false;  // that motion is still to be taken...
    bool predictLate_ = false; // ...and was not there in time
    bool fieldReady_ = false;  // it was: B can be pushed along
    float predictStep_ = 0;    // how far outSrv_ shows it pushed (0: not drawn)
    int pairSpan_ = 2;         // capture frames from A to B
    struct Motion {
        float x = 0, y = 0;
    };
    std::array<std::vector<Motion>, 3> motion_; // ScorePrediction: the last pairs' motion, newest first
    int motionCount_ = 0;                       // ...how many follow each other
    double moved_ = 0, missed_ = 0;
    // "Fluidité max"
    bool smooth_ = false;
    std::array<Planned, 4> planned_;
    int newest_ = -1;  // newest real picture (kept)
    int due_ = -1;     // planned_ in-between awaited by FinishInBetween (VSync)
    struct Last {
        ID3D11ShaderResourceView* srv = nullptr; // the last picture given, to show again
        double when = -1e300;                    // its moment (capture frames)
        uint64_t id = 0;
    } last_;
    uint64_t overlayA_ = 0, overlayB_ = 0; // pictures of the pair the still-overlay sureness last grew with
    bool idSet_ = false;                   // ProcessFrame set Output::repeat itself (smooth path)
    uint64_t lastSeq_ = 0;                 // capture frame of the last call (a smaller one: the capture restarted)
    uint64_t held_ = 0;
    Cadence cadence_;  // spots the copies, decides when to generate
    uint64_t starts_ = 0;
    // Copies and new pictures since generation last switched (for the log): how much they changed.
    float copyChangeMax_ = 0, newChangeMin_ = 1e6f;
    uint64_t generated_ = 0;
    // Picture ids (Slot::id; each generated picture gets a new one): the captured frame's picture (its own,
    // or the one it is a copy of) and the last picture given.
    uint64_t pictureIds_ = 0, frameId_ = 0, shownId_ = 0;
    uint64_t drawnId_ = 0; // ...and the picture in outSrv_
    Tuning tuning_;
};

} // namespace pv
