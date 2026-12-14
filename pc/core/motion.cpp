#include "motion.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "night_filter.h"  // WorkPool

namespace phonecam {

namespace {

inline int Clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
inline float Clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
inline double Clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

int PyramidFactor(int w) { return std::max(1, (int)std::lround(w / 480.0)); }

// bilinear sample of an 8-bit plane with given pixel step (1 = luma, 2 = one channel of interleaved chroma)
inline float Sample8(const uint8_t* p, int stride, int step, int w, int h, float x, float y) {
    x = Clampf(x, 0.f, (float)(w - 1));
    y = Clampf(y, 0.f, (float)(h - 1));
    int x0 = (int)x, y0 = (int)y;
    int x1 = x0 + 1 < w ? x0 + 1 : x0, y1 = y0 + 1 < h ? y0 + 1 : y0;
    float fx = x - x0, fy = y - y0;
    const uint8_t* r0 = p + (size_t)y0 * stride;
    const uint8_t* r1 = p + (size_t)y1 * stride;
    float a = r0[x0 * step] + (r0[x1 * step] - r0[x0 * step]) * fx;
    float b = r1[x0 * step] + (r1[x1 * step] - r1[x0 * step]) * fx;
    return a + (b - a) * fy;
}

inline uint8_t U8(float v) { return (uint8_t)(v <= 0.f ? 0 : v >= 255.f ? 255 : (int)(v + 0.5f)); }

// Sum of absolute differences between a window of A around (ax, ay) and of B around (bx, by), integer positions.
float SadInt(const Plane& A, int ax, int ay, const Plane& B, int bx, int by, int r) {
    float s = 0;
    for (int v = -r; v < r; v++) {
        int ya = Clampi(ay + v, 0, A.h - 1), yb = Clampi(by + v, 0, B.h - 1);
        const float* ra = &A.p[(size_t)ya * A.w];
        const float* rb = &B.p[(size_t)yb * B.w];
        if (ax - r >= 0 && ax + r <= A.w && bx - r >= 0 && bx + r <= B.w) {
            for (int u = -r; u < r; u++) s += std::fabs(ra[ax + u] - rb[bx + u]);
        } else {
            for (int u = -r; u < r; u++)
                s += std::fabs(ra[Clampi(ax + u, 0, A.w - 1)] - rb[Clampi(bx + u, 0, B.w - 1)]);
        }
    }
    return s;
}

// Same with fractional positions (bilinear).
float SadFrac(const Plane& A, float ax, float ay, const Plane& B, float bx, float by, int r) {
    float s = 0;
    for (int v = -r; v < r; v++)
        for (int u = -r; u < r; u++) s += std::fabs(A.Sample(ax + u, ay + v) - B.Sample(bx + u, by + v));
    return s;
}

// Offset of the minimum of a parabola through (-1, a), (0, b), (1, c), limited to +-0.5.
inline float Parabola(float a, float b, float c) {
    float d = a - 2 * b + c;
    if (d <= 1e-6f) return 0.f;
    return Clampf(0.5f * (a - c) / d, -0.5f, 0.5f);
}

template <class T>
T Median9(T* v) {
    std::nth_element(v, v + 4, v + 9);
    return v[4];
}

void MedianField(std::vector<float>& f, int gw, int gh) {
    std::vector<float> src = f;
    for (int j = 0; j < gh; j++)
        for (int i = 0; i < gw; i++) {
            float n[9];
            int k = 0;
            for (int dj = -1; dj <= 1; dj++)
                for (int di = -1; di <= 1; di++)
                    n[k++] = src[(size_t)Clampi(j + dj, 0, gh - 1) * gw + Clampi(i + di, 0, gw - 1)];
            f[(size_t)j * gw + i] = Median9(n);
        }
}

}  // namespace

float Plane::Sample(float x, float y) const {
    x = Clampf(x, 0.f, (float)(w - 1));
    y = Clampf(y, 0.f, (float)(h - 1));
    int x0 = (int)x, y0 = (int)y;
    int x1 = x0 + 1 < w ? x0 + 1 : x0, y1 = y0 + 1 < h ? y0 + 1 : y0;
    float fx = x - x0, fy = y - y0;
    const float* r0 = &p[(size_t)y0 * w];
    const float* r1 = &p[(size_t)y1 * w];
    float a = r0[x0] + (r0[x1] - r0[x0]) * fx;
    float b = r1[x0] + (r1[x1] - r1[x0]) * fx;
    return a + (b - a) * fy;
}

void Downscale(const uint8_t* y, int stride, int w, int h, int k, Plane& out, WorkPool* pool) {
    out.w = w / k;
    out.h = h / k;
    out.p.resize((size_t)out.w * out.h);
    const float inv = 1.f / (k * k);
    auto rows = [&](int b, int e) {
        for (int j = b; j < e; j++) {
            float* o = &out.p[(size_t)j * out.w];
            for (int i = 0; i < out.w; i++) {
                int s = 0;
                for (int v = 0; v < k; v++) {
                    const uint8_t* r = y + (size_t)(j * k + v) * stride + i * k;
                    for (int u = 0; u < k; u++) s += r[u];
                }
                o[i] = s * inv;
            }
        }
    };
    if (pool) pool->ParallelFor(out.h, rows); else rows(0, out.h);
}

void Halve(const Plane& in, Plane& out) {
    out.w = in.w / 2;
    out.h = in.h / 2;
    out.p.resize((size_t)out.w * out.h);
    for (int j = 0; j < out.h; j++)
        for (int i = 0; i < out.w; i++)
            out.p[(size_t)j * out.w + i] = 0.25f * (in.At(2 * i, 2 * j) + in.At(2 * i + 1, 2 * j) +
                                                     in.At(2 * i, 2 * j + 1) + in.At(2 * i + 1, 2 * j + 1));
}

// ======================= Stabilizer =======================

Stabilizer::Stabilizer() : pool_(new WorkPool) {}
Stabilizer::~Stabilizer() = default;

void Stabilizer::Reset() {
    have_prev_ = false;
    for (int i = 0; i < 4; i++) P_[i] = S_[i] = V_[i] = 0;
    corr_tx = corr_ty = corr_a = corr_s = 0;
}

void Stabilizer::Process(uint8_t* nv12, int w, int h, double dt) {
    if (w != w_ || h != h_) {
        w_ = w;
        h_ = h;
        k_ = PyramidFactor(w);
        Reset();
    }
    if (!(dt > 0.001 && dt < 0.5)) dt = 1.0 / 30;
    std::swap(l1_, pl1_);
    std::swap(l2_, pl2_);
    Downscale(nv12, w, w, h, k_, l1_, pool_.get());
    Halve(l1_, l2_);

    // ---- motion prev -> cur: block matching on a grid, then a similarity fit (shift, rotation, zoom)
    double m[4] = {0, 0, 0, 0};  // tx, ty (full-res px), angle, log-scale
    meas_inliers = 0;
    if (have_prev_) {
        struct Pt { float x, y, dx, dy; bool ok; };
        const int step = 16, r1 = 6, r2 = 4, R2 = 12;
        std::vector<Pt> pts;
        for (int y = step; y + step <= l1_.h; y += step)
            for (int x = step; x + step <= l1_.w; x += step) pts.push_back({(float)x, (float)y, 0, 0, false});
        pool_->ParallelFor((int)pts.size(), [&](int b, int e) {
            for (int n = b; n < e; n++) {
                Pt& q = pts[n];
                int x = (int)q.x, y = (int)q.y;
                // texture check: flat areas (walls, sky) cannot be matched reliably
                float mean = 0, var = 0;
                for (int v = -r1; v < r1; v++)
                    for (int u = -r1; u < r1; u++) mean += pl1_.At(x + u, y + v);
                mean /= 4 * r1 * r1;
                for (int v = -r1; v < r1; v++)
                    for (int u = -r1; u < r1; u++) { float d = pl1_.At(x + u, y + v) - mean; var += d * d; }
                var /= 4 * r1 * r1;
                if (var < 5) continue;
                // coarse: level 2, full search
                int bx = x / 2, by = y / 2, best_u = 0, best_v = 0;
                float best = 1e30f;
                for (int v = -R2; v <= R2; v++)
                    for (int u = -R2; u <= R2; u++) {
                        float s = SadInt(pl2_, bx, by, l2_, bx + u, by + v, r2) + 0.5f * (std::abs(u) + std::abs(v));
                        if (s < best) { best = s; best_u = u; best_v = v; }
                    }
                // fine: level 1, +-2 around the coarse result
                int cu = best_u * 2, cv = best_v * 2;
                best = 1e30f;
                float sad[5][5];
                int fu = cu, fv = cv;
                for (int v = -2; v <= 2; v++)
                    for (int u = -2; u <= 2; u++) {
                        float s = SadInt(pl1_, x, y, l1_, x + cu + u, y + cv + v, r1);
                        sad[v + 2][u + 2] = s;
                        if (s < best) { best = s; fu = cu + u; fv = cv + v; }
                    }
                int iu = fu - cu + 2, iv = fv - cv + 2;
                float sx = 0, sy = 0;
                if (iu > 0 && iu < 4) sx = Parabola(sad[iv][iu - 1], sad[iv][iu], sad[iv][iu + 1]);
                if (iv > 0 && iv < 4) sy = Parabola(sad[iv - 1][iu], sad[iv][iu], sad[iv + 1][iu]);
                if (best / (4 * r1 * r1) > 28) continue;  // nothing matched well (blur, noise)
                q.dx = fu + sx;
                q.dy = fv + sy;
                q.ok = true;
            }
        });
        // Camera motion = shift + rotation (no zoom: the phone does not zoom by itself, and a person walking
        // towards the camera must not make the picture zoom). RANSAC picks the motion most of the picture agrees
        // with; points near the edges (usually background) count more than the middle (usually the person).
        const double cx = (w - 1) / 2.0, cy = (h - 1) / 2.0, K = k_;
        struct M { double x, y, X, Y, wt; };
        std::vector<M> v;
        for (auto& q : pts) {
            if (!q.ok) continue;
            double x = (q.x + 0.5) * K - 0.5 - cx, y = (q.y + 0.5) * K - 0.5 - cy;
            double e = std::max(std::fabs(x) / (w / 2.0), std::fabs(y) / (h / 2.0));
            v.push_back({x, y, x + q.dx * K, y + q.dy * K, 0.35 + 1.65 * e * e});
        }
        const double thr = std::max(1.5, 0.75 * K);  // inlier distance, full-resolution pixels
        auto fit_rigid = [&](const std::vector<int>& idx, double& ang, double& tx, double& ty) {
            double sw = 0, mx = 0, my = 0, mX = 0, mY = 0;
            for (int i : idx) { sw += v[i].wt; mx += v[i].wt * v[i].x; my += v[i].wt * v[i].y; mX += v[i].wt * v[i].X; mY += v[i].wt * v[i].Y; }
            mx /= sw; my /= sw; mX /= sw; mY /= sw;
            double sc = 0, ss = 0;
            for (int i : idx) {
                double ax = v[i].x - mx, ay = v[i].y - my, bx = v[i].X - mX, by = v[i].Y - mY;
                sc += v[i].wt * (ax * bx + ay * by);
                ss += v[i].wt * (ax * by - ay * bx);
            }
            ang = std::atan2(ss, sc);
            double c = std::cos(ang), s = std::sin(ang);
            tx = mX - (c * mx - s * my);
            ty = mY - (s * mx + c * my);
        };
        auto support = [&](double ang, double tx, double ty, std::vector<int>* in) {
            double c = std::cos(ang), s = std::sin(ang), score = 0;
            for (int i = 0; i < (int)v.size(); i++) {
                double ex = c * v[i].x - s * v[i].y + tx - v[i].X, ey = s * v[i].x + c * v[i].y + ty - v[i].Y;
                if (ex * ex + ey * ey <= thr * thr) { score += v[i].wt; if (in) in->push_back(i); }
            }
            return score;
        };
        double total = 0;
        for (auto& q : v) total += q.wt;
        if (v.size() >= 10) {
            uint32_t rng = 12345u + (uint32_t)v.size() * 7919u;
            auto rnd = [&](int n) { rng = rng * 1664525u + 1013904223u; return (int)((rng >> 8) % (uint32_t)n); };
            double best = -1, ba = 0, btx = 0, bty = 0;
            // the "no rotation" hypothesis of every point, plus random pairs for rotation
            for (int it = 0; it < 160; it++) {
                double ang, tx, ty;
                if (it < 40) {
                    int i = rnd((int)v.size());
                    ang = 0; tx = v[i].X - v[i].x; ty = v[i].Y - v[i].y;
                } else {
                    int i = rnd((int)v.size()), j = rnd((int)v.size());
                    if (i == j) continue;
                    double ax = v[j].x - v[i].x, ay = v[j].y - v[i].y, bx = v[j].X - v[i].X, by = v[j].Y - v[i].Y;
                    double la = std::hypot(ax, ay), lb = std::hypot(bx, by);
                    if (la < 0.2 * w || std::fabs(lb / la - 1) > 0.03) continue;
                    ang = std::atan2(ax * by - ay * bx, ax * bx + ay * by);
                    double c = std::cos(ang), s = std::sin(ang);
                    tx = v[i].X - (c * v[i].x - s * v[i].y);
                    ty = v[i].Y - (s * v[i].x + c * v[i].y);
                }
                double sc = support(ang, tx, ty, nullptr);
                if (sc > best) { best = sc; ba = ang; btx = tx; bty = ty; }
            }
            std::vector<int> in;
            support(ba, btx, bty, &in);
            // only trust it when a clear part of the picture agrees
            if (in.size() >= 6 && best >= 0.2 * total) {
                double ang, tx, ty;
                fit_rigid(in, ang, tx, ty);
                in.clear();
                support(ang, tx, ty, &in);
                if (in.size() >= 8) fit_rigid(in, ang, tx, ty);
                if (std::fabs(ang) < 0.1) {
                    m[0] = tx;
                    m[1] = ty;
                    m[2] = ang;
                    meas_inliers = (int)in.size();
                }
            }
        }
    }
    meas_tx = m[0];
    meas_ty = m[1];
    meas_a = m[2];
    meas_s = m[3];
    have_prev_ = true;

    // ---- camera path and its smoothed version (alpha-beta filter: follows steady pans without lag)
    for (int i = 0; i < 4; i++) P_[i] += m[i];
    const double f = std::min(3.0, dt * 30);
    const double alpha = 1 - std::pow(1 - 0.06, f), beta = 0.0025 * f * f;
    for (int i = 0; i < 4; i++) {
        S_[i] += V_[i] * f;
        double r = P_[i] - S_[i];
        S_[i] += alpha * r;
        V_[i] += beta * r;
    }
    // correction = how far the real camera is from the smooth path, limited by the zoom margin
    double d[4], d0[4];
    for (int i = 0; i < 4; i++) d0[i] = d[i] = P_[i] - S_[i];
    d[2] = Clampd(d[2], -0.06, 0.06);
    d[3] = Clampd(d[3], -0.04, 0.04);
    const double hw = (w - 1) / 2.0, hh = (h - 1) / 2.0;
    double lo_x, hi_x, lo_y, hi_y;
    for (int tries = 0;; tries++) {
        double sc = std::exp(d[3]) / zoom, c = std::cos(d[2]) * sc, s = std::sin(d[2]) * sc;
        lo_x = -1e9, hi_x = 1e9, lo_y = -1e9, hi_y = 1e9;
        for (int cn = 0; cn < 4; cn++) {
            double ox = (cn & 1) ? hw : -hw, oy = (cn & 2) ? hh : -hh;
            double qx = c * ox - s * oy, qy = s * ox + c * oy;
            lo_x = std::max(lo_x, -hw - qx);
            hi_x = std::min(hi_x, hw - qx);
            lo_y = std::max(lo_y, -hh - qy);
            hi_y = std::min(hi_y, hh - qy);
        }
        if ((lo_x <= hi_x && lo_y <= hi_y) || tries > 8) break;
        d[2] *= 0.6;  // rotation too big for the margin
        d[3] *= 0.6;
    }
    if (lo_x > hi_x) lo_x = hi_x = 0;
    if (lo_y > hi_y) lo_y = hi_y = 0;
    d[0] = Clampd(d[0], lo_x, hi_x);
    d[1] = Clampd(d[1], lo_y, hi_y);
    for (int i = 0; i < 4; i++) {
        if (d[i] != d0[i]) V_[i] *= 0.9;  // hit the limit: the smooth path is dragged along
        S_[i] = P_[i] - d[i];
    }
    // keep the numbers small (the path itself grows forever during a pan)
    for (int i = 0; i < 4; i++) { P_[i] -= S_[i]; S_[i] = 0; }
    corr_tx = d[0];
    corr_ty = d[1];
    corr_a = d[2];
    corr_s = d[3];

    // ---- warp: output pixel o (centred) shows source s * R(a) * (o / zoom) + t
    const double sc = std::exp(d[3]) / zoom;
    const float M00 = (float)(std::cos(d[2]) * sc), M01 = (float)(-std::sin(d[2]) * sc);
    const float M10 = (float)(std::sin(d[2]) * sc), M11 = (float)(std::cos(d[2]) * sc);
    out_.resize((size_t)w * h * 3 / 2);
    const uint8_t* Y = nv12;
    const uint8_t* UV = nv12 + (size_t)w * h;
    uint8_t* oY = out_.data();
    uint8_t* oUV = oY + (size_t)w * h;
    const float tx = (float)d[0], ty = (float)d[1];
    pool_->ParallelFor(h, [&](int b, int e) {
        for (int y = b; y < e; y++) {
            float oy = y - (float)hh;
            float qx = M01 * oy + tx + (float)hw - M00 * (float)hw, qy = M11 * oy + ty + (float)hh - M10 * (float)hw;
            uint8_t* o = oY + (size_t)y * w;
            for (int x = 0; x < w; x++) o[x] = U8(Sample8(Y, w, 1, w, h, qx + M00 * x, qy + M10 * x));
        }
    });
    const int cw = w / 2, ch = h / 2;
    const float chw = (cw - 1) / 2.f, chh = (ch - 1) / 2.f;
    pool_->ParallelFor(ch, [&](int b, int e) {
        for (int y = b; y < e; y++) {
            float oy = y - chh;
            float qx = M01 * oy + tx / 2 + chw - M00 * chw, qy = M11 * oy + ty / 2 + chh - M10 * chw;
            uint8_t* o = oUV + (size_t)y * w;
            for (int x = 0; x < cw; x++) {
                float sx = qx + M00 * x, sy = qy + M10 * x;
                o[2 * x] = U8(Sample8(UV, w, 2, cw, ch, sx, sy));
                o[2 * x + 1] = U8(Sample8(UV + 1, w, 2, cw, ch, sx, sy));
            }
        }
    });
    memcpy(nv12, out_.data(), out_.size());
}

// ======================= FrameInterpolator =======================

FrameInterpolator::FrameInterpolator() : pool_(new WorkPool) {}
FrameInterpolator::~FrameInterpolator() = default;

void FrameInterpolator::Push(const uint8_t* nv12, int w, int h, double t, const double*, int) {
    if (w != w_ || h != h_) {
        w_ = w;
        h_ = h;
        k_ = PyramidFactor(w);
        count_ = 0;
    }
    const size_t sz = (size_t)w * h * 3 / 2;
    std::swap(a_, b_);
    std::swap(a1_, b1_);
    std::swap(a2_, b2_);
    b_.assign(nv12, nv12 + sz);
    Downscale(b_.data(), w, w, h, k_, b1_, pool_.get());
    Halve(b1_, b2_);
    t0_ = t1_;
    t1_ = t;
    count_ = std::min(count_ + 1, 2);
    if (count_ >= 2) Estimate();
}

void FrameInterpolator::Estimate() {
    // Symmetric search: for each cell of the in-between picture find h so that A(p - h) matches B(p + h).
    // The motion A -> B is then 2h. Coarse on level 2, refined with sub-pixel steps on level 1.
    const int C2 = 8;  // level-2 cell size
    const int g2w = (a2_.w + C2 - 1) / C2, g2h = (a2_.h + C2 - 1) / C2;
    std::vector<float> hx2((size_t)g2w * g2h), hy2((size_t)g2w * g2h);
    const int R = 7, r2 = 5, NC = (2 * R + 1) * (2 * R + 1);
    std::vector<float> sad((size_t)g2w * g2h * NC);
    std::vector<uint8_t> textured((size_t)g2w * g2h);
    pool_->ParallelFor(g2w * g2h, [&](int b, int e) {
        for (int n = b; n < e; n++) {
            int i = n % g2w, j = n / g2w;
            int cx = std::min(i * C2 + C2 / 2, a2_.w - 1), cy = std::min(j * C2 + C2 / 2, a2_.h - 1);
            float* t = &sad[(size_t)n * NC];
            float lo = 1e30f, hi = 0;
            for (int v = -R; v <= R; v++)
                for (int u = -R; u <= R; u++) {
                    float s = SadInt(a2_, cx - u, cy - v, b2_, cx + u, cy + v, r2);
                    t[(v + R) * (2 * R + 1) + u + R] = s;
                    lo = std::min(lo, s);
                    hi = std::max(hi, s);
                }
            textured[n] = hi - lo > 3.f * 4 * r2 * r2;  // the match is clearly better somewhere
        }
    });
    // pick per cell with a penalty for moving away from a reference vector (flat areas follow it)
    auto pick = [&](float gu, float gv, float pen) {
        for (int n = 0; n < g2w * g2h; n++) {
            const float* t = &sad[(size_t)n * NC];
            float best = 1e30f;
            int bu = 0, bv = 0;
            for (int v = -R; v <= R; v++)
                for (int u = -R; u <= R; u++) {
                    float s = t[(v + R) * (2 * R + 1) + u + R] + pen * (std::fabs(u - gu) + std::fabs(v - gv));
                    if (s < best) { best = s; bu = u; bv = v; }
                }
            hx2[n] = (float)bu;
            hy2[n] = (float)bv;
        }
    };
    pick(0, 0, 6.f);
    // the dominant motion (usually the camera): flat areas such as sky or walls move with it, not stand still
    std::vector<float> mu, mv;
    for (int n = 0; n < g2w * g2h; n++) if (textured[n]) { mu.push_back(hx2[n]); mv.push_back(hy2[n]); }
    gu_ = gv_ = 0;
    if (mu.size() >= 8) {
        std::nth_element(mu.begin(), mu.begin() + mu.size() / 2, mu.end());
        std::nth_element(mv.begin(), mv.begin() + mv.size() / 2, mv.end());
        gu_ = mu[mu.size() / 2];
        gv_ = mv[mv.size() / 2];
        if (gu_ || gv_) pick(gu_, gv_, 6.f);
    }
    MedianField(hx2, g2w, g2h);
    MedianField(hy2, g2w, g2h);

    // level 1: refine each 8x8 cell (integer steps of h, then half steps, then a parabola)
    const int C1 = 8;
    const int g1w = (a1_.w + C1 - 1) / C1, g1h = (a1_.h + C1 - 1) / C1;
    std::vector<float> hx((size_t)g1w * g1h), hy((size_t)g1w * g1h);
    const int r1 = 5;
    pool_->ParallelFor(g1w * g1h, [&](int b, int e) {
        for (int n = b; n < e; n++) {
            int i = n % g1w, j = n / g1w;
            int cx = std::min(i * C1 + C1 / 2, a1_.w - 1), cy = std::min(j * C1 + C1 / 2, a1_.h - 1);
            float gx = (float)cx / 2 / C2 - 0.5f, gy = (float)cy / 2 / C2 - 0.5f;
            int i0 = Clampi((int)std::floor(gx), 0, g2w - 1), j0 = Clampi((int)std::floor(gy), 0, g2h - 1);
            int gu2 = (int)(2 * gu_), gv2 = (int)(2 * gv_);
            int bu0 = gu2, bv0 = gv2;
            float best = SadInt(a1_, cx - gu2, cy - gv2, b1_, cx + gu2, cy + gv2, r1);
            int bu = bu0, bv = bv0;
            for (int dj = 0; dj <= 1; dj++)
                for (int di = 0; di <= 1; di++) {
                    int q = Clampi(j0 + dj, 0, g2h - 1) * g2w + Clampi(i0 + di, 0, g2w - 1);
                    int u = (int)hx2[q] * 2, v = (int)hy2[q] * 2;
                    float s = SadInt(a1_, cx - u, cy - v, b1_, cx + u, cy + v, r1) + 3.f * (std::fabs(u - 2 * gu_) + std::fabs(v - 2 * gv_));
                    if (s < best) { best = s; bu = u; bv = v; }
                }
            for (int round = 0; round < 3; round++) {
                int cu = bu, cv = bv;
                for (int v = -1; v <= 1; v++)
                    for (int u = -1; u <= 1; u++) {
                        if (!u && !v) continue;
                        int tu = cu + u, tv = cv + v;
                        float s = SadInt(a1_, cx - tu, cy - tv, b1_, cx + tu, cy + tv, r1) + 3.f * (std::fabs(tu - 2 * gu_) + std::fabs(tv - 2 * gv_));
                        if (s < best) { best = s; bu = tu; bv = tv; }
                    }
                if (bu == cu && bv == cv) break;
            }
            // half steps of h (= 1 pixel of motion) and a parabola for the rest
            float fu = (float)bu, fv = (float)bv, fb = SadFrac(a1_, cx - fu, cy - fv, b1_, cx + fu, cy + fv, r1);
            float sm = SadFrac(a1_, cx - fu + 0.5f, cy - fv, b1_, cx + fu - 0.5f, cy + fv, r1);
            float sp = SadFrac(a1_, cx - fu - 0.5f, cy - fv, b1_, cx + fu + 0.5f, cy + fv, r1);
            float ox = Parabola(sm, fb, sp) * 0.5f;
            sm = SadFrac(a1_, cx - fu, cy - fv + 0.5f, b1_, cx + fu, cy + fv - 0.5f, r1);
            sp = SadFrac(a1_, cx - fu, cy - fv - 0.5f, b1_, cx + fu, cy + fv + 0.5f, r1);
            float oy = Parabola(sm, fb, sp) * 0.5f;
            hx[n] = fu + ox;
            hy[n] = fv + oy;
        }
    });
    MedianField(hx, g1w, g1h);
    MedianField(hy, g1w, g1h);

    // final field on 4x4 blocks of level 1: each block takes the best of the vectors of the nearby cells,
    // so the edges of moving things follow the picture instead of being smeared across a whole cell
    cell_ = 4;
    gw_ = (a1_.w + cell_ - 1) / cell_;
    gh_ = (a1_.h + cell_ - 1) / cell_;
    vx_.assign((size_t)gw_ * gh_, 0.f);
    vy_.assign((size_t)gw_ * gh_, 0.f);
    bad_.assign((size_t)gw_ * gh_, 0.f);
    const int r0 = 3;
    pool_->ParallelFor(gw_ * gh_, [&](int b, int e) {
        for (int n = b; n < e; n++) {
            int i = n % gw_, j = n / gw_;
            float cx = std::min(i * cell_ + cell_ / 2, a1_.w - 1) - 0.5f, cy = std::min(j * cell_ + cell_ / 2, a1_.h - 1) - 0.5f;
            int ci = Clampi((int)(cx / C1), 0, g1w - 1), cj = Clampi((int)(cy / C1), 0, g1h - 1);
            float best = 1e30f, bu = 0, bv = 0;
            for (int dj = -1; dj <= 1; dj++)
                for (int di = -1; di <= 1; di++) {
                    int q = Clampi(cj + dj, 0, g1h - 1) * g1w + Clampi(ci + di, 0, g1w - 1);
                    float u = hx[q], v = hy[q];
                    float s = SadFrac(a1_, cx - u, cy - v, b1_, cx + u, cy + v, r0) * (di || dj ? 1.05f : 1.f);
                    if (s < best) { best = s; bu = u; bv = v; }
                }
            vx_[n] = bu * 2 * k_;  // A -> B, full-resolution pixels
            vy_[n] = bv * 2 * k_;
            float per_px = best / (4 * r0 * r0);
            bad_[n] = Clampf((per_px - 7.f) / 10.f, 0.f, 1.f);
        }
    });
    MedianField(bad_, gw_, gh_);
}

bool FrameInterpolator::Render(double t, uint8_t* out) {
    double a = t1_ > t0_ ? (t - t0_) / (t1_ - t0_) : 1.0;
    return RenderAlpha(a, out);
}

bool FrameInterpolator::RenderAlpha(double alpha, uint8_t* out) {
    const int w = w_, h = h_;
    const size_t sz = (size_t)w * h * 3 / 2;
    if (count_ < 2 || alpha >= 0.995) { memcpy(out, b_.data(), sz); return false; }
    if (alpha <= 0.005) { memcpy(out, a_.data(), sz); return false; }
    const float al = (float)alpha;
    const float K = (float)k_, C = (float)cell_;
    const uint8_t* AY = a_.data();
    const uint8_t* BY = b_.data();
    const uint8_t* AUV = AY + (size_t)w * h;
    const uint8_t* BUV = BY + (size_t)w * h;
    uint8_t* OY = out;
    uint8_t* OUV = out + (size_t)w * h;
    // vector (and "bad" weight) at a full-resolution position, bilinear between cell centres
    auto field = [&](float x, float y, float& vx, float& vy, float& bad) {
        float gx = (x + 0.5f) / K / C - 0.5f, gy = (y + 0.5f) / K / C - 0.5f;
        gx = Clampf(gx, 0.f, (float)(gw_ - 1));
        gy = Clampf(gy, 0.f, (float)(gh_ - 1));
        int i0 = (int)gx, j0 = (int)gy;
        int i1 = std::min(i0 + 1, gw_ - 1), j1 = std::min(j0 + 1, gh_ - 1);
        float fx = gx - i0, fy = gy - j0;
        auto lerp2 = [&](const std::vector<float>& f) {
            float p = f[(size_t)j0 * gw_ + i0] + (f[(size_t)j0 * gw_ + i1] - f[(size_t)j0 * gw_ + i0]) * fx;
            float q = f[(size_t)j1 * gw_ + i0] + (f[(size_t)j1 * gw_ + i1] - f[(size_t)j1 * gw_ + i0]) * fx;
            return p + (q - p) * fy;
        };
        vx = lerp2(vx_);
        vy = lerp2(vy_);
        bad = lerp2(bad_);
    };
    // where the motion could not be found (things appearing / disappearing), take the nearer frame instead of mixing
    auto weight_b = [&](float bad) { return al + (((al > 0.5f) ? 1.f : 0.f) - al) * bad; };
    const int T = 4;  // tile: one vector per 4x4 pixels
    const int tiles_y = (h + T - 1) / T;
    pool_->ParallelFor(tiles_y, [&](int b, int e) {
        for (int ty = b; ty < e; ty++) {
            for (int tx = 0; tx < w; tx += T) {
                float vx, vy, bad;
                field(tx + T / 2.f, ty * T + T / 2.f, vx, vy, bad);
                const float wb = weight_b(bad), wa = 1 - wb;
                const float ax = -al * vx, ay = -al * vy, bx = (1 - al) * vx, by = (1 - al) * vy;
                const int x1 = std::min(w, tx + T), y0 = ty * T, y1 = std::min(h, ty * T + T);
                // the offset is the same for the whole tile, so are the bilinear weights: integer fast path
                const int iax = (int)std::floor(ax), iay = (int)std::floor(ay);
                const int ibx = (int)std::floor(bx), iby = (int)std::floor(by);
                if (tx + iax >= 0 && x1 + iax < w && y0 + iay >= 0 && y1 + iay < h &&
                    tx + ibx >= 0 && x1 + ibx < w && y0 + iby >= 0 && y1 + iby < h) {
                    const int fax = (int)((ax - iax) * 256), fay = (int)((ay - iay) * 256);
                    const int fbx = (int)((bx - ibx) * 256), fby = (int)((by - iby) * 256);
                    const int WB = (int)(wb * 256 + 0.5f), WA = 256 - WB;
                    const int a00 = (256 - fax) * (256 - fay), a01 = fax * (256 - fay), a10 = (256 - fax) * fay, a11 = fax * fay;
                    const int b00 = (256 - fbx) * (256 - fby), b01 = fbx * (256 - fby), b10 = (256 - fbx) * fby, b11 = fbx * fby;
                    for (int y = y0; y < y1; y++) {
                        uint8_t* o = OY + (size_t)y * w;
                        const uint8_t* ra = AY + (size_t)(y + iay) * w + iax;
                        const uint8_t* rb = BY + (size_t)(y + iby) * w + ibx;
                        for (int x = tx; x < x1; x++) {
                            int pa = (ra[x] * a00 + ra[x + 1] * a01 + ra[x + w] * a10 + ra[x + w + 1] * a11 + 32768) >> 16;
                            int pb = (rb[x] * b00 + rb[x + 1] * b01 + rb[x + w] * b10 + rb[x + w + 1] * b11 + 32768) >> 16;
                            o[x] = (uint8_t)((pa * WA + pb * WB + 128) >> 8);
                        }
                    }
                } else {
                    for (int y = y0; y < y1; y++) {
                        uint8_t* o = OY + (size_t)y * w;
                        for (int x = tx; x < x1; x++) {
                            float pa = Sample8(AY, w, 1, w, h, x + ax, y + ay);
                            float pb = Sample8(BY, w, 1, w, h, x + bx, y + by);
                            o[x] = U8(pa * wa + pb * wb);
                        }
                    }
                }
                // chroma of this tile (2x2 chroma pixels), interleaved U V
                const int cw = w / 2, ch = h / 2;
                const int cx0 = tx / 2, cx1 = std::min(cw, x1 / 2), cy0 = y0 / 2, cy1 = std::min(ch, (y1 + 1) / 2);
                const float cax = ax / 2, cay = ay / 2, cbx = bx / 2, cby = by / 2;
                const int jax = (int)std::floor(cax), jay = (int)std::floor(cay);
                const int jbx = (int)std::floor(cbx), jby = (int)std::floor(cby);
                if (cx0 + jax >= 0 && cx1 + jax < cw && cy0 + jay >= 0 && cy1 + jay < ch &&
                    cx0 + jbx >= 0 && cx1 + jbx < cw && cy0 + jby >= 0 && cy1 + jby < ch) {
                    const int fax = (int)((cax - jax) * 256), fay = (int)((cay - jay) * 256);
                    const int fbx = (int)((cbx - jbx) * 256), fby = (int)((cby - jby) * 256);
                    const int WB = (int)(wb * 256 + 0.5f), WA = 256 - WB;
                    const int a00 = (256 - fax) * (256 - fay), a01 = fax * (256 - fay), a10 = (256 - fax) * fay, a11 = fax * fay;
                    const int b00 = (256 - fbx) * (256 - fby), b01 = fbx * (256 - fby), b10 = (256 - fbx) * fby, b11 = fbx * fby;
                    for (int cy = cy0; cy < cy1; cy++) {
                        uint8_t* o = OUV + (size_t)cy * w;
                        const uint8_t* ra = AUV + (size_t)(cy + jay) * w + 2 * jax;
                        const uint8_t* rb = BUV + (size_t)(cy + jby) * w + 2 * jbx;
                        for (int i = 2 * cx0; i < 2 * cx1; i++) {
                            int pa = (ra[i] * a00 + ra[i + 2] * a01 + ra[i + w] * a10 + ra[i + w + 2] * a11 + 32768) >> 16;
                            int pb = (rb[i] * b00 + rb[i + 2] * b01 + rb[i + w] * b10 + rb[i + w + 2] * b11 + 32768) >> 16;
                            o[i] = (uint8_t)((pa * WA + pb * WB + 128) >> 8);
                        }
                    }
                } else {
                    for (int cy = cy0; cy < cy1; cy++) {
                        uint8_t* o = OUV + (size_t)cy * w;
                        for (int cx = cx0; cx < cx1; cx++)
                            for (int c = 0; c < 2; c++) {
                                float pa = Sample8(AUV + c, w, 2, cw, ch, cx + cax, cy + cay);
                                float pb = Sample8(BUV + c, w, 2, cw, ch, cx + cbx, cy + cby);
                                o[2 * cx + c] = U8(pa * wa + pb * wb);
                            }
                    }
                }
            }
        }
    });
    return true;
}

}  // namespace phonecam
