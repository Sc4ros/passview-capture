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

    // For the test tool: the RIFE in-between of two frames (waits for the engine). Null on failure.
    ID3D11ShaderResourceView* InterpolateRifeForTest(ID3D11Texture2D* a, ID3D11Texture2D* b, uint32_t width, uint32_t height,
        const FrameSignature* sigA = nullptr, const FrameSignature* sigB = nullptr);

private:
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> color;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> colorSrv;
        FrameSignature signature;
        FrameTiming timing;
        std::vector<uint16_t> low; // RIFE work-size copy (fp16 planes, see RifeEngine::Job), while generating
        uint64_t id = 0;           // which picture it holds (see NoteShown)
    };

    Output ProcessFrame(ID3D11Texture2D* frame, ID3D11ShaderResourceView* frameSrv, uint32_t width, uint32_t height,
        const FrameSignature& signature, const FrameTiming& timing);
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
    // Waits for RIFE, then draws into outSrv_. dueQpc: arrival of the frame the in-between is shown
    // with (0 = unknown), to see how early RIFE was done.
    bool FinishRife(const Slot& a, const Slot& b, double waitMs, int64_t dueQpc = 0);
    void SetRifeParams(uint32_t lw = 0, uint32_t lh = 0); // lw x lh: RIFE's answer size (0: the work size)

    ID3D11Device* device_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;

    uint32_t width_ = 0, height_ = 0;
    uint32_t failedW_ = 0, failedH_ = 0; // size whose resources could not be created (not retried)
    std::array<Slot, 3> slots_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> outSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> outUav_;

    // RIFE
    RifeEngine* rife_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csRifeDown_, csRifeOverlay_, csRifeWarp_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> rifeParams_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> lowTex_, lowStaging_, flowTex_, maskTex_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> lowUav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> flowSrv_, maskSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> flowTexHalf_, maskTexHalf_; // the same at half the work size
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> flowSrvHalf_, maskSrvHalf_;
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
    };
    bool deferStore_ = false;
    bool pacedByDisplay_ = false;
    DeferredStore deferred_;

    int prev_ = -1;    // last real picture on screen
    int pending_ = -1; // newest real picture, not shown yet
    Cadence cadence_;  // spots the copies, decides when to generate
    uint64_t starts_ = 0;
    // Copies and new pictures since generation last switched (for the log): how much they changed.
    float copyChangeMax_ = 0, newChangeMin_ = 1e6f;
    uint64_t generated_ = 0;
    // Picture ids (Slot::id; each generated picture gets a new one): the captured frame's picture (its own,
    // or the one it is a copy of) and the last picture given.
    uint64_t pictureIds_ = 0, frameId_ = 0, shownId_ = 0;
    Tuning tuning_;
};

} // namespace pv
