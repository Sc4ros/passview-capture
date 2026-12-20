#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pv {

// "Fluidité : Prédiction": sorts RIFE's motion between the two newest game pictures (A, then B) into what the camera
// does to the scenery and what stands in front of it: the character, a weapon, a car driving by, the game's display.
//
// RIFE works on small pictures and its motion is smooth: around a character that stays in the middle of the screen
// while the camera turns, it goes from nothing to the scenery's motion over some 100 pixels. Pushed along it, the
// character's outline is dragged with the scenery and the scenery next to it stays behind. So the two are told apart
// here, on a coarse grid, and each motion is carried on across the other's place; the Predictor then finds the outline
// itself in the pictures, to the pixel. CPU only, no D3D: a fraction of a millisecond per pair.
class SceneLayers {
public:
    static constexpr int kCell = 8; // work-size pixels per cell of the grid, each way

    // RIFE's answer for the pair (see RifeEngine::Result), halfway between A and B.
    struct Flow {
        const uint16_t* planes = nullptr;       // 4 fp16 planes: offset into A (x, y), into B (x, y), in work-size pixels
        uint32_t planeWidth = 0, planeHeight = 0;
        uint32_t width = 0, height = 0;         // the part the picture covers: RIFE's work size
        float scaleX = 1, scaleY = 1;           // picture pixels per work-size pixel
    };

    // follows: this pair comes right after the last one given (its B is this A), whose motion then tells how much of this
    // pair's goes on. frames: how many capture frames the game took from A to B.
    void Update(const Flow& flow, bool follows, int frames);
    void Reset();

    int Cols() const { return cols_; }
    int Rows() const { return rows_; }
    // 4 values per cell: the scenery's motion from A to B (x, y, in picture pixels, seen halfway), how close something in
    // front is (0 to 1), and how much of the front's motion goes on (0 to 1).
    const std::vector<float>& Scene() const { return scene_; }
    // 4 values per cell: the motion of what is in front, carried on around it (x, y), then two unused.
    const std::vector<float>& Front() const { return front_; }
    // How much of the scenery's motion goes on, one value for all of it: pushed by different shares from one place to the
    // next, its straight lines would bend. 0: not known (no pair before), or the motion just turned.
    float Share() const { return share_; }

    // Over all pairs so far: the game's motion, and how much of it the pair before did not tell (any unit, only their
    // ratio counts; still scenes are left out).
    double Moved() const { return moved_; }
    double Missed() const { return missed_; }

private:
    struct Vec {
        float x = 0, y = 0;
    };
    struct Sum { // a motion (or any two values) and its weight
        float x = 0, y = 0, z = 0, w = 0;
    };
    using Grid = std::vector<float>;

    void ReadMotion(const Flow& flow);
    void FitCamera();                                             // camera_: the motion most of the picture agrees on
    void CarryOn(const std::vector<Sum>& in, std::vector<Sum>& out); // values where the weight is high, carried on elsewhere
    static Vec At(const std::vector<Vec>& m, int cols, int rows, float x, float y); // bilinear, in cells
    void Score(const std::vector<Vec>& before, float shareBefore, float ratio);

    int cols_ = 0, rows_ = 0;
    float cellX_ = 1, cellY_ = 1;       // picture pixels per cell
    std::vector<Vec> motion_, before_;  // this pair's motion, the pair before's
    std::vector<Vec> camera_;
    int frames_ = 2;                    // capture frames of the last pair
    bool known_ = false;                // before_ / share_ hold a pair
    std::vector<float> scene_, front_;
    float share_ = 0;
    double moved_ = 0, missed_ = 0;
    // Work memory, kept from one pair to the next.
    std::vector<Sum> in_, out_, around_, blurred_, below_;
    std::vector<std::vector<Sum>> levels_;
    Grid apart_, differs_, near_, top_, tmp_, sure_;
    std::vector<float> row_, count_;
};

} // namespace pv
