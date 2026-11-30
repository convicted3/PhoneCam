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

struct OverlayImage {       // decoded picture: premultiplied BGRA frames
    int w = 0, h = 0;
    std::vector<std::vector<uint8_t>> frames;
    std::vector<int> delays_ms;   // per frame (animated GIF); empty or 1 frame = still picture
    int total_ms = 0;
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
    };
    void Render(Item& it, int frame, int w, int h);
    static double AspectOf(const Item& it);
    static void Geometry(const OverlayLayer& l, double aspect, int w, int h, double& dw, double& dh);
    mutable std::mutex mu_;
    std::vector<std::unique_ptr<Item>> items_;
};

}  // namespace phonecam
