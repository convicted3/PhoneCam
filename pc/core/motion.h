// Video stabilisation and frame generation (motion-compensated interpolation) on the PC side.
// Both work on contiguous NV12 frames (luma w*h, then interleaved chroma w*h/2, stride = width).
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace phonecam {

class WorkPool;

// Small grey picture (one level of a pyramid), float luma.
struct Plane {
    int w = 0, h = 0;
    std::vector<float> p;
    float At(int x, int y) const { return p[(size_t)y * w + x]; }
    float Sample(float x, float y) const;  // bilinear, clamped to the borders
};

// Hand-shake removal: measures the camera motion between frames (translation, rotation, zoom), smooths the path
// (keeps intentional pans) and shifts each frame back. The picture is zoomed in by `zoom` to hide the borders.
class Stabilizer {
public:
    Stabilizer();
    ~Stabilizer();
    // In place. dt = seconds since the previous frame.
    void Process(uint8_t* nv12, int w, int h, double dt);
    void Reset();
    double zoom = 1.10;
    // last correction (for tests): output pixel o (centred) shows source pixel s*R(a)*(o/zoom) + (tx, ty)
    double corr_tx = 0, corr_ty = 0, corr_a = 0, corr_s = 0;
    // last measured motion prev -> cur (for tests)
    double meas_tx = 0, meas_ty = 0, meas_a = 0, meas_s = 0;
    int meas_inliers = 0;

private:
    std::unique_ptr<WorkPool> pool_;
    int w_ = 0, h_ = 0, k_ = 1;
    Plane l1_, l2_, pl1_, pl2_;  // current and previous pyramid levels
    bool have_prev_ = false;
    double P_[4] = {0, 0, 0, 0};  // accumulated camera path: tx, ty, angle, log-scale
    double S_[4] = {0, 0, 0, 0}, V_[4] = {0, 0, 0, 0};  // smoothed path and its velocity
    std::vector<uint8_t> out_;
};

// Frame generation: makes in-between pictures from two neighbouring frames by following the motion of each
// part of the picture (not a simple cross-fade), so 30 FPS video can be shown at 60 FPS.
// Common interface of the frame generators (CPU version below, NVIDIA GPU version in gpu_fruc.h).
class FrameGen {
public:
    virtual ~FrameGen() = default;
    // Adds the next source frame with its time (seconds). `want` = times inside (previous frame, this frame) that
    // will be asked for by Render (a generator that can only make pictures at fixed times makes those).
    virtual void Push(const uint8_t* nv12, int w, int h, double t, const double* want, int n_want) = 0;
    // Picture at time t (clamped to [T0, T1]) into out (w*h*3/2). true = a generated picture, not a copy.
    virtual bool Render(double t, uint8_t* out) = 0;
    virtual void Reset() = 0;
    // The generator broke down (GPU error); the caller switches to another one. Empty = fine.
    virtual std::string Error() const { return {}; }
    bool Ready() const { return count_ >= 2; }
    bool HasFrame() const { return count_ >= 1; }
    double T0() const { return t0_; }
    double T1() const { return t1_; }
    int Width() const { return w_; }
    int Height() const { return h_; }

protected:
    int w_ = 0, h_ = 0, count_ = 0;
    double t0_ = 0, t1_ = 0;
};

class FrameInterpolator : public FrameGen {
public:
    FrameInterpolator();
    ~FrameInterpolator() override;
    void Push(const uint8_t* nv12, int w, int h, double t, const double* = nullptr, int = 0) override;
    bool Render(double t, uint8_t* out) override;
    // Same, by the fraction between the two frames (0 = older frame, 1 = newer).
    bool RenderAlpha(double a, uint8_t* out);
    void Reset() override { count_ = 0; }

private:
    void Estimate();
    std::unique_ptr<WorkPool> pool_;
    int k_ = 1;
    std::vector<uint8_t> a_, b_;   // older and newer frame
    Plane a1_, a2_, b1_, b2_;      // their pyramid levels
    // motion field on a grid of the level-1 picture: vector from A to B in full-resolution pixels, per cell
    int gw_ = 0, gh_ = 0, cell_ = 8;  // cell size in level-1 pixels
    std::vector<float> vx_, vy_, bad_;
    float gu_ = 0, gv_ = 0;  // dominant motion (half-vector, level-2 pixels)
};

// Builds a picture of the luma downscaled by an integer factor k (box filter).
void Downscale(const uint8_t* y, int stride, int w, int h, int k, Plane& out, WorkPool* pool);
void Halve(const Plane& in, Plane& out);

}  // namespace phonecam
