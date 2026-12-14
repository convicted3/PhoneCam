#include "gpu_fruc.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstring>

namespace phonecam {

namespace {

// ---- the parts of the FRUC library interface that PhoneCam uses (C ABI, see NVOFA_FRUC.pdf in the SDK) ----
struct FrucCreateParam {
    uint32_t width, height;
    void* device;          // null for CUDA: the current CUDA context is used
    int32_t resource_type; // 0 = CUDA
    int32_t surface;       // 0 = NV12
    int32_t cuda_type;     // 0 = CUdeviceptr
    uint32_t reserved[32];
};
struct FrucFrame {
    void* frame;           // address of a registered CUdeviceptr
    double timestamp;
    size_t pitch;          // 0 = tightly packed
    bool* repeated;        // out: the library gave the previous frame instead of a generated one
    uint32_t reserved[32];
};
union FrucSync {
    struct { uint64_t value; } fence;
    struct { uint64_t a, b; } mutex;
};
struct FrucIn {
    FrucFrame in;
    uint32_t skip_warp : 1;
    FrucSync wait;
    uint32_t reserved[32];
};
struct FrucOut {
    FrucFrame out;
    FrucSync signal;
    uint32_t reserved[32];
};
struct FrucRegister {
    void* resources[10];
    void* d3d11_fence;
    uint32_t count;
};
using FrucHandle = void*;
using PFrucCreate = int(__stdcall*)(const FrucCreateParam*, FrucHandle*);
using PFrucRegister = int(__stdcall*)(FrucHandle, const FrucRegister*);
using PFrucUnregister = int(__stdcall*)(FrucHandle, const FrucRegister*);
using PFrucProcess = int(__stdcall*)(FrucHandle, const FrucIn*, const FrucOut*);
using PFrucDestroy = int(__stdcall*)(FrucHandle);

// ---- CUDA driver API (nvcuda.dll comes with the NVIDIA driver) ----
using CUresult = int;
using CUdevice = int;
using CUcontext = void*;
using CUdeviceptr = unsigned long long;
using PcuInit = CUresult(__stdcall*)(unsigned);
using PcuDeviceGet = CUresult(__stdcall*)(CUdevice*, int);
using PcuCtxCreate = CUresult(__stdcall*)(CUcontext*, unsigned, CUdevice);
using PcuCtxDestroy = CUresult(__stdcall*)(CUcontext);
using PcuCtxSetCurrent = CUresult(__stdcall*)(CUcontext);
using PcuMemAlloc = CUresult(__stdcall*)(CUdeviceptr*, size_t);
using PcuMemFree = CUresult(__stdcall*)(CUdeviceptr);
using PcuMemcpyHtoD = CUresult(__stdcall*)(CUdeviceptr, const void*, size_t);
using PcuMemcpyDtoH = CUresult(__stdcall*)(void*, CUdeviceptr, size_t);
using PcuMemcpyDtoD = CUresult(__stdcall*)(CUdeviceptr, CUdeviceptr, size_t);

const char* FrucError(int s) {
    switch (s) {
    case 1: return "Optical Flow is not supported by this GPU";
    case 2: return "invalid pointer";
    case 3: return "invalid parameter";
    case 4: return "invalid handle";
    case 5: return "out of memory";
    case 6: return "out of video memory";
    case 9: return "optical flow failed";
    case 11: return "resource not registered";
    case 12: return "wrong call order";
    case 14: return "pipeline failed";
    default: return "error";
    }
}

std::wstring ExeDir() {
    wchar_t p[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p, n);
    size_t k = s.find_last_of(L"\\/");
    return k == std::wstring::npos ? L"." : s.substr(0, k);
}

// NvOFFRUC.dll next to the program, or in a "fruc" subfolder
std::wstring FindFruc() {
    std::wstring d = ExeDir();
    for (const wchar_t* sub : {L"\\NvOFFRUC.dll", L"\\fruc\\NvOFFRUC.dll"}) {
        std::wstring p = d + sub;
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
    }
    return L"";
}

}  // namespace

struct GpuFrameGen::Impl {
    HMODULE fruc = nullptr, cuda = nullptr;
    PFrucCreate Create = nullptr;
    PFrucRegister Register = nullptr;
    PFrucUnregister Unregister = nullptr;
    PFrucProcess Process = nullptr;
    PFrucDestroy Destroy = nullptr;
    PcuInit cuInit = nullptr;
    PcuDeviceGet cuDeviceGet = nullptr;
    PcuCtxCreate cuCtxCreate = nullptr;
    PcuCtxDestroy cuCtxDestroy = nullptr;
    PcuCtxSetCurrent cuCtxSetCurrent = nullptr;
    PcuMemAlloc cuMemAlloc = nullptr;
    PcuMemFree cuMemFree = nullptr;
    PcuMemcpyHtoD cuMemcpyHtoD = nullptr;
    PcuMemcpyDtoH cuMemcpyDtoH = nullptr;
    PcuMemcpyDtoD cuMemcpyDtoD = nullptr;
    CUcontext ctx = nullptr;
    struct Inst {
        FrucHandle h = nullptr;
        CUdeviceptr render[2] = {0, 0};
        CUdeviceptr interp = 0;
        bool registered = false;
    };
    std::vector<Inst> inst;
    int cur = 0;          // which render buffer gets the next frame
    size_t bytes = 0;     // one NV12 frame
};

GpuFrameGen::GpuFrameGen() : d_(new Impl) {}
GpuFrameGen::~GpuFrameGen() {
    Shutdown();
    if (d_->fruc) FreeLibrary(d_->fruc);
    if (d_->cuda) FreeLibrary(d_->cuda);
    delete d_;
}

bool GpuFrameGen::LibraryPresent() { return !FindFruc().empty(); }

void GpuFrameGen::Shutdown() {
    if (d_->ctx) d_->cuCtxSetCurrent(d_->ctx);
    for (auto& in : d_->inst) {
        if (in.h) d_->Destroy(in.h);
        for (CUdeviceptr p : {in.render[0], in.render[1], in.interp})
            if (p) d_->cuMemFree(p);
    }
    d_->inst.clear();
    if (d_->ctx) { d_->cuCtxDestroy(d_->ctx); d_->ctx = nullptr; }
    ok_ = false;
    count_ = 0;
}

bool GpuFrameGen::Init(int w, int h, int instances, std::string& err) {
    Shutdown();
    Impl& d = *d_;
    if (!d.cuda) {
        d.cuda = LoadLibraryW(L"nvcuda.dll");
        if (!d.cuda) { err = "no NVIDIA driver (nvcuda.dll)"; return false; }
    }
#define CU(name, sym) d.name = (decltype(d.name))GetProcAddress(d.cuda, sym); if (!d.name) { err = "nvcuda.dll: no " sym; return false; }
    CU(cuInit, "cuInit");
    CU(cuDeviceGet, "cuDeviceGet");
    CU(cuCtxCreate, "cuCtxCreate_v2");
    CU(cuCtxDestroy, "cuCtxDestroy_v2");
    CU(cuCtxSetCurrent, "cuCtxSetCurrent");
    CU(cuMemAlloc, "cuMemAlloc_v2");
    CU(cuMemFree, "cuMemFree_v2");
    CU(cuMemcpyHtoD, "cuMemcpyHtoD_v2");
    CU(cuMemcpyDtoH, "cuMemcpyDtoH_v2");
    CU(cuMemcpyDtoD, "cuMemcpyDtoD_v2");
#undef CU
    if (!d.fruc) {
        std::wstring path = FindFruc();
        if (path.empty()) { err = "NvOFFRUC.dll not found next to PhoneCam.exe"; return false; }
        // the folder of the DLL is searched for its own dependency (cudart64_110.dll)
        d.fruc = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!d.fruc) { err = "cannot load NvOFFRUC.dll (is cudart64_110.dll next to it?)"; return false; }
    }
#define FR(name, sym) d.name = (decltype(d.name))GetProcAddress(d.fruc, sym); if (!d.name) { err = "NvOFFRUC.dll: no " sym; return false; }
    FR(Create, "NvOFFRUCCreate");
    FR(Register, "NvOFFRUCRegisterResource");
    FR(Unregister, "NvOFFRUCUnregisterResource");
    FR(Process, "NvOFFRUCProcess");
    FR(Destroy, "NvOFFRUCDestroy");
#undef FR
    CUdevice dev = 0;
    if (d.cuInit(0) != 0 || d.cuDeviceGet(&dev, 0) != 0) { err = "CUDA is not available"; return false; }
    if (d.cuCtxCreate(&d.ctx, 0, dev) != 0) { d.ctx = nullptr; err = "cannot create a CUDA context"; return false; }
    d.cuCtxSetCurrent(d.ctx);
    d.bytes = (size_t)w * h * 3 / 2;
    d.inst.resize(instances < 1 ? 1 : instances);
    for (auto& in : d.inst) {
        for (CUdeviceptr* p : {&in.render[0], &in.render[1], &in.interp})
            if (d.cuMemAlloc(p, d.bytes) != 0) { err = "not enough video memory"; Shutdown(); return false; }
        FrucCreateParam cp{};
        cp.width = (uint32_t)w;
        cp.height = (uint32_t)h;
        cp.device = nullptr;
        cp.resource_type = 0;
        cp.surface = 0;
        cp.cuda_type = 0;
        int s = d.Create(&cp, &in.h);
        if (s != 0) { in.h = nullptr; err = std::string("NvOFFRUCCreate: ") + FrucError(s); Shutdown(); return false; }
        FrucRegister rp{};
        rp.resources[0] = &in.interp;
        rp.resources[1] = &in.render[0];
        rp.resources[2] = &in.render[1];
        rp.count = 3;
        s = d.Register(in.h, &rp);
        if (s != 0) { err = std::string("NvOFFRUCRegisterResource: ") + FrucError(s); Shutdown(); return false; }
        in.registered = true;
    }
    w_ = w;
    h_ = h;
    count_ = 0;
    d.cur = 0;
    mid_.assign(d.inst.size(), std::vector<uint8_t>(d.bytes));
    mid_t_.clear();
    ok_ = true;
    err_.clear();
    return true;
}

void GpuFrameGen::Reset() {
    // the library keeps the previous frame inside: start over by creating it again
    count_ = 0;
    mid_t_.clear();
    if (ok_) {
        std::string err;
        int n = (int)d_->inst.size();
        if (!Init(w_, h_, n, err)) { ok_ = false; err_ = err; }
    }
}

void GpuFrameGen::Push(const uint8_t* nv12, int w, int h, double t, const double* want, int n_want) {
    Impl& d = *d_;
    if (!ok_ || w != w_ || h != h_) return;
    d.cuCtxSetCurrent(d.ctx);
    std::swap(a_, b_);
    b_.assign(nv12, nv12 + d.bytes);
    const int slot = d.cur;
    d.cur ^= 1;
    if (d.cuMemcpyHtoD(d.inst[0].render[slot], nv12, d.bytes) != 0) { ok_ = false; err_ = "upload to the GPU failed"; return; }
    for (size_t i = 1; i < d.inst.size(); i++) d.cuMemcpyDtoD(d.inst[i].render[slot], d.inst[0].render[slot], d.bytes);
    mid_t_.clear();
    const bool pair = count_ >= 1;
    for (size_t i = 0; i < d.inst.size(); i++) {
        Impl::Inst& in = d.inst[i];
        bool use = pair && (int)i < n_want && want[i] > t1_ && want[i] < t;
        bool repeated = false;
        FrucIn ip{};
        ip.in.frame = &in.render[slot];
        ip.in.timestamp = t * 1000.0;
        ip.in.pitch = 0;
        ip.skip_warp = use ? 0 : 1;  // unused generators only take the frame in
        FrucOut op{};
        op.out.frame = &in.interp;
        op.out.timestamp = (use ? want[i] : t) * 1000.0;
        op.out.pitch = 0;
        op.out.repeated = &repeated;
        int s = d.Process(in.h, &ip, &op);
        if (s != 0) { ok_ = false; err_ = std::string("NvOFFRUCProcess: ") + FrucError(s); return; }
        if (use && !repeated) {
            d.cuMemcpyDtoH(mid_[mid_t_.size()].data(), in.interp, d.bytes);
            mid_t_.push_back(want[i]);
        }
    }
    t0_ = t1_;
    t1_ = t;
    count_ = std::min(count_ + 1, 2);
}

bool GpuFrameGen::Render(double t, uint8_t* out) {
    const size_t sz = (size_t)w_ * h_ * 3 / 2;
    if (count_ < 2) { memcpy(out, b_.data(), sz); return false; }
    // the nearest picture in time: the older frame, a generated one, or the newer frame
    const uint8_t* best = a_.data();
    double bd = std::fabs(t - t0_);
    bool gen = false;
    for (size_t i = 0; i < mid_t_.size(); i++) {
        double dd = std::fabs(t - mid_t_[i]);
        if (dd < bd) { bd = dd; best = mid_[i].data(); gen = true; }
    }
    if (std::fabs(t - t1_) < bd) { best = b_.data(); gen = false; }
    memcpy(out, best, sz);
    return gen;
}

}  // namespace phonecam
