#include "overlay.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#include <wincodec.h>
#include <propvarutil.h>
#endif

namespace phonecam {

namespace {
const double kPi = 3.14159265358979323846;
const int kMaxSide = 2048;     // bigger pictures are scaled down when loading
const int kMaxFrames = 600;    // GIF frame limit
}  // namespace

// ------------------------------------------------------------------ decoding (WIC)
#ifdef _WIN32
namespace {
template <class T> struct Com {
    T* p = nullptr;
    ~Com() { if (p) p->Release(); }
    T** operator&() { return &p; }
    T* operator->() { return p; }
    operator T*() { return p; }
};

UINT MetaUInt(IWICMetadataQueryReader* q, const wchar_t* name, UINT def) {
    if (!q) return def;
    PROPVARIANT v;
    PropVariantInit(&v);
    UINT r = def;
    if (SUCCEEDED(q->GetMetadataByName(name, &v))) {
        if (v.vt == VT_UI1) r = v.bVal;
        else if (v.vt == VT_UI2) r = v.uiVal;
        else if (v.vt == VT_UI4) r = v.ulVal;
    }
    PropVariantClear(&v);
    return r;
}

// premultiplied "source over" of a frame onto the canvas
void Over(std::vector<uint8_t>& canvas, int cw, int ch, const std::vector<uint8_t>& src, int sw, int sh, int ox, int oy) {
    for (int y = 0; y < sh; y++) {
        int dy = oy + y;
        if (dy < 0 || dy >= ch) continue;
        for (int x = 0; x < sw; x++) {
            int dx = ox + x;
            if (dx < 0 || dx >= cw) continue;
            const uint8_t* s = &src[((size_t)y * sw + x) * 4];
            uint8_t* d = &canvas[((size_t)dy * cw + dx) * 4];
            int ia = 255 - s[3];
            for (int c = 0; c < 4; c++) d[c] = (uint8_t)(s[c] + (d[c] * ia + 127) / 255);
        }
    }
}
}  // namespace

bool LoadOverlayImage(const std::wstring& file, OverlayImage& out, std::wstring& err) {
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool co_ok = SUCCEEDED(co);
    bool ok = false;
    do {
        Com<IWICImagingFactory> f;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) {
            err = L"WIC";
            break;
        }
        Com<IWICBitmapDecoder> dec;
        if (FAILED(f->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) {
            err = L"format";
            break;
        }
        GUID fmt{};
        dec->GetContainerFormat(&fmt);
        bool gif = fmt == GUID_ContainerFormatGif;
        UINT n = 0;
        dec->GetFrameCount(&n);
        if (n == 0) { err = L"empty"; break; }
        if (!gif) n = 1;
        n = std::min<UINT>(n, kMaxFrames);
        // canvas size: GIF logical screen, otherwise the first frame
        UINT cw = 0, ch = 0;
        if (gif) {
            Com<IWICMetadataQueryReader> gq;
            if (SUCCEEDED(dec->GetMetadataQueryReader(&gq))) {
                cw = MetaUInt(gq, L"/logscrdesc/Width", 0);
                ch = MetaUInt(gq, L"/logscrdesc/Height", 0);
            }
        }
        {
            Com<IWICBitmapFrameDecode> fr0;
            if (FAILED(dec->GetFrame(0, &fr0))) { err = L"frame"; break; }
            UINT w0, h0;
            fr0->GetSize(&w0, &h0);
            if (!cw || !ch) { cw = w0; ch = h0; }
        }
        // scale factor for huge pictures
        double sc = std::min(1.0, (double)kMaxSide / std::max(cw, ch));
        UINT ow = std::max(1u, (UINT)lround(cw * sc)), oh = std::max(1u, (UINT)lround(ch * sc));
        std::vector<uint8_t> canvas((size_t)cw * ch * 4, 0), prev;
        out = OverlayImage{};
        out.w = (int)ow;
        out.h = (int)oh;
        bool fail = false;
        for (UINT i = 0; i < n && !fail; i++) {
            Com<IWICBitmapFrameDecode> fr;
            if (FAILED(dec->GetFrame(i, &fr))) { fail = i == 0; break; }
            UINT fw, fh;
            fr->GetSize(&fw, &fh);
            Com<IWICBitmapSource> conv;
            if (FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppPBGRA, fr, &conv))) { fail = true; break; }
            std::vector<uint8_t> px((size_t)fw * fh * 4);
            if (FAILED(conv->CopyPixels(nullptr, fw * 4, (UINT)px.size(), px.data()))) { fail = true; break; }
            int delay = 100, disposal = 0, left = 0, top = 0;
            if (gif) {
                Com<IWICMetadataQueryReader> q;
                if (SUCCEEDED(fr->GetMetadataQueryReader(&q))) {
                    left = (int)MetaUInt(q, L"/imgdesc/Left", 0);
                    top = (int)MetaUInt(q, L"/imgdesc/Top", 0);
                    delay = (int)MetaUInt(q, L"/grctlext/Delay", 10) * 10;
                    disposal = (int)MetaUInt(q, L"/grctlext/Disposal", 0);
                }
                if (delay < 10) delay = 100;  // 0 = "as fast as possible": 100 ms like browsers; 10 ms is kept (60 FPS GIFs use 20/20/10)
                if (disposal == 3) prev = canvas;
                Over(canvas, (int)cw, (int)ch, px, (int)fw, (int)fh, left, top);
            } else {
                canvas.swap(px);
                cw = fw;
                ch = fh;
            }
            // store (scaled if needed)
            std::vector<uint8_t> frame((size_t)ow * oh * 4);
            if (ow == cw && oh == ch) {
                frame = canvas;
            } else {  // box filter down-scale
                for (UINT y = 0; y < oh; y++) {
                    UINT y0 = y * ch / oh, y1 = std::max(y0 + 1, (y + 1) * ch / oh);
                    for (UINT x = 0; x < ow; x++) {
                        UINT x0 = x * cw / ow, x1 = std::max(x0 + 1, (x + 1) * cw / ow);
                        unsigned s[4] = {0, 0, 0, 0}, cnt = 0;
                        for (UINT yy = y0; yy < y1; yy++)
                            for (UINT xx = x0; xx < x1; xx++, cnt++)
                                for (int c = 0; c < 4; c++) s[c] += canvas[((size_t)yy * cw + xx) * 4 + c];
                        for (int c = 0; c < 4; c++) frame[((size_t)y * ow + x) * 4 + c] = (uint8_t)(s[c] / cnt);
                    }
                }
            }
            out.frames.push_back(std::move(frame));
            out.delays_ms.push_back(delay);
            out.total_ms += delay;
            if (gif) {
                if (disposal == 2) {  // restore to background (transparent) in the frame's rectangle
                    for (int y = top; y < top + (int)fh && y < (int)ch; y++)
                        for (int x = left; x < left + (int)fw && x < (int)cw; x++)
                            if (x >= 0 && y >= 0) memset(&canvas[((size_t)y * cw + x) * 4], 0, 4);
                } else if (disposal == 3 && !prev.empty()) {
                    canvas = prev;
                }
            }
        }
        if (fail || out.frames.empty()) { err = L"decode"; break; }
        ok = true;
    } while (false);
    if (co_ok) CoUninitialize();
    return ok;
}
#else
bool LoadOverlayImage(const std::wstring&, OverlayImage&, std::wstring& err) {
    err = L"unsupported";
    return false;
}
#endif

// ------------------------------------------------------------------ layers
int Overlays::Add(const OverlayLayer& layer, std::shared_ptr<OverlayImage> img) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = std::make_unique<Item>();
    it->layer = layer;
    it->img = std::move(img);
    items_.push_back(std::move(it));
    return (int)items_.size() - 1;
}

void Overlays::Remove(int i) {
    std::lock_guard<std::mutex> lk(mu_);
    if (i >= 0 && i < (int)items_.size()) items_.erase(items_.begin() + i);
}

void Overlays::Clear() {
    std::lock_guard<std::mutex> lk(mu_);
    items_.clear();
}

int Overlays::Count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return (int)items_.size();
}

OverlayLayer Overlays::Get(int i) const {
    std::lock_guard<std::mutex> lk(mu_);
    return i >= 0 && i < (int)items_.size() ? items_[i]->layer : OverlayLayer{};
}

void Overlays::Set(int i, const OverlayLayer& l) {
    std::lock_guard<std::mutex> lk(mu_);
    if (i >= 0 && i < (int)items_.size()) items_[i]->layer = l;
}

void Overlays::MoveTo(int i, int to) {
    std::lock_guard<std::mutex> lk(mu_);
    int n = (int)items_.size();
    if (i < 0 || i >= n) return;
    to = std::max(0, std::min(n - 1, to));
    auto p = std::move(items_[i]);
    items_.erase(items_.begin() + i);
    items_.insert(items_.begin() + to, std::move(p));
}

double Overlays::AspectOf(const Item& it) {
    if (!it.img || it.img->w <= 0) return 1.0;
    const OverlayLayer& l = it.layer;
    double cw = std::max(0.001, l.crop_r - l.crop_l), ch = std::max(0.001, l.crop_b - l.crop_t);
    return (it.img->h * ch) / (it.img->w * cw);
}

double Overlays::Aspect(int i) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (i < 0 || i >= (int)items_.size()) return 1.0;
    return AspectOf(*items_[i]);
}

std::shared_ptr<OverlayImage> Overlays::Image(int i) const {
    std::lock_guard<std::mutex> lk(mu_);
    return i >= 0 && i < (int)items_.size() ? items_[i]->img : nullptr;
}

bool Overlays::AnyVisible() const {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& it : items_)
        if (it->layer.visible && it->layer.opacity > 0.004) return true;
    return false;
}

void Overlays::Geometry(const OverlayLayer& l, double aspect, int w, int h, double& dw, double& dh) {
    dw = std::max(2.0, l.size * std::min(w, h));
    dh = std::max(2.0, dw * aspect);
}

void Overlays::Corners(int i, int w, int h, double xy[8]) const {
    OverlayLayer l = Get(i);
    double dw, dh;
    Geometry(l, Aspect(i), w, h, dw, dh);
    double c = cos(l.rot * kPi / 180), s = sin(l.rot * kPi / 180);
    double cx = l.cx * w, cy = l.cy * h;
    const double u[4] = {-dw / 2, dw / 2, dw / 2, -dw / 2}, v[4] = {-dh / 2, -dh / 2, dh / 2, dh / 2};
    for (int k = 0; k < 4; k++) {
        xy[2 * k] = cx + u[k] * c - v[k] * s;
        xy[2 * k + 1] = cy + u[k] * s + v[k] * c;
    }
}

int Overlays::HitTest(double fx, double fy, int w, int h) const {
    std::lock_guard<std::mutex> lk(mu_);
    for (int i = (int)items_.size() - 1; i >= 0; i--) {
        const auto& it = items_[i];
        if (!it->layer.visible || !it->img) continue;
        double dw, dh;
        Geometry(it->layer, AspectOf(*it), w, h, dw, dh);
        double dx = fx * w - it->layer.cx * w, dy = fy * h - it->layer.cy * h;
        double c = cos(it->layer.rot * kPi / 180), s = sin(it->layer.rot * kPi / 180);
        double u = dx * c + dy * s, v = -dx * s + dy * c;
        if (fabs(u) <= dw / 2 && fabs(v) <= dh / 2) return i;
    }
    return -1;
}

// ------------------------------------------------------------------ rendering
void Overlays::Render(Item& it, int fi, int w, int h) {
    const OverlayImage& img = *it.img;
    const OverlayLayer& l = it.layer;
    double dw, dh;
    Geometry(l, AspectOf(it), w, h, dw, dh);
    double c = cos(l.rot * kPi / 180), s = sin(l.rot * kPi / 180);
    double cx = l.cx * w, cy = l.cy * h;
    const double cl = std::max(0.0, std::min(1.0, l.crop_l)), ct = std::max(0.0, std::min(1.0, l.crop_t));
    const double ccw = std::max(0.001, std::min(1.0, l.crop_r) - cl), cch = std::max(0.001, std::min(1.0, l.crop_b) - ct);
    // bounding box
    double hx = fabs(dw / 2 * c) + fabs(dh / 2 * s), hy = fabs(dw / 2 * s) + fabs(dh / 2 * c);
    int x0 = std::max(0, (int)floor(cx - hx - 1)) & ~1, y0 = std::max(0, (int)floor(cy - hy - 1)) & ~1;
    int x1 = std::min(w, (int)ceil(cx + hx + 1)), y1 = std::min(h, (int)ceil(cy + hy + 1));
    if (x1 & 1) x1 = std::min(w & ~1, x1 + 1);
    if (y1 & 1) y1 = std::min(h & ~1, y1 + 1);
    it.bx = x0;
    it.by = y0;
    it.bw = std::max(0, x1 - x0) & ~1;
    it.bh = std::max(0, y1 - y0) & ~1;
    size_t n = (size_t)it.bw * it.bh;
    it.ya.assign(n, 0);
    it.a.assign(n, 0);
    it.ca.assign(n / 4, 0);
    it.cu.assign(n / 4, 0);
    it.cv.assign(n / 4, 0);
    if (!n) return;

    // source, reduced by a box filter when it is much bigger than the target (avoids shimmering)
    const std::vector<uint8_t>* src = &img.frames[fi];
    int sw = img.w, sh = img.h;
    std::vector<uint8_t> small;
    int f = (int)std::floor(std::min(sw * ccw / dw, sh * cch / dh) / 1.5);
    if (f >= 2) {
        int nw = sw / f, nh = sh / f;
        small.resize((size_t)nw * nh * 4);
        for (int y = 0; y < nh; y++)
            for (int x = 0; x < nw; x++) {
                unsigned acc[4] = {0, 0, 0, 0};
                for (int yy = 0; yy < f; yy++)
                    for (int xx = 0; xx < f; xx++)
                        for (int k = 0; k < 4; k++) acc[k] += (*src)[(((size_t)(y * f + yy)) * sw + x * f + xx) * 4 + k];
                for (int k = 0; k < 4; k++) small[((size_t)y * nw + x) * 4 + k] = (uint8_t)(acc[k] / (f * f));
            }
        src = &small;
        sw = nw;
        sh = nh;
    }
    const uint8_t* S = src->data();
    // crop window in source pixels (outside of it the picture is transparent)
    const int kx0 = (int)floor(cl * sw), ky0 = (int)floor(ct * sh);
    const int kx1 = std::max(kx0 + 1, (int)ceil((cl + ccw) * sw)), ky1 = std::max(ky0 + 1, (int)ceil((ct + cch) * sh));
    auto px = [&](int x, int y, int k) -> double {
        if (x < kx0 || y < ky0 || x >= std::min(kx1, sw) || y >= std::min(ky1, sh)) return 0.0;
        return S[((size_t)y * sw + x) * 4 + k];
    };
    const bool bt709 = std::min(w, h) >= 720;
    const double ky[3] = {bt709 ? 0.1826 : 0.2568, bt709 ? 0.6142 : 0.5041, bt709 ? 0.0620 : 0.0979};
    const double ku[3] = {bt709 ? -0.1006 : -0.1482, bt709 ? -0.3386 : -0.2910, 0.4392};
    const double kv[3] = {0.4392, bt709 ? -0.3989 : -0.3678, bt709 ? -0.0403 : -0.0714};
    const double op = std::max(0.0, std::min(1.0, l.opacity));
    std::vector<float> up(n), vp(n), al(n);
    for (int y = 0; y < it.bh; y++) {
        for (int x = 0; x < it.bw; x++) {
            double dx = it.bx + x + 0.5 - cx, dy = it.by + y + 0.5 - cy;
            double u = dx * c + dy * s, v = -dx * s + dy * c;
            double sx = (cl + (u / dw + 0.5) * ccw) * sw - 0.5, sy = (ct + (v / dh + 0.5) * cch) * sh - 0.5;
            if (sx < kx0 - 1 || sy < ky0 - 1 || sx > kx1 || sy > ky1) continue;
            int ix = (int)floor(sx), iy = (int)floor(sy);
            double fx = sx - ix, fy = sy - iy;
            double b[4];  // B, G, R, A premultiplied
            for (int k = 0; k < 4; k++) {
                double top = px(ix, iy, k) * (1 - fx) + px(ix + 1, iy, k) * fx;
                double bot = px(ix, iy + 1, k) * (1 - fx) + px(ix + 1, iy + 1, k) * fx;
                b[k] = (top * (1 - fy) + bot * fy) * op;
            }
            double a = b[3] / 255.0;
            if (a <= 0.0) continue;
            double R = b[2], G = b[1], B = b[0];
            size_t i = (size_t)y * it.bw + x;
            it.ya[i] = (uint8_t)std::min(255.0, std::max(0.0, 16 * a + ky[0] * R + ky[1] * G + ky[2] * B + 0.5));
            it.a[i] = (uint8_t)std::min(255.0, a * 255 + 0.5);
            al[i] = (float)a;
            up[i] = (float)(128 * a + ku[0] * R + ku[1] * G + ku[2] * B);
            vp[i] = (float)(128 * a + kv[0] * R + kv[1] * G + kv[2] * B);
        }
    }
    int cw = it.bw / 2;
    for (int y = 0; y < it.bh / 2; y++)
        for (int x = 0; x < cw; x++) {
            size_t i0 = (size_t)(2 * y) * it.bw + 2 * x, i1 = i0 + it.bw;
            float a = (al[i0] + al[i0 + 1] + al[i1] + al[i1 + 1]) / 4;
            float u = (up[i0] + up[i0 + 1] + up[i1] + up[i1 + 1]) / 4;
            float v = (vp[i0] + vp[i0 + 1] + vp[i1] + vp[i1 + 1]) / 4;
            size_t j = (size_t)y * cw + x;
            it.ca[j] = (uint8_t)std::min(255.f, a * 255 + 0.5f);
            it.cu[j] = (uint8_t)std::min(255.f, std::max(0.f, u + 0.5f));
            it.cv[j] = (uint8_t)std::min(255.f, std::max(0.f, v + 0.5f));
        }
}

static inline uint8_t Blend(uint8_t dst, uint8_t a, uint8_t premul) {
    int v = ((dst * (255 - a) + 127) * 257 >> 16) + premul;  // dst*(1-a) + src*a
    return (uint8_t)(v > 255 ? 255 : v);
}

void Overlays::Compose(uint8_t* Y, int ys, uint8_t* UV, int uvs, int w, int h, int64_t now_ms) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& p : items_) {
        Item& it = *p;
        const OverlayLayer& l = it.layer;
        if (!l.visible || l.opacity <= 0.004 || !it.img || it.img->frames.empty()) continue;
        int fi = 0;
        if (it.img->frames.size() > 1 && it.img->total_ms > 0) {
            int t = (int)(now_ms % it.img->total_ms);
            while (fi + 1 < (int)it.img->frames.size() && t >= it.img->delays_ms[fi]) t -= it.img->delays_ms[fi++];
        }
        const OverlayLayer& k = it.key_layer;
        bool same = it.key_frame == fi && it.key_w == w && it.key_h == h && k.cx == l.cx && k.cy == l.cy &&
                    k.size == l.size && k.rot == l.rot && k.opacity == l.opacity && k.crop_l == l.crop_l &&
                    k.crop_t == l.crop_t && k.crop_r == l.crop_r && k.crop_b == l.crop_b;
        if (!same) {
            Render(it, fi, w, h);
            it.key_frame = fi;
            it.key_w = w;
            it.key_h = h;
            it.key_layer = l;
        }
        for (int y = 0; y < it.bh; y++) {
            uint8_t* d = Y + (size_t)(it.by + y) * ys + it.bx;
            const uint8_t* a = &it.a[(size_t)y * it.bw];
            const uint8_t* s = &it.ya[(size_t)y * it.bw];
            for (int x = 0; x < it.bw; x++)
                if (a[x]) d[x] = Blend(d[x], a[x], s[x]);
        }
        int cw = it.bw / 2;
        for (int y = 0; y < it.bh / 2; y++) {
            uint8_t* d = UV + (size_t)(it.by / 2 + y) * uvs + it.bx;
            const uint8_t* a = &it.ca[(size_t)y * cw];
            const uint8_t* u = &it.cu[(size_t)y * cw];
            const uint8_t* v = &it.cv[(size_t)y * cw];
            for (int x = 0; x < cw; x++)
                if (a[x]) {
                    d[2 * x] = Blend(d[2 * x], a[x], u[x]);
                    d[2 * x + 1] = Blend(d[2 * x + 1], a[x], v[x]);
                }
        }
    }
}

}  // namespace phonecam
