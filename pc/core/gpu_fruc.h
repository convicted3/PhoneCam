// Frame generation on NVIDIA GPUs (RTX 20 and newer) with the FRUC library from the NVIDIA Optical Flow SDK.
// The library is not part of PhoneCam: NvOFFRUC.dll and cudart64_110.dll from the SDK are loaded at run time
// when they lie next to PhoneCam.exe (or in a "fruc" folder next to it). Without them the CPU generator is used.
#pragma once
#include <string>
#include <vector>

#include "motion.h"

namespace phonecam {

class GpuFrameGen : public FrameGen {
public:
    GpuFrameGen();
    ~GpuFrameGen() override;
    // Loads the libraries and prepares `instances` generators for w x h frames. err says why not.
    bool Init(int w, int h, int instances, std::string& err);
    bool Ok() const { return ok_; }
    void Push(const uint8_t* nv12, int w, int h, double t, const double* want, int n_want) override;
    bool Render(double t, uint8_t* out) override;
    void Reset() override;
    std::string Error() const override { return ok_ ? std::string() : err_; }
    // Whether the libraries can be found at all (cheap check, no GPU work).
    static bool LibraryPresent();

private:
    void Shutdown();
    struct Impl;
    Impl* d_;
    bool ok_ = false;
    std::string err_ = "not started";
    std::vector<uint8_t> a_, b_;                   // older and newer source frame
    std::vector<std::vector<uint8_t>> mid_;        // generated pictures between them
    std::vector<double> mid_t_;
};

}  // namespace phonecam
