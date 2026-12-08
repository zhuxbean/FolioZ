#include "ocrpipe.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <queue>
#include <utility>

namespace {

double PxR(uint32_t c) { return static_cast<double>((c >> 16) & 0xFF); }
double PxG(uint32_t c) { return static_cast<double>((c >> 8) & 0xFF); }
double PxB(uint32_t c) { return static_cast<double>(c & 0xFF); }

uint32_t PackPx(double r, double g, double b, double a) {
    auto q = [](double v) {
        int i = static_cast<int>(std::lround(v));
        return static_cast<uint32_t>(std::clamp(i, 0, 255));
    };
    return (q(a) << 24) | (q(r) << 16) | (q(g) << 8) | q(b);
}

// 双线性采样（坐标先钳到图内 = BORDER_REPLICATE 口径）。
uint32_t SampleBilinear(const PixImage& img, double sx, double sy) {
    sx = std::clamp(sx, 0.0, static_cast<double>(img.w - 1));
    sy = std::clamp(sy, 0.0, static_cast<double>(img.h - 1));
    int x0 = static_cast<int>(std::floor(sx));
    int y0 = static_cast<int>(std::floor(sy));
    int x1 = std::min(x0 + 1, img.w - 1);
    int y1 = std::min(y0 + 1, img.h - 1);
    double fx = sx - x0, fy = sy - y0;
    uint32_t c00 = img.px[static_cast<size_t>(y0) * img.w + x0];
    uint32_t c10 = img.px[static_cast<size_t>(y0) * img.w + x1];
    uint32_t c01 = img.px[static_cast<size_t>(y1) * img.w + x0];
    uint32_t c11 = img.px[static_cast<size_t>(y1) * img.w + x1];
    auto mix = [&](double v00, double v10, double v01, double v11) {
        double top = v00 + (v10 - v00) * fx;
        double bot = v01 + (v11 - v01) * fx;
        return top + (bot - top) * fy;
    };
    return PackPx(mix(PxR(c00), PxR(c10), PxR(c01), PxR(c11)),
                  mix(PxG(c00), PxG(c10), PxG(c01), PxG(c11)),
                  mix(PxB(c00), PxB(c10), PxB(c01), PxB(c11)), 255.0);
}

struct Pt2 {
    double x = 0, y = 0;
};

double Cross(const Pt2& o, const Pt2& a, const Pt2& b) {
    return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
}

// Andrew 单调链凸包（去掉共线点，与 minAreaRect 口径等价）。
std::vector<Pt2> ConvexHull(std::vector<Pt2> pts) {
    std::sort(pts.begin(), pts.end(), [](const Pt2& a, const Pt2& b) {
        return a.x < b.x || (a.x == b.x && a.y < b.y);
    });
    pts.erase(std::unique(pts.begin(), pts.end(),
                          [](const Pt2& a, const Pt2& b) { return a.x == b.x && a.y == b.y; }),
              pts.end());
    if (pts.size() <= 1) return pts;
    std::vector<Pt2> lo, hi;
    for (const Pt2& p : pts) {
        while (lo.size() >= 2 && Cross(lo[lo.size() - 2], lo.back(), p) <= 0) lo.pop_back();
        lo.push_back(p);
    }
    for (size_t i = pts.size(); i-- > 0;) {
        const Pt2& p = pts[i];
        while (hi.size() >= 2 && Cross(hi[hi.size() - 2], hi.back(), p) <= 0) hi.pop_back();
        hi.push_back(p);
    }
    lo.pop_back();
    hi.pop_back();
    lo.insert(lo.end(), hi.begin(), hi.end());
    return lo;
}

struct MinRect {
    Pt2 c;         // 中心
    double w = 0;  // 沿 u 的边长
    double h = 0;  // 沿 v 的边长
    Pt2 u{1, 0};   // 单位方向
    Pt2 v{0, 1};
    std::array<Pt2, 4> corners() const {
        std::array<Pt2, 4> cs;
        const double s[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        for (int i = 0; i < 4; ++i) {
            cs[i].x = c.x + u.x * (s[i][0] * w / 2) + v.x * (s[i][1] * h / 2);
            cs[i].y = c.y + u.y * (s[i][0] * w / 2) + v.y * (s[i][1] * h / 2);
        }
        return cs;
    }
};

// 旋转卡尺最小面积外接矩形（遍历凸包边方向，与 cv2.minAreaRect 同口径）。
bool MinAreaRect(const std::vector<Pt2>& hull, MinRect& out) {
    if (hull.empty()) return false;
    if (hull.size() == 1) {
        out.c = hull[0];
        out.w = out.h = 0;
        return true;
    }
    double bestArea = -1;
    const size_t n = hull.size();
    for (size_t i = 0; i < n; ++i) {
        Pt2 e{hull[(i + 1) % n].x - hull[i].x, hull[(i + 1) % n].y - hull[i].y};
        double len = std::hypot(e.x, e.y);
        if (len <= 0) continue;
        Pt2 u{e.x / len, e.y / len};
        Pt2 v{-u.y, u.x};
        double minu = 1e30, maxu = -1e30, minv = 1e30, maxv = -1e30;
        for (const Pt2& p : hull) {
            double pu = p.x * u.x + p.y * u.y;
            double pv = p.x * v.x + p.y * v.y;
            minu = std::min(minu, pu); maxu = std::max(maxu, pu);
            minv = std::min(minv, pv); maxv = std::max(maxv, pv);
        }
        double area = (maxu - minu) * (maxv - minv);
        if (bestArea < 0 || area < bestArea) {
            bestArea = area;
            out.u = u; out.v = v;
            out.w = maxu - minu; out.h = maxv - minv;
            double cu = (minu + maxu) / 2, cv = (minv + maxv) / 2;
            out.c = Pt2{u.x * cu + v.x * cv, u.y * cu + v.y * cv};
        }
    }
    return bestArea >= 0;
}

// get_mini_boxes 的点序规则（原文逐行对应）：先按 x 升序（稳定排序），
// 再按两对点的 y 比较定 [tl, tr, br, bl]。
std::array<Pt2, 4> OrderMiniBox(std::array<Pt2, 4> pts) {
    std::stable_sort(pts.begin(), pts.end(),
                     [](const Pt2& a, const Pt2& b) { return a.x < b.x; });
    int i1 = 0, i2 = 2, i3 = 3, i4 = 1;
    if (pts[1].y > pts[0].y) { i1 = 0; i4 = 1; } else { i1 = 1; i4 = 0; }
    if (pts[3].y > pts[2].y) { i2 = 2; i3 = 3; } else { i2 = 3; i3 = 2; }
    return {pts[i1], pts[i2], pts[i3], pts[i4]};
}

Quad ToQuad(const std::array<Pt2, 4>& o) {
    Quad q;
    for (int i = 0; i < 4; ++i) {
        q.p[2 * i] = o[i].x;
        q.p[2 * i + 1] = o[i].y;
    }
    return q;
}

bool PointInConvexQuad(double x, double y, const std::array<Pt2, 4>& q) {
    // 半平面法（边界计入），顶点须为环序（凸四边形）。
    int sign = 0;
    for (int i = 0; i < 4; ++i) {
        Pt2 a = q[i], b = q[(i + 1) % 4];
        double cr = (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x);
        if (cr > 0) { if (sign < 0) return false; sign = 1; }
        else if (cr < 0) { if (sign > 0) return false; sign = -1; }
    }
    return true;
}

} // namespace

long long RoundHalfEven(double x) {
    double fl = std::floor(x);
    double frac = x - fl;
    long long base = static_cast<long long>(fl);
    if (frac > 0.5) return base + 1;
    if (frac < 0.5) return base;
    return (base % 2 == 0) ? base : base + 1; // 恰 .5：取偶
}

int Round32HalfEven(int v) {
    return static_cast<int>(RoundHalfEven(v / 32.0) * 32);
}

DetPlan CalcDetPlan(int inW, int inH) {
    DetPlan plan;
    plan.inW = inW;
    plan.inH = inH;
    int w = inW, h = inH;
    double ratioW = 1.0, ratioH = 1.0;
    // preprocess(): 先 reduce_max_side(2000)，再 increase_min_side(30)，
    // ratio 后步覆盖前步（上游原样语义，含双步同发的角落口径）。
    if (std::max(w, h) > 2000) {
        double ratio = 2000.0 / std::max(w, h);
        int rw = Round32HalfEven(static_cast<int>(w * ratio));
        int rh = Round32HalfEven(static_cast<int>(h * ratio));
        if (rw > 0 && rh > 0) {
            ratioW = static_cast<double>(w) / rw;
            ratioH = static_cast<double>(h) / rh;
            w = rw; h = rh;
        }
    }
    if (std::min(w, h) < 30) {
        double ratio = 30.0 / std::min(w, h);
        int rw = Round32HalfEven(static_cast<int>(w * ratio));
        int rh = Round32HalfEven(static_cast<int>(h * ratio));
        if (rw > 0 && rh > 0) {
            ratioW = static_cast<double>(w) / rw;
            ratioH = static_cast<double>(h) / rh;
            w = rw; h = rh;
        }
    }
    plan.workW = w;
    plan.workH = h;
    plan.ratioW = ratioW;
    plan.ratioH = ratioH;
    // maybe_add_letterbox: h<=30 或 w/h>8 时上下加黑边。
    plan.padTop = 0;
    if (h <= 30 || static_cast<double>(w) / h > 8.0) {
        int newH = std::max(static_cast<int>(w / 8.0), 30) * 2;
        plan.padTop = static_cast<int>(std::abs(newH - h) / 2.0);
    }
    plan.padW = w;
    plan.padH = h + 2 * plan.padTop;
    // DetPreProcess.resize(limit_type=min, 736)：仍走 round32。
    double dratio = 1.0;
    if (std::min(plan.padW, plan.padH) < 736) {
        dratio = plan.padH < plan.padW ? 736.0 / plan.padH : 736.0 / plan.padW;
    }
    plan.detW = Round32HalfEven(static_cast<int>(plan.padW * dratio));
    plan.detH = Round32HalfEven(static_cast<int>(plan.padH * dratio));
    if (plan.detW <= 0) plan.detW = 32;
    if (plan.detH <= 0) plan.detH = 32;
    return plan;
}

PixImage ResizeBilinear(const PixImage& img, int outW, int outH) {
    PixImage out;
    if (img.Empty() || outW <= 0 || outH <= 0) return out;
    out.w = outW;
    out.h = outH;
    out.px.assign(static_cast<size_t>(outW) * outH, 0);
    const double scaleX = static_cast<double>(img.w) / outW;
    const double scaleY = static_cast<double>(img.h) / outH;
    for (int y = 0; y < outH; ++y) {
        double sy = (y + 0.5) * scaleY - 0.5;
        for (int x = 0; x < outW; ++x) {
            double sx = (x + 0.5) * scaleX - 0.5;
            out.px[static_cast<size_t>(y) * outW + x] = SampleBilinear(img, sx, sy);
        }
    }
    return out;
}

PixImage LetterboxPad(const PixImage& work, int padTop) {
    if (padTop <= 0) return work;
    PixImage out;
    out.w = work.w;
    out.h = work.h + 2 * padTop;
    out.px.assign(static_cast<size_t>(out.w) * out.h, 0xFF000000u);
    for (int y = 0; y < work.h; ++y) {
        std::memcpy(&out.px[static_cast<size_t>(y + padTop) * out.w],
                    &work.px[static_cast<size_t>(y) * work.w],
                    static_cast<size_t>(work.w) * sizeof(uint32_t));
    }
    return out;
}

std::vector<float> BuildDetTensor(const PixImage& padded, int detW, int detH) {
    PixImage rs = (padded.w == detW && padded.h == detH) ? padded
                                                         : ResizeBilinear(padded, detW, detH);
    std::vector<float> t(static_cast<size_t>(3) * detW * detH, 0.0f);
    const size_t plane = static_cast<size_t>(detW) * detH;
    for (int y = 0; y < detH; ++y) {
        for (int x = 0; x < detW; ++x) {
            uint32_t c = rs.px[static_cast<size_t>(y) * detW + x];
            size_t i = static_cast<size_t>(y) * detW + x;
            t[i] = static_cast<float>(PxB(c) / 127.5 - 1.0);            // B
            t[plane + i] = static_cast<float>(PxG(c) / 127.5 - 1.0);    // G
            t[2 * plane + i] = static_cast<float>(PxR(c) / 127.5 - 1.0); // R
        }
    }
    return t;
}

double Quad::AabbW() const {
    double mn = p[0], mx = p[0];
    for (int i = 1; i < 4; ++i) { mn = std::min(mn, p[2 * i]); mx = std::max(mx, p[2 * i]); }
    return mx - mn;
}
double Quad::AabbH() const {
    double mn = p[1], mx = p[1];
    for (int i = 1; i < 4; ++i) { mn = std::min(mn, p[2 * i + 1]); mx = std::max(mx, p[2 * i + 1]); }
    return mx - mn;
}

std::vector<Quad> DbPostProcess(const std::vector<float>& prob, int detW, int detH,
                                const DetPlan& plan) {
    std::vector<Quad> out;
    if (detW <= 0 || detH <= 0 ||
        prob.size() < static_cast<size_t>(detW) * static_cast<size_t>(detH))
        return out;
    const size_t N = static_cast<size_t>(detW) * detH;
    // 二值化（>0.3）+ 2x2 膨胀（源像素向右下扩 1 px）。
    std::vector<uint8_t> mask(N, 0);
    for (int y = 0; y < detH; ++y) {
        for (int x = 0; x < detW; ++x) {
            bool on = prob[static_cast<size_t>(y) * detW + x] > 0.3f;
            if (!on && x > 0) on = prob[static_cast<size_t>(y) * detW + x - 1] > 0.3f;
            if (!on && y > 0) on = prob[static_cast<size_t>(y - 1) * detW + x] > 0.3f;
            if (!on && x > 0 && y > 0) on = prob[static_cast<size_t>(y - 1) * detW + x - 1] > 0.3f;
            mask[static_cast<size_t>(y) * detW + x] = on ? 1 : 0;
        }
    }
    // 连通域标记（8 连通，与 findContours 的前景口径一致）。与上游的
    // 差异：RETR_LIST 还会给出孔洞内轮廓，本实现按连通域取外轮廓——
    // 文本 shrink 团块基本为实心，影响可忽略（报告中注明）。
    std::vector<int> label(N, -1);
    int candidates = 0;
    std::vector<int> stack;
    for (size_t start = 0; start < N && candidates < 1000; ++start) {
        if (!mask[start] || label[start] >= 0) continue;
        int id = candidates++;
        // 收集该连通域的边界像素（4 邻域有域外者）。
        std::vector<Pt2> boundary;
        stack.clear();
        stack.push_back(static_cast<int>(start));
        label[start] = id;
        std::vector<int> members;
        while (!stack.empty()) {
            int cur = stack.back();
            stack.pop_back();
            members.push_back(cur);
            int cx = cur % detW, cy = cur / detW;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    int nx = cx + dx, ny = cy + dy;
                    if (nx < 0 || ny < 0 || nx >= detW || ny >= detH) continue;
                    size_t ni = static_cast<size_t>(ny) * detW + nx;
                    if (mask[ni] && label[ni] < 0) {
                        label[ni] = id;
                        stack.push_back(static_cast<int>(ni));
                    }
                }
            }
        }
        for (int cur : members) {
            int cx = cur % detW, cy = cur / detW;
            bool edge = false;
            const int dxs[4] = {1, -1, 0, 0};
            const int dys[4] = {0, 0, 1, -1};
            for (int k = 0; k < 4; ++k) {
                int nx = cx + dxs[k], ny = cy + dys[k];
                if (nx < 0 || ny < 0 || nx >= detW || ny >= detH ||
                    label[static_cast<size_t>(ny) * detW + nx] != id) {
                    edge = true;
                    break;
                }
            }
            if (edge) boundary.push_back(Pt2{static_cast<double>(cx), static_cast<double>(cy)});
        }
        if (boundary.empty()) continue;
        std::vector<Pt2> hull = ConvexHull(boundary);
        MinRect rect;
        if (!MinAreaRect(hull, rect)) continue;
        if (std::min(rect.w, rect.h) < 3.0) continue; // sside < min_size
        std::array<Pt2, 4> mini = OrderMiniBox(rect.corners());
        // box_score_fast：mini 框多边形内概率均值（像素中心采样近似 fillPoly）。
        double score = 0.0;
        {
            double mnx = mini[0].x, mxx = mini[0].x, mny = mini[0].y, mxy = mini[0].y;
            for (const Pt2& p : mini) {
                mnx = std::min(mnx, p.x); mxx = std::max(mxx, p.x);
                mny = std::min(mny, p.y); mxy = std::max(mxy, p.y);
            }
            int xmin = std::clamp(static_cast<int>(std::floor(mnx)), 0, detW - 1);
            int xmax = std::clamp(static_cast<int>(std::ceil(mxx)), 0, detW - 1);
            int ymin = std::clamp(static_cast<int>(std::floor(mny)), 0, detH - 1);
            int ymax = std::clamp(static_cast<int>(std::ceil(mxy)), 0, detH - 1);
            double sum = 0.0;
            long long cnt = 0;
            for (int y = ymin; y <= ymax; ++y) {
                for (int x = xmin; x <= xmax; ++x) {
                    if (PointInConvexQuad(x, y, mini)) {
                        sum += prob[static_cast<size_t>(y) * detW + x];
                        ++cnt;
                    }
                }
            }
            score = cnt > 0 ? sum / cnt : 0.0;
        }
        if (0.5 > score) continue; // box_thresh
        // unclip：矩形多边形 area*1.6/length 为偏移距，框在自身坐标系内
        // 等距外扩（JT_ROUND 的 minAreaRect 等价形）。
        double dist = (rect.w * rect.h) * 1.6 / (2.0 * (rect.w + rect.h));
        MinRect big = rect;
        big.w += 2 * dist;
        big.h += 2 * dist;
        if (std::min(big.w, big.h) < 5.0) continue; // sside < min_size + 2
        std::array<Pt2, 4> ordered = OrderMiniBox(big.corners());
        // boxes_from_bitmap 的缩放+半偶舍入+钳制（det 帧 -> padded 帧）。
        Quad q;
        for (int i = 0; i < 4; ++i) {
            double fx = static_cast<double>(RoundHalfEven(ordered[i].x / detW * plan.padW));
            double fy = static_cast<double>(RoundHalfEven(ordered[i].y / detH * plan.padH));
            q.p[2 * i] = std::clamp(fx, 0.0, static_cast<double>(plan.padW));
            q.p[2 * i + 1] = std::clamp(fy, 0.0, static_cast<double>(plan.padH));
        }
        out.push_back(q);
    }
    return out;
}

Quad MapQuadToInput(const Quad& q, const DetPlan& plan) {
    Quad r;
    for (int i = 0; i < 4; ++i) {
        double x = q.p[2 * i] * plan.ratioW;
        double y = (q.p[2 * i + 1] - plan.padTop) * plan.ratioH;
        r.p[2 * i] = std::clamp(x, 0.0, static_cast<double>(plan.inW));
        r.p[2 * i + 1] = std::clamp(y, 0.0, static_cast<double>(plan.inH));
    }
    return r;
}

PixImage WarpQuadCrop(const PixImage& padded, const Quad& q) {
    PixImage empty;
    if (padded.Empty()) return empty;
    Pt2 src[4];
    for (int i = 0; i < 4; ++i) src[i] = Pt2{q.p[2 * i], q.p[2 * i + 1]};
    auto dist = [](const Pt2& a, const Pt2& b) { return std::hypot(a.x - b.x, a.y - b.y); };
    int cropW = static_cast<int>(std::max(dist(src[0], src[1]), dist(src[2], src[3])));
    int cropH = static_cast<int>(std::max(dist(src[0], src[3]), dist(src[1], src[2])));
    if (cropW < 1 || cropH < 1) return empty;
    // 单应矩阵 src->dst（dst 角点 (0,0)(W,0)(W,H)(0,H)，cv2 口径），
    // 解 8 元线性方程组（高斯消元），再求逆做 dst->src 采样。
    double A[8][9] = {};
    const double dx[4] = {0, static_cast<double>(cropW), static_cast<double>(cropW), 0};
    const double dy[4] = {0, 0, static_cast<double>(cropH), static_cast<double>(cropH)};
    for (int i = 0; i < 4; ++i) {
        double x = src[i].x, y = src[i].y, X = dx[i], Y = dy[i];
        double* r0 = A[2 * i];
        r0[0] = x; r0[1] = y; r0[2] = 1; r0[6] = -x * X; r0[7] = -y * X; r0[8] = X;
        double* r1 = A[2 * i + 1];
        r1[3] = x; r1[4] = y; r1[5] = 1; r1[6] = -x * Y; r1[7] = -y * Y; r1[8] = Y;
    }
    for (int col = 0; col < 8; ++col) {
        int piv = col;
        for (int r = col + 1; r < 8; ++r)
            if (std::fabs(A[r][col]) > std::fabs(A[piv][col])) piv = r;
        if (std::fabs(A[piv][col]) < 1e-12) return empty;
        if (piv != col)
            for (int k = col; k < 9; ++k) std::swap(A[piv][k], A[col][k]);
        for (int r = 0; r < 8; ++r) {
            if (r == col) continue;
            double f = A[r][col] / A[col][col];
            for (int k = col; k < 9; ++k) A[r][k] -= f * A[col][k];
        }
    }
    double H[9];
    for (int i = 0; i < 8; ++i) H[i] = A[i][8] / A[i][i];
    H[8] = 1.0;
    // 逆矩阵（dst->src）。
    double a = H[0], b = H[1], c = H[2], d = H[3], e = H[4], f = H[5], g = H[6], hh = H[7], ii = H[8];
    double det = a * (e * ii - f * hh) - b * (d * ii - f * g) + c * (d * hh - e * g);
    if (std::fabs(det) < 1e-12) return empty;
    double inv[9] = {
        (e * ii - f * hh) / det, (c * hh - b * ii) / det, (b * f - c * e) / det,
        (f * g - d * ii) / det,  (a * ii - c * g) / det,  (c * d - a * f) / det,
        (d * hh - e * g) / det,  (b * g - a * hh) / det,  (a * e - b * d) / det};
    PixImage out;
    out.w = cropW;
    out.h = cropH;
    out.px.assign(static_cast<size_t>(cropW) * cropH, 0);
    for (int y = 0; y < cropH; ++y) {
        for (int x = 0; x < cropW; ++x) {
            double wgt = inv[6] * x + inv[7] * y + inv[8];
            double sx = (inv[0] * x + inv[1] * y + inv[2]) / wgt;
            double sy = (inv[3] * x + inv[4] * y + inv[5]) / wgt;
            out.px[static_cast<size_t>(y) * cropW + x] = SampleBilinear(padded, sx, sy);
        }
    }
    // 高宽比 >=1.5 逆时针旋 90 度（np.rot90 口径）。
    if (static_cast<double>(out.h) / out.w >= 1.5) {
        PixImage rot;
        rot.w = out.h;
        rot.h = out.w;
        rot.px.assign(static_cast<size_t>(rot.w) * rot.h, 0);
        for (int y = 0; y < rot.h; ++y)
            for (int x = 0; x < rot.w; ++x)
                rot.px[static_cast<size_t>(y) * rot.w + x] =
                    out.px[static_cast<size_t>(x) * out.w + (out.w - 1 - y)];
        return rot;
    }
    return out;
}

PixImage Rotate180(const PixImage& img) {
    PixImage out = img;
    const size_t n = img.px.size();
    for (size_t i = 0; i < n; ++i) out.px[i] = img.px[n - 1 - i];
    return out;
}

namespace {
// cls/rec 共用：图按高 H 缩放（宽 ceil(H*w/h) 并钳制），BGR CHW
// 归一化后右补 0 到 tensorW。
std::vector<float> BuildNormTensor(const PixImage& crop, int H, int tensorW,
                                   int& resizedWOut) {
    double ratio = crop.h > 0 ? static_cast<double>(crop.w) / crop.h : 1.0;
    int resizedW = static_cast<int>(std::ceil(H * ratio));
    if (resizedW > tensorW) resizedW = tensorW;
    if (resizedW < 1) resizedW = 1;
    resizedWOut = resizedW;
    PixImage rs = (crop.w == resizedW && crop.h == H) ? crop
                                                      : ResizeBilinear(crop, resizedW, H);
    std::vector<float> t(static_cast<size_t>(3) * H * tensorW, 0.0f);
    const size_t plane = static_cast<size_t>(H) * tensorW;
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < resizedW; ++x) {
            uint32_t c = rs.px[static_cast<size_t>(y) * resizedW + x];
            size_t i = static_cast<size_t>(y) * tensorW + x;
            t[i] = static_cast<float>(PxB(c) / 127.5 - 1.0);
            t[plane + i] = static_cast<float>(PxG(c) / 127.5 - 1.0);
            t[2 * plane + i] = static_cast<float>(PxR(c) / 127.5 - 1.0);
        }
    }
    return t;
}
} // namespace

std::vector<float> BuildClsTensor(const PixImage& crop, int imgH, int imgW) {
    int rw = 0;
    return BuildNormTensor(crop, imgH, imgW, rw);
}

std::vector<float> BuildRecTensor(const PixImage& crop, int& outImgW, int imgH) {
    double ratio = crop.h > 0 ? static_cast<double>(crop.w) / crop.h : 1.0;
    double maxWhRatio = std::max(320.0 / 48.0, ratio);
    outImgW = static_cast<int>(imgH * maxWhRatio);
    int rw = 0;
    return BuildNormTensor(crop, imgH, outImgW, rw);
}

CtcResult CtcGreedyDecode(const float* probs, int T, int C,
                          const std::vector<std::wstring>& dict) {
    CtcResult res;
    if (!probs || T <= 0 || C <= 0) return res;
    const int dictN = static_cast<int>(dict.size());
    std::wstring text;
    double confSum = 0.0;
    int confCnt = 0;
    int prev = -1;
    for (int t = 0; t < T; ++t) {
        const float* row = probs + static_cast<size_t>(t) * C;
        int best = 0;
        for (int c = 1; c < C; ++c)
            if (row[c] > row[best]) best = c;
        bool selected = (t == 0) || (best != prev);
        prev = best;
        if (!selected || best == 0) continue;
        if (best >= 1 && best <= dictN) text += dict[static_cast<size_t>(best) - 1];
        else if (best == dictN + 1) text += L' ';
        confSum += row[best];
        ++confCnt;
    }
    res.text = text;
    res.conf = confCnt > 0 ? confSum / confCnt : 0.0;
    return res;
}
