#include "overlay.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <wincodec.h>
#include <propvarutil.h>
#endif

namespace phonecam {

namespace {
const double kPi = 3.14159265358979323846;
const int kMaxSide = 2048;     // bigger pictures are scaled down when loading
const int kMaxFrames = 20000;  // GIF frame limit
const size_t kMaxBytes = (size_t)1536 << 20;  // memory limit for one picture's frames
}  // namespace

// ------------------------------------------------------------------ compact frame storage
void OverlayImage::AddFrame(const std::vector<uint8_t>& bgra, int ax0, int ay0, int ax1, int ay1) {
    if (ax1 < 0) ax1 = w;
    if (ay1 < 0) ay1 = h;
    ax0 = std::max(0, ax0);
    ay0 = std::max(0, ay0);
    ax1 = std::min(w, ax1);
    ay1 = std::min(h, ay1);
    // visible rectangle
    int x0 = w, y0 = h, x1 = -1, y1 = -1;
    for (int y = ay0; y < ay1; y++) {
        const uint8_t* r = &bgra[(size_t)y * w * 4];
        int a = -1, b = -1;
        for (int x = ax0; x < ax1; x++)
            if (r[x * 4 + 3]) { a = x; break; }
        if (a < 0) continue;
        for (int x = ax1 - 1; x >= a; x--)
            if (r[x * 4 + 3]) { b = x; break; }
        x0 = std::min(x0, a);
        x1 = std::max(x1, b);
        y0 = std::min(y0, y);
        y1 = y;
    }
    Frame f;
    if (x1 >= 0) {
        f.x = x0;
        f.y = y0;
        f.w = x1 - x0 + 1;
        f.h = y1 - y0 + 1;
    }
    const bool first = frames.empty();
    if (first) palette.assign(1, 0);  // try the palette form; index 0 = transparent
    if (!palette.empty()) {
        // colour -> index (small open-addressing table rebuilt from the palette)
        static thread_local std::vector<uint32_t> keys;
        static thread_local std::vector<int> vals;
        const size_t kT = 1024;
        auto slot = [&](uint32_t c) { return (size_t)((c * 2654435761u) >> 22) & (kT - 1); };
        keys.assign(kT, 0);
        vals.assign(kT, -1);
        auto put = [&](uint32_t c, int i) {
            size_t k = slot(c);
            while (vals[k] >= 0 && keys[k] != c) k = (k + 1) & (kT - 1);
            keys[k] = c;
            vals[k] = i;
        };
        for (size_t i = 0; i < palette.size(); i++) put(palette[i], (int)i);
        f.px.resize((size_t)f.w * f.h);
        bool ok = true;
        for (int y = 0; y < f.h && ok; y++)
            for (int x = 0; x < f.w; x++) {
                const uint8_t* p = &bgra[((size_t)(f.y + y) * w + f.x + x) * 4];
                uint32_t c = p[3] ? (p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)) : 0;
                size_t k = slot(c);
                while (vals[k] >= 0 && keys[k] != c) k = (k + 1) & (kT - 1);
                int idx = vals[k];
                if (idx < 0) {
                    if (palette.size() >= 256) { ok = false; break; }
                    idx = (int)palette.size();
                    palette.push_back(c);
                    put(c, idx);
                }
                f.px[(size_t)y * f.w + x] = (uint8_t)idx;
            }
        if (ok) {
            frames.push_back(std::move(f));
            return;
        }
        // too many colours: switch every frame to BGRA
        for (auto& g : frames) {
            std::vector<uint8_t> px((size_t)g.w * g.h * 4);
            for (size_t i = 0; i < (size_t)g.w * g.h; i++) memcpy(&px[i * 4], &palette[g.px[i]], 4);
            g.px.swap(px);
        }
        palette.clear();
    }
    f.px.resize((size_t)f.w * f.h * 4);
    for (int y = 0; y < f.h; y++) memcpy(&f.px[(size_t)y * f.w * 4], &bgra[((size_t)(f.y + y) * w + f.x) * 4], (size_t)f.w * 4);
    frames.push_back(std::move(f));
}

void OverlayImage::Expand(int i, std::vector<uint8_t>& out) const {
    out.assign((size_t)w * h * 4, 0);
    if (i < 0 || i >= (int)frames.size()) return;
    const Frame& f = frames[i];
    for (int y = 0; y < f.h; y++)
        for (int x = 0; x < f.w; x++) {
            uint32_t c = Pixel(f, x, y);
            memcpy(&out[((size_t)(f.y + y) * w + f.x + x) * 4], &c, 4);
        }
}

size_t OverlayImage::Bytes() const {
    size_t n = palette.size() * 4;
    for (auto& f : frames) n += f.px.size() + sizeof(Frame);
    return n;
}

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
        // rectangle of the canvas that may hold visible pixels (GIF frames are usually small rectangles)
        int dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0, px0 = 0, py0 = 0, px1 = 0, py1 = 0;
        std::vector<uint8_t> frame;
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
                if (disposal == 3) {
                    prev = canvas;
                    px0 = dx0, py0 = dy0, px1 = dx1, py1 = dy1;
                }
                Over(canvas, (int)cw, (int)ch, px, (int)fw, (int)fh, left, top);
                int fx0 = std::max(0, left), fy0 = std::max(0, top);
                int fx1 = std::min((int)cw, left + (int)fw), fy1 = std::min((int)ch, top + (int)fh);
                if (fx0 < fx1 && fy0 < fy1) {
                    if (dx0 >= dx1 || dy0 >= dy1) dx0 = fx0, dy0 = fy0, dx1 = fx1, dy1 = fy1;
                    else dx0 = std::min(dx0, fx0), dy0 = std::min(dy0, fy0), dx1 = std::max(dx1, fx1), dy1 = std::max(dy1, fy1);
                }
            } else {
                canvas.swap(px);
                cw = fw;
                ch = fh;
                dx0 = dy0 = 0;
                dx1 = (int)cw;
                dy1 = (int)ch;
            }
            // store (scaled if needed)
            if (ow == cw && oh == ch) {
                out.AddFrame(canvas, dx0, dy0, dx1, dy1);
            } else {  // box filter down-scale
                frame.assign((size_t)ow * oh * 4, 0);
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
                out.AddFrame(frame);
            }
            out.delays_ms.push_back(delay);
            out.total_ms += delay;
            if ((i & 63) == 63 && out.Bytes() > kMaxBytes) break;  // keep what fits (a very long or huge animation)
            if (gif) {
                if (disposal == 2) {  // restore to background (transparent) in the frame's rectangle
                    for (int y = top; y < top + (int)fh && y < (int)ch; y++)
                        for (int x = left; x < left + (int)fw && x < (int)cw; x++)
                            if (x >= 0 && y >= 0) memset(&canvas[((size_t)y * cw + x) * 4], 0, 4);
                    // the whole visible area was this frame: the canvas is empty again
                    if (left <= dx0 && top <= dy0 && left + (int)fw >= dx1 && top + (int)fh >= dy1) dx0 = dy0 = dx1 = dy1 = 0;
                } else if (disposal == 3 && !prev.empty()) {
                    canvas = prev;
                    dx0 = px0, dy0 = py0, dx1 = px1, dy1 = py1;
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
// Renders frame fi of the layer into it.ya/a/ca/cu/cv (frame resolution, YUV + alpha), covering only the
// area where the frame has visible pixels. Bilinear sampling (after a box reduction for big down-scales),
// fixed point, split over a few threads for big layers.
void Overlays::Render(Item& it, int fi, int w, int h) {
    const OverlayImage& img = *it.img;
    const OverlayLayer& l = it.layer;
    it.bw = it.bh = 0;
    double dw, dh;
    Geometry(l, AspectOf(it), w, h, dw, dh);
    const double c = cos(l.rot * kPi / 180), s = sin(l.rot * kPi / 180);
    const double cx = l.cx * w, cy = l.cy * h;
    const double cl = std::max(0.0, std::min(1.0, l.crop_l)), ct = std::max(0.0, std::min(1.0, l.crop_t));
    const double ccw = std::max(0.001, std::min(1.0, l.crop_r) - cl), cch = std::max(0.001, std::min(1.0, l.crop_b) - ct);
    if (fi < 0 || fi >= (int)img.frames.size()) return;
    const OverlayImage::Frame& F = img.frames[fi];

    // visible source area: frame rectangle inside the crop window (picture pixels)
    const int kx0 = (int)floor(cl * img.w), ky0 = (int)floor(ct * img.h);
    const int kx1 = std::max(kx0 + 1, (int)ceil((cl + ccw) * img.w)), ky1 = std::max(ky0 + 1, (int)ceil((ct + cch) * img.h));
    const int rx0 = std::max(F.x, kx0), ry0 = std::max(F.y, ky0);
    const int rx1 = std::min({F.x + F.w, kx1, img.w}), ry1 = std::min({F.y + F.h, ky1, img.h});
    if (rx0 >= rx1 || ry0 >= ry1) return;

    // box reduction factor when the picture is shown much smaller than it is (avoids shimmering)
    int f = (int)std::floor(std::min(img.w * ccw / dw, img.h * cch / dh) / 1.5);
    if (f < 1) f = 1;
    const int gx0 = rx0 / f, gy0 = ry0 / f, gx1 = (rx1 + f - 1) / f, gy1 = (ry1 + f - 1) / f;
    const int gw = gx1 - gx0, gh = gy1 - gy0, sw = gw + 2, sh = gh + 2;  // with a transparent border
    it.src.assign((size_t)sw * sh, 0);
    {
        uint32_t* S = it.src.data();
        if (f == 1) {
            for (int y = ry0; y < ry1; y++)
                for (int x = rx0; x < rx1; x++) S[(size_t)(y - gy0 + 1) * sw + (x - gx0 + 1)] = img.Pixel(F, x - F.x, y - F.y);
        } else {
            const unsigned div = (unsigned)(f * f);
            for (int gy = 0; gy < gh; gy++)
                for (int gx = 0; gx < gw; gx++) {
                    unsigned acc[4] = {0, 0, 0, 0};
                    int ya = std::max(ry0, (gy0 + gy) * f), yb = std::min(ry1, (gy0 + gy + 1) * f);
                    int xa = std::max(rx0, (gx0 + gx) * f), xb = std::min(rx1, (gx0 + gx + 1) * f);
                    for (int y = ya; y < yb; y++)
                        for (int x = xa; x < xb; x++) {
                            uint32_t p = img.Pixel(F, x - F.x, y - F.y);
                            acc[0] += p & 255;
                            acc[1] += (p >> 8) & 255;
                            acc[2] += (p >> 16) & 255;
                            acc[3] += p >> 24;
                        }
                    S[(size_t)(gy + 1) * sw + gx + 1] =
                        (acc[0] / div) | ((acc[1] / div) << 8) | ((acc[2] / div) << 16) | ((acc[3] / div) << 24);
                }
        }
    }

    // picture pixels -> frame pixels; bounding box of the visible area (+ 1 reduced pixel around it)
    auto to_frame = [&](double px, double py, double& X, double& Y) {
        double u = ((px / img.w - cl) / ccw - 0.5) * dw, v = ((py / img.h - ct) / cch - 0.5) * dh;
        X = cx + u * c - v * s;
        Y = cy + u * s + v * c;
    };
    double mnx = 1e18, mny = 1e18, mxx = -1e18, mxy = -1e18;
    const double ex[2] = {(double)(gx0 - 1) * f, (double)(gx1 + 1) * f}, ey[2] = {(double)(gy0 - 1) * f, (double)(gy1 + 1) * f};
    for (int i = 0; i < 4; i++) {
        double X, Y;
        to_frame(ex[i & 1], ey[i >> 1], X, Y);
        mnx = std::min(mnx, X);
        mxx = std::max(mxx, X);
        mny = std::min(mny, Y);
        mxy = std::max(mxy, Y);
    }
    // never outside the layer itself (the crop window)
    const double hx = fabs(dw / 2 * c) + fabs(dh / 2 * s), hy = fabs(dw / 2 * s) + fabs(dh / 2 * c);
    mnx = std::max(mnx, cx - hx);
    mxx = std::min(mxx, cx + hx);
    mny = std::max(mny, cy - hy);
    mxy = std::min(mxy, cy + hy);
    int x0 = std::max(0, (int)floor(mnx - 1)) & ~1, y0 = std::max(0, (int)floor(mny - 1)) & ~1;
    int x1 = std::min(w, (int)ceil(mxx + 1)), y1 = std::min(h, (int)ceil(mxy + 1));
    if (x1 & 1) x1 = std::min(w & ~1, x1 + 1);
    if (y1 & 1) y1 = std::min(h & ~1, y1 + 1);
    it.bx = x0;
    it.by = y0;
    it.bw = std::max(0, x1 - x0) & ~1;
    it.bh = std::max(0, y1 - y0) & ~1;
    const size_t n = (size_t)it.bw * it.bh;
    it.ya.assign(n, 0);
    it.a.assign(n, 0);
    it.ca.assign(n / 4, 0);
    it.cu.assign(n / 4, 0);
    it.cv.assign(n / 4, 0);
    it.up.assign(n, 0.f);
    it.vp.assign(n, 0.f);
    it.al.assign(n, 0.f);
    if (!n) return;

    // frame pixel -> source buffer coordinate (affine): src = (picture px / f) - 0.5 - g0 + 1 (border)
    // picture px = (crop0 + (u / d + 0.5) * cropsize) * size, u = dx * c + dy * s, v = -dx * s + dy * c
    const double sxu = ccw * img.w / (dw * f), syv = cch * img.h / (dh * f);
    const double sx0 = (cl + 0.5 * ccw) * img.w / f - 0.5 - gx0 + 1, sy0 = (ct + 0.5 * cch) * img.h / f - 0.5 - gy0 + 1;
    const double ax = c * sxu, ay = s * sxu;   // d(src x)/d(dx), d(src x)/d(dy)
    const double bxx = -s * syv, byy = c * syv;  // d(src y)/d(dx), d(src y)/d(dy)
    const bool bt709 = std::min(w, h) >= 720;
    const float ky[3] = {bt709 ? 0.1826f : 0.2568f, bt709 ? 0.6142f : 0.5041f, bt709 ? 0.0620f : 0.0979f};
    const float ku[3] = {bt709 ? -0.1006f : -0.1482f, bt709 ? -0.3386f : -0.2910f, 0.4392f};
    const float kv[3] = {0.4392f, bt709 ? -0.3989f : -0.3678f, bt709 ? -0.0403f : -0.0714f};
    const int op = (int)lround(std::max(0.0, std::min(1.0, l.opacity)) * 256);
    const uint32_t* S = it.src.data();
    Item* ip = &it;

    auto rows = [=](int ya, int yb) {  // ya, yb even
        Item& t = *ip;
        for (int y = ya; y < yb; y++) {
            double dy = t.by + y + 0.5 - cy, dx0 = t.bx + 0.5 - cx;
            double fx0 = sx0 + ax * dx0 + ay * dy, fy0 = sy0 + bxx * dx0 + byy * dy;
            // 16.16 fixed point walk along the row
            int64_t X = (int64_t)llround(fx0 * 65536), Y = (int64_t)llround(fy0 * 65536);
            const int64_t DX = (int64_t)llround(ax * 65536), DY = (int64_t)llround(bxx * 65536);
            size_t row = (size_t)y * t.bw;
            for (int x = 0; x < t.bw; x++, X += DX, Y += DY) {
                if (X < 0 || Y < 0) continue;
                int ix = (int)(X >> 16), iy = (int)(Y >> 16);
                if (ix >= sw - 1 || iy >= sh - 1) continue;
                const uint32_t* p = S + (size_t)iy * sw + ix;
                uint32_t p00 = p[0], p10 = p[1], p01 = p[sw], p11 = p[sw + 1];
                if (((p00 | p10 | p01 | p11) >> 24) == 0) continue;
                int fx = (int)((X >> 8) & 255), fy = (int)((Y >> 8) & 255);
                int w00 = (256 - fx) * (256 - fy), w10 = fx * (256 - fy), w01 = (256 - fx) * fy, w11 = fx * fy;
                int ch[4];
                for (int k = 0; k < 4; k++) {
                    int sh8 = k * 8;
                    int v = (int)((p00 >> sh8) & 255) * w00 + (int)((p10 >> sh8) & 255) * w10 +
                            (int)((p01 >> sh8) & 255) * w01 + (int)((p11 >> sh8) & 255) * w11;
                    ch[k] = (int)(((int64_t)v * op + (1 << 23)) >> 24);  // /65536 /256
                }
                if (ch[3] <= 0) continue;
                float a = ch[3] / 255.f, B = (float)ch[0], G = (float)ch[1], R = (float)ch[2];
                size_t i = row + x;
                float yv = 16 * a + ky[0] * R + ky[1] * G + ky[2] * B + 0.5f;
                t.ya[i] = (uint8_t)(yv < 0 ? 0 : yv > 255 ? 255 : yv);
                t.a[i] = (uint8_t)std::min(255, ch[3]);
                t.al[i] = a;
                t.up[i] = 128 * a + ku[0] * R + ku[1] * G + ku[2] * B;
                t.vp[i] = 128 * a + kv[0] * R + kv[1] * G + kv[2] * B;
            }
        }
        const int cw = t.bw / 2;
        for (int y = ya / 2; y < yb / 2; y++)
            for (int x = 0; x < cw; x++) {
                size_t i0 = (size_t)(2 * y) * t.bw + 2 * x, i1 = i0 + t.bw;
                float a = (t.al[i0] + t.al[i0 + 1] + t.al[i1] + t.al[i1 + 1]) / 4;
                if (a <= 0) continue;
                float u = (t.up[i0] + t.up[i0 + 1] + t.up[i1] + t.up[i1 + 1]) / 4;
                float v = (t.vp[i0] + t.vp[i0 + 1] + t.vp[i1] + t.vp[i1 + 1]) / 4;
                size_t j = (size_t)y * cw + x;
                t.ca[j] = (uint8_t)std::min(255.f, a * 255 + 0.5f);
                t.cu[j] = (uint8_t)std::min(255.f, std::max(0.f, u + 0.5f));
                t.cv[j] = (uint8_t)std::min(255.f, std::max(0.f, v + 0.5f));
            }
    };
    int threads = (int)std::min<size_t>(4, std::max<size_t>(1, n / 150000));
    unsigned hc = std::thread::hardware_concurrency();
    if (hc) threads = std::min(threads, (int)hc);
    if (threads <= 1) {
        rows(0, it.bh);
        return;
    }
    std::vector<std::thread> pool;
    int step = ((it.bh / threads) + 1) & ~1;
    for (int k = 1; k < threads; k++) {
        int a = k * step, b = std::min(it.bh, (k + 1) * step);
        if (k == threads - 1) b = it.bh;
        if (a < b) pool.emplace_back(rows, a, b);
    }
    rows(0, std::min(it.bh, step));
    for (auto& t : pool) t.join();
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
