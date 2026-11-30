// Picture overlays (PNG/JPG/GIF/WebP...) drawn into the NV12 video: position, size, rotation, opacity, layer order.
// Coordinates are relative to the frame, so they survive resolution and orientation changes:
//   cx, cy - centre as a fraction of the frame width / height
//   size   - picture width as a fraction of min(frame width, frame height)
#pragma once
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace phonecam {

struct OverlayLayer {
    std::wstring file;      // full path of the picture
    double cx = 0.5, cy = 0.5;
    double size = 0.3;
    double rot = 0;         // degrees, clockwise
    double opacity = 1.0;   // 0..1
    bool visible = true;
    // crop: the part of the picture that is shown, as fractions of the picture (0..1)
    double crop_l = 0, crop_t = 0, crop_r = 1, crop_b = 1;
};

struct OverlayImage {       // decoded picture (premultiplied BGRA), stored compactly
    int w = 0, h = 0;
    // Each frame keeps only the rectangle with visible pixels (the rest is transparent).
    // With a palette (<= 256 colours over the whole animation, typical for GIFs) a pixel is 1 byte, otherwise 4 (BGRA).
    struct Frame {
        int x = 0, y = 0, w = 0, h = 0;
        std::vector<uint8_t> px;
    };
    std::vector<Frame> frames;
    std::vector<uint32_t> palette;  // premultiplied BGRA (B in the low byte); empty = frames hold BGRA
    std::vector<int> delays_ms;     // per frame (animated GIF); empty or 1 frame = still picture
    int total_ms = 0;

    uint32_t Pixel(const Frame& f, int x, int y) const {  // x, y inside the frame rectangle
        size_t i = (size_t)y * f.w + x;
        if (!palette.empty()) return palette[f.px[i]];
        const uint8_t* p = &f.px[i * 4];
        return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    // The whole frame i as w * h premultiplied BGRA.
    void Expand(int i, std::vector<uint8_t>& out) const;
    // Adds a full w * h premultiplied BGRA frame (crops it and packs it). Visible pixels are only looked for
    // inside [x0, x1) x [y0, y1) when it is given (the rest must be transparent).
    void AddFrame(const std::vector<uint8_t>& bgra, int x0 = 0, int y0 = 0, int x1 = -1, int y1 = -1);
    size_t Bytes() const;
};

// Decodes a picture file (Windows Imaging Component; animated GIFs with all frames).
bool LoadOverlayImage(const std::wstring& file, OverlayImage& out, std::wstring& err);

class Overlays {
public:
    // Adds a layer (the picture must already be decoded). Returns its index (topmost = last).
    int Add(const OverlayLayer& layer, std::shared_ptr<OverlayImage> img);
    void Remove(int i);
    void Clear();
    int Count() const;
    OverlayLayer Get(int i) const;
    void Set(int i, const OverlayLayer& l);
    void MoveTo(int i, int new_index);  // layer order
    double Aspect(int i) const;         // shown (cropped) picture height / width
    std::shared_ptr<OverlayImage> Image(int i) const;
    bool AnyVisible() const;

    // Topmost visible layer under the point (fx, fy in frame fractions) for a frame of w x h; -1 if none.
    int HitTest(double fx, double fy, int w, int h) const;
    // The 4 corners (frame pixels) of layer i for a w x h frame: top-left, top-right, bottom-right, bottom-left.
    void Corners(int i, int w, int h, double out_xy[8]) const;

    // Draws all visible layers into an NV12 frame. now_ms drives GIF animation.
    void Compose(uint8_t* y, int y_stride, uint8_t* uv, int uv_stride, int w, int h, int64_t now_ms);

private:
    struct Item {
        OverlayLayer layer;
        std::shared_ptr<OverlayImage> img;
        // cached render (YUV + alpha at frame resolution, inside an even-aligned bounding box)
        int key_frame = -1, key_w = 0, key_h = 0;
        OverlayLayer key_layer;
        int bx = 0, by = 0, bw = 0, bh = 0;
        std::vector<uint8_t> ya, a;        // premultiplied luma, alpha (per pixel)
        std::vector<uint8_t> ca, cu, cv;   // per chroma sample: alpha, premultiplied U, V
        std::vector<uint32_t> src;         // scratch: the source area (bordered, maybe reduced)
        std::vector<float> up, vp, al;     // scratch: per pixel U, V, alpha before chroma subsampling
    };
    void Render(Item& it, int frame, int w, int h);
    static double AspectOf(const Item& it);
    static void Geometry(const OverlayLayer& l, double aspect, int w, int h, double& dw, double& dh);
    mutable std::mutex mu_;
    std::vector<std::unique_ptr<Item>> items_;
};

}  // namespace phonecam
