// ImgPipe 实现：见 imgpipe.h 的架构说明。算法均为整数/滑动窗口友好的实现，
// 不依赖第三方库；大图路径（导出全分辨率）避免整图积分图等高内存结构。
#include "imgpipe.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <numeric>

namespace {

int ClampI(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

uint8_t ClampU8(int v) { return static_cast<uint8_t>(ClampI(v, 0, 255)); }

// Otsu 阈值（灰度直方图）；全图同色时返回该值。
int OtsuThreshold(const std::vector<uint8_t>& gray) {
    long hist[256] = {0};
    for (uint8_t g : gray) hist[g]++;
    long total = static_cast<long>(gray.size());
    if (total == 0) return 128;
    long sum = 0;
    for (int i = 0; i < 256; ++i) sum += static_cast<long>(i) * hist[i];
    long sumB = 0, wB = 0;
    double best = -1;
    int thr = 128;
    for (int i = 0; i < 256; ++i) {
        wB += hist[i];
        if (wB == 0) continue;
        long wF = total - wB;
        if (wF == 0) break;
        sumB += static_cast<long>(i) * hist[i];
        double mB = static_cast<double>(sumB) / wB;
        double mF = static_cast<double>(sum - sumB) / wF;
        double between = static_cast<double>(wB) * wF * (mB - mF) * (mB - mF);
        if (between > best) {
            best = between;
            thr = i;
        }
    }
    return thr;
}

// 一维滑动盒平均（src/dst 等长，半径 r，边缘复制）。
void BoxBlurLine(const float* src, float* dst, int n, int r) {
    if (n <= 0) return;
    double acc = 0;
    for (int i = -r; i <= r; ++i) acc += src[ClampI(i, 0, n - 1)];
    int cnt = 2 * r + 1;
    for (int x = 0; x < n; ++x) {
        dst[x] = static_cast<float>(acc / cnt);
        int sub = ClampI(x - r, 0, n - 1), add = ClampI(x + r + 1, 0, n - 1);
        acc += src[add] - src[sub];
    }
}

// float 平面盒模糊（可分离滑动窗口，O(N) 与半径无关；引导滤波用）。
void BoxBlurFloat(const std::vector<float>& src, std::vector<float>& dst, int w, int h, int r) {
    dst.assign(static_cast<size_t>(w) * h, 0.0f);
    if (w <= 0 || h <= 0) return;
    std::vector<float> tmp(static_cast<size_t>(w) * h);
    std::vector<float> line(static_cast<size_t>(std::max(w, h)));
    std::vector<float> lineOut(static_cast<size_t>(std::max(w, h)));
    for (int y = 0; y < h; ++y) {
        const float* srow = &src[static_cast<size_t>(y) * w];
        for (int x = 0; x < w; ++x) line[x] = srow[x];
        BoxBlurLine(line.data(), lineOut.data(), w, r);
        float* trow = &tmp[static_cast<size_t>(y) * w];
        for (int x = 0; x < w; ++x) trow[x] = lineOut[x];
    }
    for (int x = 0; x < w; ++x) {
        for (int y = 0; y < h; ++y) line[y] = tmp[static_cast<size_t>(y) * w + x];
        BoxBlurLine(line.data(), lineOut.data(), h, r);
        for (int y = 0; y < h; ++y) dst[static_cast<size_t>(y) * w + x] = lineOut[y];
    }
}

// 一维滑动 min/max（单调队列，O(n)）；边缘复制口径与 BoxBlurLine 一致。
void SlideMinMaxLine(const float* src, float* dstMn, float* dstMx, int n, int r) {
    if (n <= 0) return;
    std::vector<int> dqMn, dqMx;
    dqMn.reserve(static_cast<size_t>(2 * r + 2));
    dqMx.reserve(static_cast<size_t>(2 * r + 2));
    auto at = [&](int i) { return src[ClampI(i, 0, n - 1)]; };
    for (int i = -r; i <= r; ++i) {
        while (!dqMn.empty() && at(dqMn.back()) >= at(i)) dqMn.pop_back();
        dqMn.push_back(i);
        while (!dqMx.empty() && at(dqMx.back()) <= at(i)) dqMx.pop_back();
        dqMx.push_back(i);
    }
    for (int x = 0; x < n; ++x) {
        dstMn[x] = at(dqMn.front());
        dstMx[x] = at(dqMx.front());
        int out = x - r, in = x + r + 1;
        if (!dqMn.empty() && dqMn.front() == out) dqMn.erase(dqMn.begin());
        if (!dqMx.empty() && dqMx.front() == out) dqMx.erase(dqMx.begin());
        // 新样本恒入队（越界下标由 at() 钳制取样，与窗口右缘复制口径一致）。
        while (!dqMn.empty() && at(dqMn.back()) >= at(in)) dqMn.pop_back();
        dqMn.push_back(in);
        while (!dqMx.empty() && at(dqMx.back()) <= at(in)) dqMx.pop_back();
        dqMx.push_back(in);
    }
}

// 二维局部 min/max（可分离两遍 SlideMinMaxLine）。
void LocalMinMax(const std::vector<float>& src, std::vector<float>& mn, std::vector<float>& mx,
                 int w, int h, int r) {
    mn.assign(static_cast<size_t>(w) * h, 0.0f);
    mx.assign(static_cast<size_t>(w) * h, 0.0f);
    if (w <= 0 || h <= 0) return;
    std::vector<float> tMn(static_cast<size_t>(w) * h), tMx(static_cast<size_t>(w) * h);
    std::vector<float> line(static_cast<size_t>(std::max(w, h)));
    std::vector<float> oMn(static_cast<size_t>(std::max(w, h))), oMx(static_cast<size_t>(std::max(w, h)));
    for (int y = 0; y < h; ++y) {
        const float* srow = &src[static_cast<size_t>(y) * w];
        for (int x = 0; x < w; ++x) line[x] = srow[x];
        SlideMinMaxLine(line.data(), oMn.data(), oMx.data(), w, r);
        for (int x = 0; x < w; ++x) {
            tMn[static_cast<size_t>(y) * w + x] = oMn[x];
            tMx[static_cast<size_t>(y) * w + x] = oMx[x];
        }
    }
    for (int x = 0; x < w; ++x) {
        for (int y = 0; y < h; ++y) line[y] = tMn[static_cast<size_t>(y) * w + x];
        SlideMinMaxLine(line.data(), oMn.data(), oMx.data(), h, r);
        // 列向第二遍对 mn 取 min、对 mx 取 max，需分别再跑一遍：
        for (int y = 0; y < h; ++y) mn[static_cast<size_t>(y) * w + x] = oMn[y];
        for (int y = 0; y < h; ++y) line[y] = tMx[static_cast<size_t>(y) * w + x];
        SlideMinMaxLine(line.data(), oMn.data(), oMx.data(), h, r);
        for (int y = 0; y < h; ++y) mx[static_cast<size_t>(y) * w + x] = oMx[y];
    }
}

// 自引导滤波基础层：base = mean_a·I + mean_b（a = var/(var+eps)）。
// 平坦区 var≈0 → a≈0、base≈局部均值（细节全量分离）；边缘区 var≫eps →
// a≈1、base≈I（细节≈0），这正是它压光晕的机理。
void GuidedBase(const std::vector<float>& I, std::vector<float>& base, int w, int h, int r,
                double eps) {
    size_t n = static_cast<size_t>(w) * h;
    std::vector<float> meanI, meanII, sq(n), a(n), b(n), meanA, meanB;
    BoxBlurFloat(I, meanI, w, h, r);
    for (size_t i = 0; i < n; ++i) sq[i] = I[i] * I[i];
    BoxBlurFloat(sq, meanII, w, h, r);
    for (size_t i = 0; i < n; ++i) {
        double var = static_cast<double>(meanII[i]) - static_cast<double>(meanI[i]) * meanI[i];
        double av = var / (var + eps);
        a[i] = static_cast<float>(av);
        b[i] = static_cast<float>((1.0 - av) * meanI[i]);
    }
    BoxBlurFloat(a, meanA, w, h, r);
    BoxBlurFloat(b, meanB, w, h, r);
    base.assign(n, 0.0f);
    for (size_t i = 0; i < n; ++i) base[i] = meanA[i] * I[i] + meanB[i];
}

// 软阈值（coring）：|d|<=τ 的细节（纸纹/噪点量级）归零，余者线性收缩。
double SoftCore(double d, double tau) {
    if (d > tau) return d - tau;
    if (d < -tau) return d + tau;
    return 0.0;
}

// 灰度盒模糊（可分离滑动窗口，src 与 dst 可同址需经中间缓冲——内部处理）。
void BoxBlurGray(const std::vector<uint8_t>& src, std::vector<float>& dst, int w, int h, int r) {
    dst.assign(static_cast<size_t>(w) * h, 0.0f);
    if (w <= 0 || h <= 0) return;
    std::vector<float> tmp(static_cast<size_t>(w) * h);
    std::vector<float> line(static_cast<size_t>(std::max(w, h)));
    std::vector<float> lineOut(static_cast<size_t>(std::max(w, h)));
    for (int y = 0; y < h; ++y) {
        const uint8_t* srow = &src[static_cast<size_t>(y) * w];
        for (int x = 0; x < w; ++x) line[x] = srow[x];
        BoxBlurLine(line.data(), lineOut.data(), w, r);
        float* trow = &tmp[static_cast<size_t>(y) * w];
        for (int x = 0; x < w; ++x) trow[x] = lineOut[x];
    }
    for (int x = 0; x < w; ++x) {
        for (int y = 0; y < h; ++y) line[y] = tmp[static_cast<size_t>(y) * w + x];
        BoxBlurLine(line.data(), lineOut.data(), h, r);
        for (int y = 0; y < h; ++y) dst[static_cast<size_t>(y) * w + x] = lineOut[y];
    }
}

} // namespace

// ---------- 参数序列化 ----------

bool PipeParams::operator==(const PipeParams& o) const {
    bool toneEq = true;
    for (int ch = 0; ch < 4; ++ch)
        if (levels[ch] != o.levels[ch] || curvePts[ch] != o.curvePts[ch]) toneEq = false;
    return illum == o.illum && illumStrength == o.illumStrength && deskew == o.deskew &&
           deskewManual100 == o.deskewManual100 && dewarp == o.dewarp &&
           dewarpStrength == o.dewarpStrength && crop == o.crop &&
           cropMarginPct == o.cropMarginPct && despeckle == o.despeckle &&
           despeckleSize == o.despeckleSize && sharpen == o.sharpen && usmAmount == o.usmAmount &&
           usmRadius == o.usmRadius && clahe == o.clahe && claheClip10 == o.claheClip10 &&
           descreen == o.descreen && ink == o.ink && inkStrength == o.inkStrength &&
           binarize == o.binarize && binWindow == o.binWindow &&
           binOffset == o.binOffset && binMethod == o.binMethod && binBlock == o.binBlock &&
           binC == o.binC && brightness == o.brightness && contrast == o.contrast &&
           gamma100 == o.gamma100 && split == o.split && splitOffset == o.splitOffset &&
           forceAlpha == o.forceAlpha && toneEq;
}

std::string PipeParams::Signature() const {
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "v5;il=%d;is=%d;ds=%d;dm=%d;dw=%d;dws=%d;cr=%d;cm=%d;dp=%d;dz=%d;sh=%d;ua=%d;ur=%d;"
                  "cl=%d;cc=%d;dn=%d;ik=%d;iks=%d;"
                  "bn=%d;bw=%d;bo=%d;br=%d;ct=%d;gm=%d;sp=%d;so=%d;fa=%d",
                  illum ? 1 : 0, illumStrength, deskew ? 1 : 0, deskewManual100, dewarp ? 1 : 0,
                  dewarpStrength, crop ? 1 : 0,
                  cropMarginPct, despeckle ? 1 : 0, despeckleSize, sharpen ? 1 : 0, usmAmount,
                  usmRadius, clahe ? 1 : 0, claheClip10, descreen ? 1 : 0, ink ? 1 : 0,
                  inkStrength,
                  binarize ? 1 : 0, binWindow, binOffset, brightness, contrast,
                  gamma100, split ? 1 : 0, splitOffset, forceAlpha ? 1 : 0);
    std::string s = buf;
    // v5 追加键（规范形：恒等/缺省一律省略，保证同参数同签名）：
    // 二值化 OpenCV 法：bm!=0 时输出 bm/bb/bc 三键。
    if (binMethod != 0) {
        char t[64];
        std::snprintf(t, sizeof(t), ";bm=%d;bb=%d;bc=%d", binMethod, binBlock, binC);
        s += t;
    }
    // 色阶：lv<ch>=inB,inW,gamma100,outB,outW（仅非恒等通道）。
    for (int ch = 0; ch < 4; ++ch) {
        const LevelsParams& lv = levels[ch];
        if (lv.IsIdentity()) continue;
        char t[96];
        std::snprintf(t, sizeof(t), ";lv%d=%d,%d,%d,%d,%d", ch, lv.inBlack, lv.inWhite,
                      lv.gamma100, lv.outBlack, lv.outWhite);
        s += t;
    }
    // 曲线：cu<ch>=x0,y0,x1,y1,...（仅非恒等通道）。
    for (int ch = 0; ch < 4; ++ch) {
        if (CurveIsIdentity(curvePts[ch])) continue;
        s += ";cu" + std::to_string(ch) + "=";
        bool first = true;
        for (const auto& pt : curvePts[ch]) {
            if (!first) s += ",";
            first = false;
            s += std::to_string(pt.x) + "," + std::to_string(pt.y);
        }
    }
    return s;
}

bool PipeParams::Parse(const std::string& s, PipeParams& out) {
    // v1 = 旧串（无 CLAHE/去网纹键，缺省关）；v2 = 无墨色加深键（缺省关，
    // 旧书行为不变）；v3 = 无曲面展平键（缺省关，旧书行为不变）；
    // v4 = 无二值化方法/色调级键（缺省：现有方法＋色调恒等，旧书行为
    // 不变）；v5 = 现行串。未知键忽略，向前兼容。
    if (s.rfind("v1", 0) != 0 && s.rfind("v2", 0) != 0 && s.rfind("v3", 0) != 0 &&
        s.rfind("v4", 0) != 0 && s.rfind("v5", 0) != 0)
        return false;
    PipeParams p;
    size_t pos = 0;
    auto nextTok = [&]() -> std::string {
        size_t e = s.find(';', pos);
        std::string t = s.substr(pos, e == std::string::npos ? e : e - pos);
        pos = (e == std::string::npos) ? s.size() : e + 1;
        return t;
    };
    nextTok(); // v1
    while (pos < s.size()) {
        std::string t = nextTok();
        size_t eq = t.find('=');
        if (eq == std::string::npos) return false;
        std::string k = t.substr(0, eq);
        int v = std::atoi(t.c_str() + eq + 1);
        if (k == "il") p.illum = v != 0;
        else if (k == "is") p.illumStrength = ClampI(v, 0, 100);
        else if (k == "ds") p.deskew = v != 0;
        else if (k == "dm") p.deskewManual100 = ClampI(v, -500, 500);
        else if (k == "dw") p.dewarp = v != 0;
        else if (k == "dws") p.dewarpStrength = ClampI(v, 0, 100);
        else if (k == "cr") p.crop = v != 0;
        else if (k == "cm") p.cropMarginPct = ClampI(v, 0, 20);
        else if (k == "dp") p.despeckle = v != 0;
        else if (k == "dz") p.despeckleSize = ClampI(v, 1, 32);
        else if (k == "sh") p.sharpen = v != 0;
        else if (k == "ua") p.usmAmount = ClampI(v, 0, 200);
        else if (k == "ur") p.usmRadius = ClampI(v, 1, 6);
        else if (k == "cl") p.clahe = v != 0;
        else if (k == "cc") p.claheClip10 = ClampI(v, 15, 25);
        else if (k == "dn") p.descreen = v != 0;
        else if (k == "ik") p.ink = v != 0;
        else if (k == "iks") p.inkStrength = ClampI(v, 0, 100);
        else if (k == "bn") p.binarize = v != 0;
        else if (k == "bw") p.binWindow = ClampI(v, 3, 99);
        else if (k == "bo") p.binOffset = ClampI(v, 0, 60);
        else if (k == "br") p.brightness = ClampI(v, -100, 100);
        else if (k == "ct") p.contrast = ClampI(v, -100, 100);
        else if (k == "gm") p.gamma100 = ClampI(v, 20, 300);
        else if (k == "sp") p.split = v != 0;
        else if (k == "so") p.splitOffset = ClampI(v, -100, 100);
        else if (k == "fa") p.forceAlpha = v != 0;
        else if (k == "bm") p.binMethod = ClampI(v, 0, 2);
        else if (k == "bb") p.binBlock = ClampI(v, 3, 99);
        else if (k == "bc") p.binC = ClampI(v, -50, 50);
        else if (k.size() == 3 && k.rfind("lv", 0) == 0 && k[2] >= '0' && k[2] <= '3') {
            // lv<ch>=inB,inW,gamma100,outB,outW（逗号分隔 5 整数）
            int nums[5] = {0, 255, 100, 0, 255};
            const char* cur = t.c_str() + eq + 1;
            for (int i = 0; i < 5; ++i) {
                nums[i] = std::atoi(cur);
                const char* comma = std::strchr(cur, ',');
                if (!comma) break;
                cur = comma + 1;
            }
            LevelsParams& lv = p.levels[k[2] - '0'];
            lv.inBlack = ClampI(nums[0], 0, 254);
            lv.inWhite = ClampI(nums[1], lv.inBlack + 1, 255);
            lv.gamma100 = ClampI(nums[2], 10, 999);
            lv.outBlack = ClampI(nums[3], 0, 255);
            lv.outWhite = ClampI(nums[4], 0, 255);
        } else if (k.size() == 3 && k.rfind("cu", 0) == 0 && k[2] >= '0' && k[2] <= '3') {
            // cu<ch>=x0,y0,x1,y1,...（逗号分隔偶数个整数）
            std::vector<CurvePoint> pts;
            const char* cur = t.c_str() + eq + 1;
            while (*cur) {
                int xv = std::atoi(cur);
                const char* comma = std::strchr(cur, ',');
                if (!comma) break;
                int yv = std::atoi(comma + 1);
                CurvePoint pt;
                pt.x = static_cast<uint8_t>(ClampI(xv, 0, 255));
                pt.y = static_cast<uint8_t>(ClampI(yv, 0, 255));
                pts.push_back(pt);
                const char* next = std::strchr(comma + 1, ',');
                if (!next) break;
                cur = next + 1;
            }
            if (pts.size() >= 2) p.curvePts[k[2] - '0'] = pts;
        }
        // 未知键忽略（向前兼容）
    }
    out = p;
    return true;
}

PipeParams PipePresetPhoto() {
    PipeParams p;
    p.illum = true;
    p.illumStrength = 100;
    p.deskew = true;
    p.crop = true;
    p.cropMarginPct = 2;
    p.despeckle = true;
    p.despeckleSize = 3;
    p.sharpen = true;
    p.usmAmount = 56;
    p.usmRadius = 2;
    p.contrast = 5;
    // 拍照书正文多为相机糊化后的灰字：墨色加深补墨芯密度（强度中档，
    // 拍照页另有照度平场打底，避免双重过冲）。
    p.ink = true;
    p.inkStrength = 68;
    return p;
}

PipeParams PipePresetPrint() {
    PipeParams p;
    p.deskew = true;
    p.crop = true;
    p.cropMarginPct = 2;
    p.despeckle = true;
    p.despeckleSize = 4;
    p.sharpen = true;
    p.usmAmount = 60;
    p.usmRadius = 2;
    // 影印书多为影印发灰件：缺省开 CLAHE 局部对比（clip 2.0，与照度修正分工：
    // 照度管大尺度光照面，CLAHE 补笔画级局部对比）。拍照书有照度修正且
    // 纸面噪声大，不缺省开；文字书走二值化，CLAHE 自动跳过，均保持关。
    p.clahe = true;
    p.claheClip10 = 20;
    // 影印书正文发灰是主诉（基准实测墨芯 71 vs 原本 36）：墨色加深为主
    // 力把它拉向 ~35–40，与 CLAHE 分工（CLAHE 管局部对比、墨色管绝对
    // 墨芯电平与透印压制）。
    p.ink = true;
    p.inkStrength = 60;
    return p;
}

PipeParams PipePresetText() {
    PipeParams p;
    p.deskew = true;
    p.crop = true;
    p.cropMarginPct = 2;
    p.binarize = true;
    p.despeckle = true;
    p.despeckleSize = 4;
    return p;
}

// ---------- 基础 ----------

void ToGray(const PixImage& img, std::vector<uint8_t>& gray) {
    gray.resize(img.px.size());
    for (size_t i = 0; i < img.px.size(); ++i) gray[i] = GrayOf(img.px[i]);
}

PixImage DownscaleTo(const PixImage& img, int maxDim) {
    if (img.Empty() || maxDim <= 0) return img;
    int longSide = std::max(img.w, img.h);
    if (longSide <= maxDim) return img;
    double scale = static_cast<double>(maxDim) / longSide;
    int ow = std::max(1, static_cast<int>(img.w * scale + 0.5));
    int oh = std::max(1, static_cast<int>(img.h * scale + 0.5));
    PixImage out;
    out.w = ow;
    out.h = oh;
    out.px.assign(static_cast<size_t>(ow) * oh, 0);
    // 盒采样：目标像素覆盖源矩形 [x0,x1)×[y0,y1)，取整像素均值（边缘块缩小）。
    for (int y = 0; y < oh; ++y) {
        int sy0 = static_cast<int>(static_cast<double>(y) * img.h / oh);
        int sy1 = std::max(sy0 + 1, static_cast<int>(static_cast<double>(y + 1) * img.h / oh));
        sy1 = std::min(sy1, img.h);
        for (int x = 0; x < ow; ++x) {
            int sx0 = static_cast<int>(static_cast<double>(x) * img.w / ow);
            int sx1 = std::max(sx0 + 1, static_cast<int>(static_cast<double>(x + 1) * img.w / ow));
            sx1 = std::min(sx1, img.w);
            long sr = 0, sg = 0, sb = 0, sa = 0, n = 0;
            for (int sy = sy0; sy < sy1; ++sy) {
                const uint32_t* row = &img.px[static_cast<size_t>(sy) * img.w];
                for (int sx = sx0; sx < sx1; ++sx) {
                    uint32_t c = row[sx];
                    sa += c >> 24;
                    sr += (c >> 16) & 0xFF;
                    sg += (c >> 8) & 0xFF;
                    sb += c & 0xFF;
                    ++n;
                }
            }
            out.px[static_cast<size_t>(y) * ow + x] =
                MakeRGB(static_cast<int>(sr / n), static_cast<int>(sg / n),
                        static_cast<int>(sb / n), static_cast<int>(sa / n));
        }
    }
    return out;
}

void RotateImageCW(PixImage& img, double cwDeg) {
    if (img.Empty() || std::fabs(cwDeg) < 0.005) return;
    const double rad = cwDeg * 3.141592653589793 / 180.0;
    const double cs = std::cos(rad), sn = std::sin(rad);
    const double cx = (img.w - 1) / 2.0, cy = (img.h - 1) / 2.0;
    std::vector<uint32_t> out(img.px.size(), MakeRGB(255, 255, 255));
    // 正向映射（内容顺时针）：(dx',dy') = (dx·cs − dy·sn, dx·sn + dy·cs)（y 向下坐标系）。
    // 采样走逆映射：源偏移 = (dx'·cs + dy'·sn, −dx'·sn + dy'·cs)。
    for (int y = 0; y < img.h; ++y) {
        double dy = y - cy;
        double sx0 = cx + (-cx) * cs + dy * sn; // dx' = -cx 处的源坐标
        double sy0 = cy + -(-cx) * sn + dy * cs;
        double sx = sx0, sy = sy0;
        for (int x = 0; x < img.w; ++x) {
            int ix = static_cast<int>(std::floor(sx));
            int iy = static_cast<int>(std::floor(sy));
            double fx = sx - ix, fy = sy - iy;
            if (ix >= -1 && iy >= -1 && ix < img.w && iy < img.h) {
                double acc[4] = {0, 0, 0, 0};
                for (int oy = 0; oy <= 1; ++oy) {
                    for (int ox = 0; ox <= 1; ++ox) {
                        int px = ix + ox, py = iy + oy;
                        double wgt = (ox ? fx : 1 - fx) * (oy ? fy : 1 - fy);
                        uint32_t c = MakeRGB(255, 255, 255);
                        if (px >= 0 && py >= 0 && px < img.w && py < img.h)
                            c = img.px[static_cast<size_t>(py) * img.w + px];
                        acc[0] += wgt * (c >> 24);
                        acc[1] += wgt * ((c >> 16) & 0xFF);
                        acc[2] += wgt * ((c >> 8) & 0xFF);
                        acc[3] += wgt * (c & 0xFF);
                    }
                }
                out[static_cast<size_t>(y) * img.w + x] =
                    MakeRGB(static_cast<int>(acc[1] + 0.5), static_cast<int>(acc[2] + 0.5),
                            static_cast<int>(acc[3] + 0.5), static_cast<int>(acc[0] + 0.5));
            }
            sx += cs;
            sy += -sn;
        }
    }
    img.px.swap(out);
}

void CropInPlace(PixImage& img, int x, int y, int w, int h) {
    if (img.Empty()) return;
    x = ClampI(x, 0, img.w - 1);
    y = ClampI(y, 0, img.h - 1);
    w = ClampI(w, 1, img.w - x);
    h = ClampI(h, 1, img.h - y);
    std::vector<uint32_t> out(static_cast<size_t>(w) * h);
    for (int r = 0; r < h; ++r)
        std::memcpy(&out[static_cast<size_t>(r) * w],
                    &img.px[static_cast<size_t>(y + r) * img.w + x],
                    static_cast<size_t>(w) * 4);
    img.w = w;
    img.h = h;
    img.px.swap(out);
}

PixImage SplitHalf(const PixImage& img, int spineX, bool left) {
    PixImage out = img;
    if (img.Empty()) return out;
    int sx = ClampI(spineX, 1, img.w - 1);
    if (left)
        CropInPlace(out, 0, 0, sx, img.h);
    else
        CropInPlace(out, sx, 0, img.w - sx, img.h);
    return out;
}

// ---------- 检测 ----------

double DetectSkewDeg(const std::vector<uint8_t>& gray, int w, int h) {
    if (w <= 0 || h <= 0 || gray.size() != static_cast<size_t>(w) * h) return 0.0;
    // 纯黑白图上 Otsu 会退化为 0（两峰间任意阈值等价、取到首个最大值），必须钳制，
    // 否则掩膜判据失效（去噪同理，三处共用此口径）。
    int thr = ClampI(OtsuThreshold(gray), 40, 240);
    // 收集暗像素（抽稀到 ~30 万以内）。
    std::vector<int> xs, ys;
    xs.reserve(1 << 16);
    ys.reserve(1 << 16);
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = &gray[static_cast<size_t>(y) * w];
        for (int x = 0; x < w; ++x)
            if (row[x] <= thr) {
                xs.push_back(x);
                ys.push_back(y);
            }
    }
    size_t n = xs.size();
    if (n < 200) return 0.0;
    size_t stride = 1;
    if (n > 300000) stride = (n + 299999) / 300000;
    auto score = [&](double deg) -> double {
        double t = std::tan(deg * 3.141592653589793 / 180.0);
        int span = h + static_cast<int>(std::fabs(t) * w) + 2;
        std::vector<int> hist(static_cast<size_t>(span), 0);
        int off = static_cast<int>(std::fabs(t) * w) + 1;
        for (size_t i = 0; i < n; i += stride) {
            int bin = static_cast<int>(std::lround(ys[i] - xs[i] * t)) + off;
            if (bin >= 0 && bin < span) hist[static_cast<size_t>(bin)]++;
        }
        double s = 0;
        for (int c : hist) s += static_cast<double>(c) * c;
        return s;
    };
    // 粗 -> 细两级搜索（Judy 2026-12-04 精度口径）：粗扫 0.25° 定位峰值区间，
    // 细扫在峰值 ±0.3° 内以 0.05° 步进，最后对峰值三点做抛物线插值取亚步进
    // 估计。验收精度 ≤0.1°（含 0.7° 小倾角夹具）。全程在缩小分析图上做，
    // 评分一次 O(暗像素数)，总计约 54 次评分，耗时在十毫秒量级（见测试回报）。
    double bestDeg = 0, bestScore = -1;
    for (double a = -5.0; a <= 5.001; a += 0.25) {
        double s = score(a);
        if (s > bestScore) {
            bestScore = s;
            bestDeg = a;
        }
    }
    double lo = std::max(-5.0, bestDeg - 0.3), hi = std::min(5.0, bestDeg + 0.3);
    int nSteps = static_cast<int>((hi - lo) / 0.05 + 0.5);
    std::vector<double> fa, fs;
    double fineBest = bestDeg, fineScore = bestScore;
    size_t fineIdx = 0;
    for (int i = 0; i <= nSteps; ++i) {
        double a = std::min(hi, lo + i * 0.05);
        double s = score(a);
        fa.push_back(a);
        fs.push_back(s);
        if (s > fineScore) {
            fineScore = s;
            fineBest = a;
            fineIdx = fa.size() - 1;
        }
    }
    double result = fineBest;
    if (fineIdx > 0 && fineIdx + 1 < fs.size()) {
        double denom = fs[fineIdx - 1] - 2 * fs[fineIdx] + fs[fineIdx + 1];
        if (denom < 0) { // 峰值附近开口向下才可插值
            double off = 0.5 * (fs[fineIdx - 1] - fs[fineIdx + 1]) / denom;
            off = std::max(-1.0, std::min(1.0, off));
            result = fineBest + off * 0.05;
        }
    }
    return std::max(-5.0, std::min(5.0, result));
}

int DetectSpineX(const std::vector<uint8_t>& gray, int w, int h) {
    if (w < 40 || h <= 0 || gray.size() != static_cast<size_t>(w) * h) return -1;
    std::vector<float> colMean(static_cast<size_t>(w), 0.0f);
    for (int x = 0; x < w; ++x) {
        long sum = 0;
        for (int y = 0; y < h; y += 2) sum += gray[static_cast<size_t>(y) * w + x];
        colMean[static_cast<size_t>(x)] = static_cast<float>(sum) / ((h + 1) / 2);
    }
    int r = std::max(2, w / 40);
    std::vector<float> sm(static_cast<size_t>(w));
    BoxBlurLine(colMean.data(), sm.data(), w, r);
    int x0 = static_cast<int>(w * 0.32), x1 = static_cast<int>(w * 0.68);
    float bestV = 1e30f;
    for (int x = x0; x <= x1; ++x)
        if (sm[static_cast<size_t>(x)] < bestV) bestV = sm[static_cast<size_t>(x)];
    // 最小值常是一段平台（阴影带宽 > 平滑窗时），取近最低平台的质心为中缝，
    // 否则会偏到平台左缘（实测 25px 带偏 13px）。
    double sumX = 0;
    int cntX = 0;
    for (int x = x0; x <= x1; ++x)
        if (sm[static_cast<size_t>(x)] <= bestV + 2.0f) {
            sumX += x;
            ++cntX;
        }
    if (cntX == 0) return -1;
    int bestX = static_cast<int>(sumX / cntX + 0.5);
    // 显著性：中缝须比两侧（0.2w / 0.8w 附近均值）明显更暗，否则视为无对开页。
    auto avgAt = [&](int cx) {
        double s = 0;
        int c = 0;
        for (int x = std::max(0, cx - r); x <= std::min(w - 1, cx + r); ++x) {
            s += sm[static_cast<size_t>(x)];
            ++c;
        }
        return c ? s / c : 255.0;
    };
    double side = std::min(avgAt(static_cast<int>(w * 0.18)), avgAt(static_cast<int>(w * 0.82)));
    if (side - bestV < 5.0) return -1;
    return bestX;
}

bool DetectContentBox(const std::vector<uint8_t>& gray, int w, int h, int& x, int& y, int& cw,
                      int& ch) {
    return DetectContentBoxR(gray, w, h, x, y, cw, ch, nullptr, nullptr, nullptr, nullptr);
}

bool DetectContentBoxR(const std::vector<uint8_t>& gray, int w, int h, int& x, int& y, int& cw,
                       int& ch, int* rx, int* ry, int* rw, int* rh) {
    if (w <= 0 || h <= 0 || gray.size() != static_cast<size_t>(w) * h) return false;
    // 1) 剥边框带：从四边向内走，整行/整列满足任一判据即视为边框/阴影
    //    带（v1.3.0 由单一硬黑判据扩为三档，覆盖拍照页的软阴影边）：
    //    硬黑：≥92% 像素 <60（扫描黑边、封面黑带）；
    //    软带：行均值 <120 且 10 分位 <100（桌面灰影、渐变阴影边）；
    //    纸面肩：全图纸面（90 分位）≥230 时，该行 90 分位 < 纸面−28
    //    （落在页面边缘的阴影肩；均匀灰纸整页纸面 <230 时此档不启用，
    //    不会误剥灰纸页）。上限每边 1/3（拍照黑带可宽于扫描黑边）。
    int paperAll = 255;
    {
        long hist[256] = {0};
        for (uint8_t g : gray) hist[g]++;
        long need = static_cast<long>(gray.size()) * 9 / 10, acc = 0;
        for (int i = 0; i < 256; ++i) {
            acc += hist[i];
            if (acc >= need) { paperAll = i; break; }
        }
    }
    auto lineIsBorder = [&](bool isRow, int idx) {
        long hist[256] = {0};
        long sum = 0;
        int n = isRow ? w : h;
        for (int i = 0; i < n; ++i) {
            uint8_t g = isRow ? gray[static_cast<size_t>(idx) * w + i]
                              : gray[static_cast<size_t>(i) * w + idx];
            hist[g]++;
            sum += g;
        }
        int dark = 0;
        for (int v = 0; v < 60; ++v) dark += static_cast<int>(hist[v]);
        if (dark * 100 >= n * 92) return true;                 // 硬黑
        if (sum / n < 120) {                                   // 软带（均值＋10 分位）
            long acc = 0;
            int p10 = 255;
            for (int i = 0; i < 256; ++i) {
                acc += hist[i];
                if (acc >= n / 10) { p10 = i; break; }
            }
            if (p10 < 100) return true;
        }
        if (paperAll >= 230) {                                // 纸面肩
            long acc = 0;
            int p90 = 255;
            for (int i = 0; i < 256; ++i) {
                acc += hist[i];
                if (acc >= n * 9 / 10) { p90 = i; break; }
            }
            if (p90 < paperAll - 28) return true;
        }
        return false;
    };
    int top = 0, bot = h - 1, lft = 0, rgt = w - 1;
    while (top < h / 3 && lineIsBorder(true, top)) ++top;
    while (bot > h - 1 - h / 3 && lineIsBorder(true, bot)) --bot;
    while (lft < w / 3 && lineIsBorder(false, lft)) ++lft;
    while (rgt > w - 1 - w / 3 && lineIsBorder(false, rgt)) --rgt;
    if (bot < top || rgt < lft) return false;
    if (rx) *rx = lft;
    if (ry) *ry = top;
    if (rw) *rw = rgt - lft + 1;
    if (rh) *rh = bot - top + 1;
    // 2) 剩余区域内 Otsu 定内容（暗于阈值）。
    std::vector<uint8_t> sub;
    sub.reserve(static_cast<size_t>(rgt - lft + 1) * (bot - top + 1));
    for (int yy = top; yy <= bot; ++yy)
        for (int xx = lft; xx <= rgt; ++xx) sub.push_back(gray[static_cast<size_t>(yy) * w + xx]);
    int thr = ClampI(OtsuThreshold(sub), 40, 235);
    int minX = w, minY = h, maxX = -1, maxY = -1;
    long cnt = 0;
    for (int yy = top; yy <= bot; ++yy) {
        const uint8_t* row = &gray[static_cast<size_t>(yy) * w];
        for (int xx = lft; xx <= rgt; ++xx) {
            if (row[xx] < thr) {
                if (xx < minX) minX = xx;
                if (xx > maxX) maxX = xx;
                if (yy < minY) minY = yy;
                if (yy > maxY) maxY = yy;
                ++cnt;
            }
        }
    }
    if (cnt == 0) return false;
    // 3) 抗噪收边（v1.3.0）：框边缘行/列的暗像素密度 <0.2% 时向内收
    // （孤立噪点/压缩伪影会把框拉到图边）；页码、页眉、图注、表格线
    // 等真实内容的行列密度远高于 0.2%，不会被收掉。
    auto colDarkN = [&](int xx, int y0, int y1) {
        int n = 0;
        for (int yy = y0; yy <= y1; ++yy)
            if (gray[static_cast<size_t>(yy) * w + xx] < thr) ++n;
        return n;
    };
    auto rowDarkN = [&](int yy, int x0, int x1) {
        const uint8_t* row = &gray[static_cast<size_t>(yy) * w];
        int n = 0;
        for (int xx = x0; xx <= x1; ++xx)
            if (row[xx] < thr) ++n;
        return n;
    };
    while (maxX > minX && colDarkN(maxX, minY, maxY) * 500 < (maxY - minY + 1)) --maxX;
    while (minX < maxX && colDarkN(minX, minY, maxY) * 500 < (maxY - minY + 1)) ++minX;
    while (maxY > minY && rowDarkN(maxY, minX, maxX) * 500 < (maxX - minX + 1)) --maxY;
    while (minY < maxY && rowDarkN(minY, minX, maxX) * 500 < (maxX - minX + 1)) ++minY;
    x = minX;
    y = minY;
    cw = maxX - minX + 1;
    ch = maxY - minY + 1;
    return true;
}

PageAnalysis AnalyzePage(const PixImage& img) {
    PageAnalysis a;
    if (img.Empty()) return a;
    a.valid = true;
    a.anaW = img.w;
    a.anaH = img.h;
    std::vector<uint8_t> gray;
    ToGray(img, gray);
    a.skewDeg = DetectSkewDeg(gray, img.w, img.h);
    int x = 0, y = 0, cw = 0, ch = 0;
    int rx = 0, ry = 0, rw = 0, rh = 0;
    if (DetectContentBoxR(gray, img.w, img.h, x, y, cw, ch, &rx, &ry, &rw, &rh)) {
        a.hasCrop = true;
        a.cropX = x;
        a.cropY = y;
        a.cropW = cw;
        a.cropH = ch;
        a.pageX = rx;
        a.pageY = ry;
        a.pageW = rw;
        a.pageH = rh;
    }
    a.spineX = DetectSpineX(gray, img.w, img.h);
    // 曲面展平位移场（v1.4.0 实验）：仅在内容框内估计；无内容框或无
    // 可靠文字行时 hasDewarp 保持 false（展平自动跳过）。
    if (a.hasCrop) {
        std::vector<float> grid;
        int gw = 0, gh = 0;
        float ma = 0.0f;
        if (DetectDewarpField(gray, img.w, img.h, x, y, cw, ch, grid, gw, gh, ma)) {
            a.hasDewarp = true;
            a.dwGrid = std::move(grid);
            a.dwGridW = gw;
            a.dwGridH = gh;
            a.dwMaxAmp = ma;
        }
    }
    return a;
}

// ---------- 曲面展平（v1.4.0 实验） ----------
// 路线（经典、可解释；离线原型逐页验证后移植，实验报告见
// hidden_files/smoke-dewarp/README.md）：内容框内连通域字形串行成
// 文字行 → 每行取字形底边点阵 → 鲁棒三次多项式拟合基线曲线、鲁棒
// 直线拟合作目标，差值即该行的曲率位移；再叠加宽窗平滑残差的二级
// 修正（捕捉多项式跟不上的近脊急弯，平页不启用以免追字形抖动）；
// 行间纵向插值成 64×85 全页位移场。度量与场同源（逐行 LF-RMS =
// 字形加权 (曲线−直线) 残差）。原型实测：合成弯曲页消除 84–94%；
// 真实双页展开（Zucker 公开样图）4 个半页 93/61/72/31%（合计 66%）；
// Judy 的 6 张拍照页本身近乎平整（弯曲信号低于字形抖动地板），场幅
// ≤2 分析像素——无可展平对象时场近乎为零，不伤原图。已知局限：纯
// 纵向场治不了透视缩短（最难的半页残差主要来自于此）；稀疏多栏、
// 表格页无可靠文字行 → 自动跳过。
namespace {

double DwMedian(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    size_t n = v.size();
    return (n % 2) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

// 加权最小二乘多项式拟合（自变量归一化 u∈[-1,1] 保条件数），
// 系数升幂序；xmid/xhalf 带出归一化参数供求值。
bool DwWlsPoly(const std::vector<double>& xs, const std::vector<double>& ys,
               const std::vector<double>& ws, int deg, std::vector<double>& coef, double& xmid,
               double& xhalf) {
    if (xs.size() < static_cast<size_t>(deg) + 1) return false;
    double mn = *std::min_element(xs.begin(), xs.end());
    double mx = *std::max_element(xs.begin(), xs.end());
    xmid = 0.5 * (mn + mx);
    xhalf = std::max(1.0, 0.5 * (mx - mn));
    int m = deg + 1;
    std::vector<std::vector<double>> A(m, std::vector<double>(m, 0.0));
    std::vector<double> b(m, 0.0);
    for (size_t i = 0; i < xs.size(); ++i) {
        double u = (xs[i] - xmid) / xhalf;
        double up[8] = {1.0};
        for (int k = 1; k < 2 * deg + 1; ++k) up[k] = up[k - 1] * u;
        for (int r = 0; r < m; ++r) {
            for (int c = 0; c < m; ++c) A[r][c] += ws[i] * up[r + c];
            b[r] += ws[i] * up[r] * ys[i];
        }
    }
    for (int col = 0; col < m; ++col) { // 高斯消元（部分主元）
        int piv = col;
        for (int r = col + 1; r < m; ++r)
            if (std::fabs(A[r][col]) > std::fabs(A[piv][col])) piv = r;
        if (std::fabs(A[piv][col]) < 1e-12) return false;
        if (piv != col) {
            std::swap(A[piv], A[col]);
            std::swap(b[piv], b[col]);
        }
        for (int r = col + 1; r < m; ++r) {
            double f = A[r][col] / A[col][col];
            for (int c = col; c < m; ++c) A[r][c] -= f * A[col][c];
            b[r] -= f * b[col];
        }
    }
    coef.assign(m, 0.0);
    for (int r = m - 1; r >= 0; --r) {
        double s = b[r];
        for (int c = r + 1; c < m; ++c) s -= A[r][c] * coef[c];
        coef[r] = s / A[r][r];
    }
    return true;
}

double DwEvalPoly(const std::vector<double>& coef, double x, double xmid, double xhalf) {
    double u = (x - xmid) / xhalf, v = 0.0, p = 1.0;
    for (double c : coef) {
        v += c * p;
        p *= u;
    }
    return v;
}

// 鲁棒拟合：IRLS 3 轮（权重 1/(1+(r/2.5σ)²)，σ 由残差 MAD 估计、
// 下限 0.30px，压字形底边抖动与离群字形对曲线的影响）。
bool DwRobustPoly(const std::vector<double>& xs, const std::vector<double>& ys, int deg,
                  std::vector<double>& coef, double& xmid, double& xhalf) {
    if (xs.size() < static_cast<size_t>(deg) + 2) return false;
    std::vector<double> w(xs.size(), 1.0);
    for (int it = 0; it < 3; ++it) {
        if (!DwWlsPoly(xs, ys, w, deg, coef, xmid, xhalf)) return false;
        std::vector<double> res(xs.size());
        for (size_t i = 0; i < xs.size(); ++i)
            res[i] = ys[i] - DwEvalPoly(coef, xs[i], xmid, xhalf);
        double med = DwMedian(res);
        std::vector<double> dev(res.size());
        for (size_t i = 0; i < res.size(); ++i) dev[i] = std::fabs(res[i] - med);
        double sigma = std::max(0.30, 1.4826 * DwMedian(dev));
        for (size_t i = 0; i < res.size(); ++i) {
            double t = res[i] / (2.5 * sigma);
            w[i] = 1.0 / (1.0 + t * t);
        }
    }
    return DwWlsPoly(xs, ys, w, deg, coef, xmid, xhalf);
}

// 一维线性插值（端点钳制）。
double DwInterp(const std::vector<double>& xs, const std::vector<double>& ys, double x) {
    if (xs.empty()) return 0.0;
    if (x <= xs.front()) return ys.front();
    if (x >= xs.back()) return ys.back();
    size_t lo = 0, hi = xs.size() - 1;
    while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if (xs[mid] <= x) lo = mid;
        else hi = mid;
    }
    double t = (x - xs[lo]) / std::max(1e-9, xs[hi] - xs[lo]);
    return ys[lo] + t * (ys[hi] - ys[lo]);
}

// 滑动中值（半宽 k，边缘截断窗口取中值）。
std::vector<double> DwMedFilt(const std::vector<double>& v, int k) {
    std::vector<double> out(v.size());
    for (size_t i = 0; i < v.size(); ++i) {
        size_t a = i > static_cast<size_t>(k) ? i - static_cast<size_t>(k) : 0;
        size_t b = std::min(v.size(), i + static_cast<size_t>(k) + 1);
        out[i] = DwMedian(std::vector<double>(v.begin() + static_cast<long>(a),
                                              v.begin() + static_cast<long>(b)));
    }
    return out;
}

// 滑动均值（半宽 k，边缘复制）。注意不能用零填充：基线平滑作用于
// 绝对 y 坐标（~千像素量级），零填充会把行两端样本拉向 0、伪造出
// 数百像素的假弯曲；残差平滑虽近零中心，统一用边缘复制口径。
std::vector<double> DwMeanFilt(const std::vector<double>& v, int k) {
    int n = static_cast<int>(v.size()), win = 2 * k + 1;
    std::vector<double> out(v.size(), 0.0);
    for (int i = 0; i < n; ++i) {
        double s = 0.0;
        for (int j = i - k; j <= i + k; ++j) {
            int jj = j < 0 ? 0 : (j >= n ? n - 1 : j);
            s += v[static_cast<size_t>(jj)];
        }
        out[static_cast<size_t>(i)] = s / win;
    }
    return out;
}

} // namespace

bool DetectDewarpField(const std::vector<uint8_t>& gray, int w, int h, int bx, int by, int bw,
                       int bh, std::vector<float>& grid, int& gw, int& gh, float& maxAmp) {
    grid.clear();
    gw = gh = 0;
    maxAmp = 0.0f;
    if (w <= 0 || h <= 0 || gray.size() != static_cast<size_t>(w) * h || bw < 50 || bh < 50)
        return false;
    bx = ClampI(bx, 0, w - 1);
    by = ClampI(by, 0, h - 1);
    bw = ClampI(bw, 1, w - bx);
    bh = ClampI(bh, 1, h - by);
    // 阈值与内容框同口径（框内 Otsu，钳 40..235，暗于阈值为墨）。
    std::vector<uint8_t> sub;
    sub.reserve(static_cast<size_t>(bw) * bh);
    for (int y = 0; y < bh; ++y)
        for (int x = 0; x < bw; ++x)
            sub.push_back(gray[static_cast<size_t>(by + y) * w + (bx + x)]);
    int thr = ClampI(OtsuThreshold(sub), 40, 235);
    // 1) 连通域（8 连通洪泛，同 Despeckle）：只记外接框与面积。
    struct CC {
        int x0, y0, x1, y1, area;
    };
    std::vector<CC> ccs;
    std::vector<uint8_t> seen(static_cast<size_t>(bw) * bh, 0);
    std::vector<int> stack;
    const int dx8[8] = {1, -1, 0, 0, 1, 1, -1, -1};
    const int dy8[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    for (int y0 = 0; y0 < bh; ++y0) {
        for (int x0 = 0; x0 < bw; ++x0) {
            size_t start = static_cast<size_t>(y0) * bw + x0;
            if (seen[start] || sub[start] >= thr) continue;
            CC cc{x0, y0, x0, y0, 0};
            stack.clear();
            stack.push_back(static_cast<int>(start));
            seen[start] = 1;
            while (!stack.empty()) {
                int cur = stack.back();
                stack.pop_back();
                ++cc.area;
                int cxp = cur % bw, cyp = cur / bw;
                cc.x0 = std::min(cc.x0, cxp);
                cc.x1 = std::max(cc.x1, cxp);
                cc.y0 = std::min(cc.y0, cyp);
                cc.y1 = std::max(cc.y1, cyp);
                for (int d = 0; d < 8; ++d) {
                    int nx = cxp + dx8[d], ny = cyp + dy8[d];
                    if (nx < 0 || ny < 0 || nx >= bw || ny >= bh) continue;
                    size_t ni = static_cast<size_t>(ny) * bw + nx;
                    if (seen[ni] || sub[ni] >= thr) continue;
                    seen[ni] = 1;
                    stack.push_back(static_cast<int>(ni));
                }
            }
            int ccw = cc.x1 - cc.x0 + 1, cch = cc.y1 - cc.y0 + 1;
            if (cc.area >= 4 && cch >= 3 && cch <= 90 && ccw <= 200) ccs.push_back(cc);
        }
    }
    if (ccs.size() < 10) return false;
    // 2) 字形高 hg：高度 5..60 的连通域中位数（无则全体中位数）。
    std::vector<double> hs;
    for (const CC& c : ccs) {
        int cch = c.y1 - c.y0 + 1;
        if (cch >= 5 && cch <= 60) hs.push_back(cch);
    }
    if (hs.empty())
        for (const CC& c : ccs) hs.push_back(c.y1 - c.y0 + 1);
    double hg = DwMedian(hs);
    if (hg < 3.0) return false;
    struct Glyph {
        double cx, by, hh;
    };
    std::vector<Glyph> gl;
    for (const CC& c : ccs) {
        double cch = c.y1 - c.y0 + 1, ccw = c.x1 - c.x0 + 1;
        if (cch >= 0.45 * hg && cch <= 2.3 * hg && ccw <= 3.0 * hg &&
            c.area <= 4.0 * hg * hg)
            gl.push_back({bx + 0.5 * (c.x0 + c.x1), static_cast<double>(by + c.y1), cch});
    }
    if (gl.size() < 10) return false;
    // 3) 串行（并查集）：按 cx 排序，近邻（横距 ≤3.2hg、基线差
    // ≤0.55hg、中心差 ≤0.8hg）合并为同一文字行。
    std::sort(gl.begin(), gl.end(),
              [](const Glyph& a, const Glyph& b) { return a.cx < b.cx; });
    int n = static_cast<int>(gl.size());
    std::vector<int> parent(static_cast<size_t>(n));
    std::iota(parent.begin(), parent.end(), 0);
    std::function<int(int)> find = [&](int i) -> int {
        int r = i;
        while (parent[static_cast<size_t>(r)] != r) r = parent[static_cast<size_t>(r)];
        while (parent[static_cast<size_t>(i)] != r) {
            int nx2 = parent[static_cast<size_t>(i)];
            parent[static_cast<size_t>(i)] = r;
            i = nx2;
        }
        return r;
    };
    for (int i = 0; i < n; ++i) {
        for (int j = i + 1; j < n; ++j) {
            double dx = gl[static_cast<size_t>(j)].cx - gl[static_cast<size_t>(i)].cx;
            if (dx > 3.2 * hg) break;
            if (dx <= 0) continue;
            if (std::fabs(gl[static_cast<size_t>(j)].by - gl[static_cast<size_t>(i)].by) <=
                    0.55 * hg &&
                std::fabs((gl[static_cast<size_t>(j)].by - gl[static_cast<size_t>(j)].hh / 2) -
                          (gl[static_cast<size_t>(i)].by - gl[static_cast<size_t>(i)].hh / 2)) <=
                    0.8 * hg) {
                int ri = find(i), rj = find(j);
                if (ri != rj) parent[static_cast<size_t>(ri)] = rj;
            }
        }
    }
    std::map<int, std::vector<int>> groups;
    for (int i = 0; i < n; ++i) groups[find(i)].push_back(i);
    // 4) 逐行：模态高过滤（剔除降部/高大杂件）→ 平滑基线直线门 →
    // 鲁棒拟合（曲线−直线）→ 33 点位移剖面（必要时叠二级残差修正）。
    struct DwLine {
        double yc;
        std::vector<double> dxq, dyq;
        double amp;
    };
    std::vector<DwLine> lines;
    const int NQ = 33;
    for (auto& kv : groups) {
        std::vector<int>& idx = kv.second;
        if (idx.size() < 10) continue;
        double mnx = 1e18, mxx = -1e18;
        std::vector<double> ghs;
        for (int i : idx) {
            mnx = std::min(mnx, gl[static_cast<size_t>(i)].cx);
            mxx = std::max(mxx, gl[static_cast<size_t>(i)].cx);
            ghs.push_back(gl[static_cast<size_t>(i)].hh);
        }
        if (mxx - mnx < 0.33 * bw) continue; // 行太短（栏内碎行/图注）不作数
        double hmed = DwMedian(ghs);
        std::vector<int> keep;
        for (int i : idx)
            if (gl[static_cast<size_t>(i)].hh >= 0.68 * hmed &&
                gl[static_cast<size_t>(i)].hh <= 1.35 * hmed)
                keep.push_back(i);
        if (keep.size() >= 8) idx = keep;
        std::sort(idx.begin(), idx.end(),
                  [&](int a, int b) { return gl[static_cast<size_t>(a)].cx < gl[static_cast<size_t>(b)].cx; });
        std::vector<double> xs, ys;
        for (int i : idx) {
            xs.push_back(gl[static_cast<size_t>(i)].cx);
            ys.push_back(gl[static_cast<size_t>(i)].by);
        }
        std::vector<double> sm = DwMeanFilt(DwMedFilt(ys, 2), 2);
        std::vector<double> lc;
        double lm = 0, lh = 1;
        if (!DwWlsPoly(xs, sm, std::vector<double>(xs.size(), 1.0), 1, lc, lm, lh)) continue;
        double ss = 0;
        for (size_t i = 0; i < xs.size(); ++i) {
            double d = sm[i] - DwEvalPoly(lc, xs[i], lm, lh);
            ss += d * d;
        }
        if (std::sqrt(ss / xs.size()) > 0.45 * hg) continue; // 断链/杂行
        std::vector<double> c3, cl;
        double m3 = 0, h3 = 1, ml = 0, hl = 1;
        if (!DwRobustPoly(xs, ys, 3, c3, m3, h3)) continue;
        if (!DwRobustPoly(xs, ys, 1, cl, ml, hl)) continue;
        std::vector<double> dxq(NQ), dyq(NQ);
        double amp = 0;
        for (int q = 0; q < NQ; ++q) {
            double x = mnx + (mxx - mnx) * q / (NQ - 1);
            dxq[static_cast<size_t>(q)] = x;
            dyq[static_cast<size_t>(q)] =
                DwEvalPoly(c3, x, m3, h3) - DwEvalPoly(cl, x, ml, hl);
            amp = std::max(amp, std::fabs(dyq[static_cast<size_t>(q)]));
        }
        // 二级残差修正：宽窗平滑的（平滑基线 − 多项式曲线）残差捕捉
        // 近脊急弯等高阶形状；仅当多项式幅值或残差幅值任一 ≥2.5px
        // 时叠加——平页上残差只是字形抖动，不启用免得越展越弯。
        std::vector<double> resid(xs.size());
        for (size_t i = 0; i < xs.size(); ++i)
            resid[i] = sm[i] - DwEvalPoly(c3, xs[i], m3, h3);
        std::vector<double> rsm = DwMeanFilt(DwMedFilt(resid, 5), 5);
        std::vector<double> rq(NQ);
        double ampRes = 0;
        for (int q = 0; q < NQ; ++q) {
            rq[static_cast<size_t>(q)] = DwInterp(xs, rsm, dxq[static_cast<size_t>(q)]);
            ampRes = std::max(ampRes, std::fabs(rq[static_cast<size_t>(q)]));
        }
        if (amp >= 2.5 || ampRes >= 2.5) {
            amp = 0;
            for (int q = 0; q < NQ; ++q) {
                dyq[static_cast<size_t>(q)] += rq[static_cast<size_t>(q)];
                amp = std::max(amp, std::fabs(dyq[static_cast<size_t>(q)]));
            }
        }
        double yc = 0;
        for (size_t i = 0; i < xs.size(); ++i) yc += DwEvalPoly(cl, xs[i], ml, hl);
        yc /= static_cast<double>(xs.size());
        lines.push_back({yc, dxq, dyq, amp});
    }
    // 5) 有效行（幅值 ≥0.5px）≥3 条才建场；行剖面在 64 个横向采样点
    // 上求值并钳到 ±3% 页高，纵向按行中心插值成 64×85 网格。
    std::vector<DwLine> act;
    for (const DwLine& L : lines)
        if (L.amp >= 0.5) act.push_back(L);
    if (act.size() < 3) return false;
    std::sort(act.begin(), act.end(),
              [](const DwLine& a, const DwLine& b) { return a.yc < b.yc; });
    gw = 64;
    gh = 85;
    grid.assign(static_cast<size_t>(gw) * gh, 0.0f);
    double maxDelta = 0.03 * h;
    std::vector<std::vector<double>> prof(act.size(), std::vector<double>(static_cast<size_t>(gw)));
    for (size_t li = 0; li < act.size(); ++li)
        for (int i = 0; i < gw; ++i) {
            double x = (w - 1.0) * i / (gw - 1);
            double v = DwInterp(act[li].dxq, act[li].dyq, x);
            prof[li][static_cast<size_t>(i)] =
                v < -maxDelta ? -maxDelta : (v > maxDelta ? maxDelta : v);
        }
    float ma = 0.0f;
    for (int j = 0; j < gh; ++j) {
        double y = (h - 1.0) * j / (gh - 1);
        for (int i = 0; i < gw; ++i) {
            double v;
            if (y <= act.front().yc) v = prof.front()[static_cast<size_t>(i)];
            else if (y >= act.back().yc) v = prof.back()[static_cast<size_t>(i)];
            else {
                size_t li = 0;
                while (li + 1 < act.size() && act[li + 1].yc < y) ++li;
                double t = (y - act[li].yc) / std::max(1e-9, act[li + 1].yc - act[li].yc);
                v = prof[li][static_cast<size_t>(i)] +
                    t * (prof[li + 1][static_cast<size_t>(i)] - prof[li][static_cast<size_t>(i)]);
            }
            grid[static_cast<size_t>(j) * gw + i] = static_cast<float>(v);
            ma = std::max(ma, static_cast<float>(std::fabs(v)));
        }
    }
    maxAmp = ma;
    return true;
}

void DewarpImage(PixImage& img, const PageAnalysis& ana, int strengthPct) {
    if (img.Empty() || img.w < 2 || img.h < 2 || !ana.hasDewarp || ana.dwGridW < 2 ||
        ana.dwGridH < 2 ||
        ana.dwGrid.size() != static_cast<size_t>(ana.dwGridW) * ana.dwGridH || ana.anaH <= 0)
        return;
    int s = ClampI(strengthPct, 0, 100);
    if (s <= 0) return;
    const int gw = ana.dwGridW, gh = ana.dwGridH;
    double scaleY = static_cast<double>(img.h) / ana.anaH * (s / 100.0);
    PixImage src = img;
    for (int y = 0; y < img.h; ++y) {
        double gy = static_cast<double>(y) * (gh - 1) / (img.h - 1);
        int gy0 = static_cast<int>(std::floor(gy));
        gy0 = ClampI(gy0, 0, gh - 2);
        double fy = gy - gy0;
        for (int x = 0; x < img.w; ++x) {
            double gx = static_cast<double>(x) * (gw - 1) / (img.w - 1);
            int gx0 = static_cast<int>(std::floor(gx));
            gx0 = ClampI(gx0, 0, gw - 2);
            double fx = gx - gx0;
            const float* g = &ana.dwGrid[static_cast<size_t>(gy0) * gw + gx0];
            double d = g[0] * (1 - fx) * (1 - fy) + g[1] * fx * (1 - fy) +
                       g[gw] * (1 - fx) * fy + g[gw + 1] * fx * fy;
            double sy = y + d * scaleY;
            sy = sy < 0 ? 0 : (sy > img.h - 1 ? img.h - 1 : sy);
            int sy0 = static_cast<int>(std::floor(sy));
            sy0 = ClampI(sy0, 0, img.h - 2);
            double fy2 = sy - sy0;
            const uint32_t* r0 = &src.px[static_cast<size_t>(sy0) * img.w + x];
            const uint32_t* r1 = &src.px[static_cast<size_t>(sy0 + 1) * img.w + x];
            uint32_t out = 0;
            for (int ch = 0; ch < 4; ++ch) {
                int sh = ch * 8;
                double v = ((r0[0] >> sh) & 0xFF) * (1 - fy2) + ((r1[0] >> sh) & 0xFF) * fy2;
                out |= static_cast<uint32_t>(v + 0.5) << sh;
            }
            img.px[static_cast<size_t>(y) * img.w + x] = out;
        }
    }
}

// ---------- 单项操作 ----------

void IllumCorrect(PixImage& img, int strengthPct) {
    if (img.Empty() || strengthPct <= 0) return;
    int s = ClampI(strengthPct, 0, 100);
    // 背景面在缩小灰度上估计（网格节点 = 大窗 75 分位），双线性插值回
    // 全图。v1.3.0 起节点由窗口均值改为 75 分位：均值会被窗口内的文字
    // 密度拖低（密排页的背景面被系统性低估、增益不足），75 分位在墨
    // 覆盖 ≤25% 时恰为纸面电平；取 75 而非 90 是因为平滑梯度（晕影/
    // 中缝坡面）上高分位会把窗口亮侧误作本地纸面、低估增益——75 分位
    // 的梯度偏差只有约半个窗口坡度差，可接受。真正暗的纸面照样登记
    // 为暗、被增益抬起。
    PixImage small = DownscaleTo(img, 800);
    std::vector<uint8_t> sg;
    ToGray(small, sg);
    const int gw = 16, gh = 16;
    std::vector<float> grid(static_cast<size_t>(gw) * gh, 255.0f);
    auto winPct = [&](int cx, int cy, int r) -> double {
        int x0 = std::max(0, cx - r), x1 = std::min(small.w, cx + r);
        int y0 = std::max(0, cy - r), y1 = std::min(small.h, cy + r);
        if (x1 <= x0 || y1 <= y0) return 255.0;
        long hist[256] = {0};
        for (int yy = y0; yy < y1; ++yy) {
            const uint8_t* row = &sg[static_cast<size_t>(yy) * small.w];
            for (int xx = x0; xx < x1; ++xx) hist[row[xx]]++;
        }
        long total = static_cast<long>(x1 - x0) * (y1 - y0);
        long need = static_cast<long>(total * 0.75);
        long acc = 0;
        for (int i = 0; i < 256; ++i) {
            acc += hist[i];
            if (acc >= need) return i;
        }
        return 255.0;
    };
    int winR = std::max(8, small.w / 8);
    for (int gy = 0; gy < gh; ++gy) {
        for (int gx = 0; gx < gw; ++gx) {
            int cx = static_cast<int>((gx + 0.5) * small.w / gw);
            int cy = static_cast<int>((gy + 0.5) * small.h / gh);
            grid[static_cast<size_t>(gy) * gw + gx] = static_cast<float>(winPct(cx, cy, winR));
        }
    }
    // 目标电平取网格 90 分位（≈干净纸面电平），不用均值：均值会被文字/边框
    // 拉低且旧实现上限钳 250，纯白页会被整体拉灰（冒烟实测中位 255→250）。
    // 分位只定绝对电平，不改变相除去渐变的相对关系。
    std::vector<float> sorted = grid;
    std::sort(sorted.begin(), sorted.end());
    double target = std::clamp(
        static_cast<double>(sorted[static_cast<size_t>((gw * gh - 1) * 0.9)]), 90.0, 255.0);
    double fs = s / 100.0;
    for (int yy = 0; yy < img.h; ++yy) {
        double vPos = (static_cast<double>(yy) + 0.5) * gh / img.h - 0.5;
        int gy0 = ClampI(static_cast<int>(std::floor(vPos)), 0, gh - 1);
        int gy1 = std::min(gy0 + 1, gh - 1);
        double fy = ClampI(static_cast<int>((vPos - std::floor(vPos)) * 1000), 0, 1000) / 1000.0;
        uint32_t* row = &img.px[static_cast<size_t>(yy) * img.w];
        for (int xx = 0; xx < img.w; ++xx) {
            double uPos = (static_cast<double>(xx) + 0.5) * gw / img.w - 0.5;
            int gx0 = ClampI(static_cast<int>(std::floor(uPos)), 0, gw - 1);
            int gx1 = std::min(gx0 + 1, gw - 1);
            double fx = uPos - std::floor(uPos);
            if (fx < 0) fx = 0;
            if (fx > 1) fx = 1;
            double bg = grid[static_cast<size_t>(gy0) * gw + gx0] * (1 - fx) * (1 - fy) +
                        grid[static_cast<size_t>(gy0) * gw + gx1] * fx * (1 - fy) +
                        grid[static_cast<size_t>(gy1) * gw + gx0] * (1 - fx) * fy +
                        grid[static_cast<size_t>(gy1) * gw + gx1] * fx * fy;
            double gain = target / std::max(bg, 24.0);
            double f = 1.0 + (gain - 1.0) * fs;
            uint32_t c = row[xx];
            int r = ClampU8(static_cast<int>(((c >> 16) & 0xFF) * f + 0.5));
            int g = ClampU8(static_cast<int>(((c >> 8) & 0xFF) * f + 0.5));
            int b = ClampU8(static_cast<int>((c & 0xFF) * f + 0.5));
            row[xx] = (c & 0xFF000000u) | (static_cast<uint32_t>(r) << 16) |
                      (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
        }
    }
    // 中缝/边缘暗带专项（v1.3.0）：网格只有 16×16，中缝暗带常窄于一格、
    // 被网格插值摊薄。补一维剖面通道：逐列/逐行取纸面电平（85 分位，
    // 一列里纸面占多数时即为纸面）→ 大半径平滑 → 以全页剖面中位数为
    // 纸面基准，暗带列/行获得 [1, 1.7] 的提亮增益（只提暗、不压亮），
    // 与网格增益同口径按强度混合。剖面必须在网格校正之后按残差计算
    // （对校正后的图重新取小图）：两通道都冲着绝对电平去会重复提亮
    // 大梯度页的暗侧（实测回归）。
    {
        small = DownscaleTo(img, 800);
        ToGray(small, sg);
        auto linePct = [&](const std::vector<uint8_t>& plane, int w, int h, bool cols,
                           double q) {
            int n = cols ? w : h, m = cols ? h : w;
            std::vector<float> prof(static_cast<size_t>(n), 255.0f);
            long hist[256];
            for (int i = 0; i < n; ++i) {
                std::memset(hist, 0, sizeof(hist));
                for (int j = 0; j < m; ++j)
                    hist[plane[cols ? static_cast<size_t>(j) * w + i
                                    : static_cast<size_t>(i) * w + j]]++;
                long need = static_cast<long>(m * q);
                long acc = 0;
                int lvl = 255;
                for (int v = 0; v < 256; ++v) {
                    acc += hist[v];
                    if (acc >= need) { lvl = v; break; }
                }
                prof[static_cast<size_t>(i)] = static_cast<float>(lvl);
            }
            return prof;
        };
        std::vector<float> colP = linePct(sg, small.w, small.h, true, 0.85);
        std::vector<float> rowP = linePct(sg, small.w, small.h, false, 0.85);
        auto medianOf = [](std::vector<float> v) {
            std::sort(v.begin(), v.end());
            return v.empty() ? 255.0f : v[v.size() / 2];
        };
        float colRef = medianOf(colP), rowRef = medianOf(rowP);
        auto gainAt = [](const std::vector<float>& prof, float ref, int idx) {
            float p = prof[static_cast<size_t>(ClampI(idx, 0, static_cast<int>(prof.size()) - 1))];
            double g = static_cast<double>(ref) / std::max(static_cast<double>(p), 40.0);
            return std::clamp(g, 1.0, 1.7);
        };
        // 平滑剖面（盒半径 ≈ 页宽 1/14），去掉逐行/列取分位的小台阶。
        std::vector<float> colSm(colP.size()), rowSm(rowP.size());
        BoxBlurLine(colP.data(), colSm.data(), static_cast<int>(colP.size()),
                    std::max(4, small.w / 14));
        BoxBlurLine(rowP.data(), rowSm.data(), static_cast<int>(rowP.size()),
                    std::max(4, small.h / 14));
        double fs2 = s / 100.0;
        for (int yy = 0; yy < img.h; ++yy) {
            int sy = ClampI(static_cast<int>((yy + 0.5) * small.h / img.h), 0, small.h - 1);
            double gr = gainAt(rowSm, rowRef, sy);
            uint32_t* row = &img.px[static_cast<size_t>(yy) * img.w];
            for (int xx = 0; xx < img.w; ++xx) {
                int sx = ClampI(static_cast<int>((xx + 0.5) * small.w / img.w), 0, small.w - 1);
                double g = gainAt(colSm, colRef, sx) * gr;
                if (g <= 1.001) continue;
                double f = 1.0 + (g - 1.0) * fs2;
                uint32_t c = row[xx];
                int r8 = ClampU8(static_cast<int>(((c >> 16) & 0xFF) * f + 0.5));
                int g8 = ClampU8(static_cast<int>(((c >> 8) & 0xFF) * f + 0.5));
                int b8 = ClampU8(static_cast<int>((c & 0xFF) * f + 0.5));
                row[xx] = (c & 0xFF000000u) | (static_cast<uint32_t>(r8) << 16) |
                          (static_cast<uint32_t>(g8) << 8) | static_cast<uint32_t>(b8);
            }
        }
    }
}

void ApplyBcg(PixImage& img, int brightness, int contrast, int gamma100) {
    if (img.Empty()) return;
    double k = (100.0 + ClampI(contrast, -100, 100)) / 100.0;
    double add = ClampI(brightness, -100, 100) * 255.0 / 100.0;
    double gamma = ClampI(gamma100, 20, 300) / 100.0;
    uint8_t lut[256];
    for (int i = 0; i < 256; ++i) {
        double v = i + add;
        v = (v - 128.0) * k + 128.0;
        v = ClampI(static_cast<int>(v + 0.5), 0, 255);
        double g = 255.0 * std::pow(v / 255.0, 1.0 / gamma);
        lut[i] = ClampU8(static_cast<int>(g + 0.5));
    }
    for (uint32_t& c : img.px) {
        c = (c & 0xFF000000u) | (static_cast<uint32_t>(lut[(c >> 16) & 0xFF]) << 16) |
            (static_cast<uint32_t>(lut[(c >> 8) & 0xFF]) << 8) |
            static_cast<uint32_t>(lut[c & 0xFF]);
    }
}

void Despeckle(PixImage& img, int maxArea) {
    if (img.Empty() || maxArea <= 0) return;
    std::vector<uint8_t> gray;
    ToGray(img, gray);
    int thr = ClampI(OtsuThreshold(gray), 40, 240); // 钳制理由见 DetectSkewDeg
    const int w = img.w, h = img.h;
    std::vector<uint8_t> seen(static_cast<size_t>(w) * h, 0);
    std::vector<int> stack, comp;
    const int dx8[8] = {1, -1, 0, 0, 1, 1, -1, -1};
    const int dy8[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    for (int y0 = 0; y0 < h; ++y0) {
        for (int x0 = 0; x0 < w; ++x0) {
            size_t start = static_cast<size_t>(y0) * w + x0;
            if (seen[start] || gray[start] >= thr) continue;
            comp.clear();
            stack.clear();
            stack.push_back(static_cast<int>(start));
            seen[start] = 1;
            int minX = x0, maxX = x0, minY = y0, maxY = y0;
            while (!stack.empty()) {
                int cur = stack.back();
                stack.pop_back();
                comp.push_back(cur);
                int cxp = cur % w, cyp = cur / w;
                if (cxp < minX) minX = cxp;
                if (cxp > maxX) maxX = cxp;
                if (cyp < minY) minY = cyp;
                if (cyp > maxY) maxY = cyp;
                for (int d = 0; d < 8; ++d) {
                    int nx = cxp + dx8[d], ny = cyp + dy8[d];
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                    size_t ni = static_cast<size_t>(ny) * w + nx;
                    if (seen[ni] || gray[ni] >= thr) continue;
                    seen[ni] = 1;
                    stack.push_back(static_cast<int>(ni));
                }
            }
            if (static_cast<int>(comp.size()) > maxArea) continue;
            // 填充色 = 连通域外接框外一圈非本域像素的均值（近似局部纸色）。
            long sr = 0, sg = 0, sb = 0, n = 0;
            for (int yy = std::max(0, minY - 1); yy <= std::min(h - 1, maxY + 1); ++yy) {
                for (int xx = std::max(0, minX - 1); xx <= std::min(w - 1, maxX + 1); ++xx) {
                    size_t ii = static_cast<size_t>(yy) * w + xx;
                    if (gray[ii] >= thr) {
                        uint32_t c = img.px[ii];
                        sr += (c >> 16) & 0xFF;
                        sg += (c >> 8) & 0xFF;
                        sb += c & 0xFF;
                        ++n;
                    }
                }
            }
            uint32_t fill = MakeRGB(255, 255, 255);
            if (n > 0)
                fill = MakeRGB(static_cast<int>(sr / n), static_cast<int>(sg / n),
                               static_cast<int>(sb / n));
            for (int idx : comp) {
                uint32_t old = img.px[static_cast<size_t>(idx)];
                img.px[static_cast<size_t>(idx)] = (old & 0xFF000000u) | (fill & 0x00FFFFFFu);
            }
        }
    }
}

void SharpenUsm(PixImage& img, int amountPct, int radius) {
    if (img.Empty() || amountPct <= 0) return;
    std::vector<uint8_t> gray;
    ToGray(img, gray);
    std::vector<float> blur;
    BoxBlurGray(gray, blur, img.w, img.h, ClampI(radius, 1, 12));
    // 三遍盒模糊近似高斯（单遍盒边带太硬）。
    std::vector<uint8_t> b8(blur.size());
    for (size_t i = 0; i < blur.size(); ++i) b8[i] = ClampU8(static_cast<int>(blur[i] + 0.5f));
    BoxBlurGray(b8, blur, img.w, img.h, ClampI(radius, 1, 12));
    for (size_t i = 0; i < blur.size(); ++i) b8[i] = ClampU8(static_cast<int>(blur[i] + 0.5f));
    BoxBlurGray(b8, blur, img.w, img.h, ClampI(radius, 1, 12));
    double amt = ClampI(amountPct, 0, 200) / 100.0;
    for (size_t i = 0; i < img.px.size(); ++i) {
        int delta = static_cast<int>((gray[i] - blur[i]) * amt);
        if (delta == 0) continue;
        uint32_t c = img.px[i];
        int r = ClampU8(static_cast<int>((c >> 16) & 0xFF) + delta);
        int g = ClampU8(static_cast<int>((c >> 8) & 0xFF) + delta);
        int b = ClampU8(static_cast<int>(c & 0xFF) + delta);
        img.px[i] = (c & 0xFF000000u) | (static_cast<uint32_t>(r) << 16) |
                    (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
    }
}

void SharpenGuided(PixImage& img, int amountPct, int radius) {
    if (img.Empty() || amountPct <= 0) return;
    const int w = img.w, h = img.h;
    const size_t n = static_cast<size_t>(w) * h;
    std::vector<float> L(n);
    for (size_t i = 0; i < n; ++i) L[i] = GrayOf(img.px[i]);
    int rFine = ClampI(radius, 1, 6);
    int rMid = rFine * 3 + 2; // 中带半径（笔画尺度）：细带 2 -> 8
    const double eps = 300.0; // 引导滤波正则（亮度^2 量级）：纸面纹理方差远小于此，笔画边缘远大于
    // 细带 = L - 引导基底（边缘保持，细节只在非边缘区分离，光晕源头掐断）；
    // 中带 = 高斯拉普拉斯带通（blurFine - blurMid，真带通）——两个引导基底
    // 之差不是带通（大半径基底在边缘处同样贴合原图，中带会与细带反号相抵，
    // 实测 S 形边不陡），故按调研方：最细一层用引导基底，其余走金字塔。
    std::vector<float> baseFine;
    GuidedBase(L, baseFine, w, h, rFine, eps);
    std::vector<float> blurF, blurM, tmp;
    BoxBlurFloat(L, tmp, w, h, rFine);
    BoxBlurFloat(tmp, blurF, w, h, rFine);
    BoxBlurFloat(blurF, tmp, w, h, rFine);
    blurF.swap(tmp);
    BoxBlurFloat(L, tmp, w, h, rMid);
    BoxBlurFloat(tmp, blurM, w, h, rMid);
    BoxBlurFloat(blurM, tmp, w, h, rMid);
    blurM.swap(tmp);
    std::vector<float> mn, mx;
    LocalMinMax(L, mn, mx, w, h, rMid);
    double amt = ClampI(amountPct, 0, 200) / 100.0;
    double kFine = amt * 0.75; // 细带（噪点/纸纹所在）增益低
    double kMid = amt * 1.15;  // 中带（笔画边缘所在）增益高（调研口径：中频 > 高频）
    const double tauFine = 3.0, tauMid = 2.0; // coring 阈值（亮度单位）
    for (size_t i = 0; i < n; ++i) {
        double dFine = SoftCore(static_cast<double>(L[i]) - baseFine[i], tauFine);
        double dMid = SoftCore(static_cast<double>(blurF[i]) - blurM[i], tauMid);
        double out = L[i] + kFine * dFine + kMid * dMid;
        // 钳制到局部 min/max：构造上不产生过冲 → 无亮/暗光晕。
        if (out < mn[i]) out = mn[i];
        if (out > mx[i]) out = mx[i];
        int delta = static_cast<int>(out - L[i] + (out >= L[i] ? 0.5 : -0.5));
        if (delta == 0) continue;
        uint32_t c = img.px[i];
        int r = ClampU8(static_cast<int>((c >> 16) & 0xFF) + delta);
        int g = ClampU8(static_cast<int>((c >> 8) & 0xFF) + delta);
        int b = ClampU8(static_cast<int>(c & 0xFF) + delta);
        img.px[i] = (c & 0xFF000000u) | (static_cast<uint32_t>(r) << 16) |
                    (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
    }
}

void ApplyClahe(PixImage& img, double clipLimit) {
    if (img.Empty()) return;
    const int w = img.w, h = img.h;
    std::vector<uint8_t> gray;
    ToGray(img, gray);
    double clip = std::clamp(clipLimit, 1.5, 2.5);
    // 大分块（目标 ~384px 一块）：块内统计稳定，块间双线性插值消边界。
    int ntx = std::max(1, (w + 383) / 384);
    int nty = std::max(1, (h + 383) / 384);
    std::vector<std::array<uint8_t, 256>> maps(static_cast<size_t>(ntx) * nty);
    for (int ty = 0; ty < nty; ++ty) {
        int y0 = ty * h / nty, y1 = (ty + 1) * h / nty;
        for (int tx = 0; tx < ntx; ++tx) {
            int x0 = tx * w / ntx, x1 = (tx + 1) * w / ntx;
            long hist[256] = {0};
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) hist[gray[static_cast<size_t>(y) * w + x]]++;
            long tilePx = static_cast<long>(x1 - x0) * (y1 - y0);
            if (tilePx <= 0) continue;
            long clipCount = std::max(1L, static_cast<long>(clip * tilePx / 256.0));
            long excess = 0;
            for (int i = 0; i < 256; ++i)
                if (hist[i] > clipCount) {
                    excess += hist[i] - clipCount;
                    hist[i] = clipCount;
                }
            long redist = excess / 256; // 均匀回填（余数丢弃，标准 CLAHE 近似）
            long cdf = 0;
            auto& map = maps[static_cast<size_t>(ty) * ntx + tx];
            for (int i = 0; i < 256; ++i) {
                cdf += hist[i] + redist;
                map[static_cast<size_t>(i)] =
                    ClampU8(static_cast<int>(cdf * 255.0 / tilePx + 0.5));
            }
        }
    }
    const double blend = 0.75; // 与原图混合 75%（调研口径 ≤80%），避免「影印感」
    for (int y = 0; y < h; ++y) {
        double vPos = (static_cast<double>(y) + 0.5) * nty / h - 0.5;
        int ty0 = ClampI(static_cast<int>(std::floor(vPos)), 0, nty - 1);
        int ty1 = std::min(ty0 + 1, nty - 1);
        double fy = std::clamp(vPos - std::floor(vPos), 0.0, 1.0);
        if (vPos < 0) fy = 0;
        for (int x = 0; x < w; ++x) {
            double uPos = (static_cast<double>(x) + 0.5) * ntx / w - 0.5;
            int tx0 = ClampI(static_cast<int>(std::floor(uPos)), 0, ntx - 1);
            int tx1 = std::min(tx0 + 1, ntx - 1);
            double fx = std::clamp(uPos - std::floor(uPos), 0.0, 1.0);
            if (uPos < 0) fx = 0;
            int g0 = gray[static_cast<size_t>(y) * w + x];
            double m = maps[static_cast<size_t>(ty0) * ntx + tx0][static_cast<size_t>(g0)] * (1 - fx) * (1 - fy) +
                       maps[static_cast<size_t>(ty0) * ntx + tx1][static_cast<size_t>(g0)] * fx * (1 - fy) +
                       maps[static_cast<size_t>(ty1) * ntx + tx0][static_cast<size_t>(g0)] * (1 - fx) * fy +
                       maps[static_cast<size_t>(ty1) * ntx + tx1][static_cast<size_t>(g0)] * fx * fy;
            int delta = static_cast<int>(std::lround((m - g0) * blend));
            if (delta == 0) continue;
            uint32_t c = img.px[static_cast<size_t>(y) * w + x];
            int r = ClampU8(static_cast<int>((c >> 16) & 0xFF) + delta);
            int g = ClampU8(static_cast<int>((c >> 8) & 0xFF) + delta);
            int b = ClampU8(static_cast<int>(c & 0xFF) + delta);
            img.px[static_cast<size_t>(y) * w + x] =
                (c & 0xFF000000u) | (static_cast<uint32_t>(r) << 16) |
                (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
        }
    }
}

void InkDeepen(PixImage& img, int strengthPct) { InkDeepen(img, strengthPct, nullptr); }

void InkDeepen(PixImage& img, int strengthPct, const std::vector<uint8_t>* protectMask) {
    if (img.Empty() || strengthPct <= 0) return;
    double s = ClampI(strengthPct, 0, 100) / 100.0;
    std::vector<uint8_t> gray;
    ToGray(img, gray);
    long hist[256] = {0};
    long total = 0;
    if (protectMask && protectMask->size() == gray.size()) {
        long kept = 0;
        for (size_t i = 0; i < gray.size(); ++i)
            if ((*protectMask)[i] < 128) ++kept;
        if (kept >= static_cast<long>(gray.size()) / 20) {  // 未保护区 ≥5% 才可信
            for (size_t i = 0; i < gray.size(); ++i)
                if ((*protectMask)[i] < 128) hist[gray[i]]++;
            total = kept;
        }
    }
    if (!total) {
        for (uint8_t g : gray) hist[g]++;
        total = static_cast<long>(gray.size());
    }
    auto pctLevel = [&](double q) {
        long need = static_cast<long>(total * q);
        long acc = 0;
        for (int i = 0; i < 256; ++i) {
            acc += hist[i];
            if (acc >= need) return i;
        }
        return 255;
    };
    int inkLvl = pctLevel(0.012);   // 墨芯电平：最暗 ~1.2% 像素的上限
    int paperLvl = pctLevel(0.90);  // 纸面电平
    // 对比本就极低（近纯照片页/全灰页）：分位估计不可靠，不硬拉。
    if (paperLvl - inkLvl < 60) return;
    // 目标黑点：墨芯向 34 拉（强度插值）；已浓于 34 的墨不提亮（只加深）。
    double tb = inkLvl + (34.0 - inkLvl) * s;
    if (tb > inkLvl) tb = inkLvl;
    double dk = inkLvl + (paperLvl - inkLvl) * 0.38;  // 暗端软拐点终点
    double ws = inkLvl + (paperLvl - inkLvl) * 0.62;  // 亮端软拐点起点
    double kw = 0.15 + 0.85 * s;                      // 白点收紧力度
    auto smooth = [](double t) {
        t = std::clamp(t, 0.0, 1.0);
        return t * t * (3.0 - 2.0 * t);
    };
    uint8_t lut[256];
    for (int L = 0; L < 256; ++L) {
        double v = L;
        if (L <= inkLvl) {
            v = inkLvl > 0 ? tb * L / inkLvl : tb;  // 墨芯区等比压向目标黑点
        } else if (L < dk) {
            // 软拐点：加深量由 (inkLvl−tb) 平滑衰减到 0——文字抗锯齿边缘
            // 被同步压陡（边缘梯度提升的来源），淡印/铅笔（多在 dk 以
            // 上）基本不动。
            double wgt = 1.0 - smooth((L - inkLvl) / std::max(1.0, dk - inkLvl));
            v = L - (inkLvl - tb) * wgt;
        }
        if (L > ws) {
            // 白点侧收紧：纸面推向 255，透印（纸面下 ~10–40 的浅灰影）
            // 被同步推高、与纸面的差距缩小；ws 以下的中段不动。
            double wgt = smooth((L - ws) / std::max(1.0, static_cast<double>(paperLvl) - ws));
            v = v + (255.0 - v) * wgt * kw;
        }
        lut[L] = ClampU8(static_cast<int>(v + 0.5));
    }
    for (size_t i = 0; i < img.px.size(); ++i) {
        int delta = static_cast<int>(lut[gray[i]]) - gray[i];
        if (!delta) continue;
        uint32_t c = img.px[i];
        int r = ClampU8(static_cast<int>((c >> 16) & 0xFF) + delta);
        int g = ClampU8(static_cast<int>((c >> 8) & 0xFF) + delta);
        int b = ClampU8(static_cast<int>(c & 0xFF) + delta);
        img.px[i] = (c & 0xFF000000u) | (static_cast<uint32_t>(r) << 16) |
                    (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
    }
}

void DeburrBinary(PixImage& img) {
    if (img.Empty()) return;
    const int w = img.w, h = img.h;
    std::vector<uint8_t> gray;
    ToGray(img, gray);
    long mid = 0;
    for (uint8_t g : gray)
        if (g >= 40 && g <= 215) ++mid;
    if (mid > static_cast<long>(gray.size()) / 50) return;  // 中间灰带 >2%：非（近）二值图
    auto dark = [&](int x, int y) { return gray[static_cast<size_t>(y) * w + x] < 128; };
    std::vector<uint8_t> flip(gray.size(), 0);  // 1=置白 2=置黑（源图判定，同步更新）
    for (int y = 1; y < h - 1; ++y) {
        for (int x = 1; x < w - 1; ++x) {
            // 数黑邻居并记下位置位（判断两邻居是否对置——直线笔画保护）。
            int cnt = 0;
            unsigned bits = 0;  // 位序：(dy+1)*3+(dx+1)，跳过中心
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (!dx && !dy) continue;
                    if (dark(x + dx, y + dy)) {
                        ++cnt;
                        bits |= 1u << ((dy + 1) * 3 + (dx + 1));
                    }
                }
            }
            size_t i = static_cast<size_t>(y) * w + x;
            if (dark(x, y)) {
                // 去除判据（保守口径，实测教训：cnt≤1 的「尖端」判据会吃
                // 掉 1px 直线的端点，故不用）：
                //  · cnt==2 且两邻居非对置：拐角型凸刺的中间像素（对置 =
                //    直线笔画内部，保留）；
                //  · cnt==3 且三邻居恰成一侧整排（上下左右任一侧的三个邻
                //    居全黑）：贴在直边上的 1px 凸点。笔画端点的邻居是 L
                //    形而非整排，不误伤；3×3 点的角点同理。
                bool remove = false;
                if (cnt == 2) {
                    bool opposite = false;
                    for (int b = 0; b < 9; ++b) {
                        if (b == 4 || !(bits & (1u << b))) continue;
                        int ob = (2 - (b / 3)) * 3 + (2 - (b % 3));
                        if (bits & (1u << ob)) opposite = true;
                    }
                    remove = !opposite;
                } else if (cnt == 3) {
                    remove = bits == 0x007u || bits == 0x1C0u || bits == 0x049u || bits == 0x124u;
                }
                if (remove) flip[i] = 1;
            } else if (cnt >= 7) {
                flip[i] = 2;  // 单像素缺口（笔画内小白洞）
            }
        }
    }
    for (size_t i = 0; i < flip.size(); ++i) {
        if (!flip[i]) continue;
        uint32_t c = img.px[i];
        uint32_t v = flip[i] == 1 ? 0xFFFFFFu : 0u;
        img.px[i] = (c & 0xFF000000u) | v;
    }
}

void ComputeImageProtectMask(const PixImage& img, std::vector<uint8_t>& mask) {
    mask.assign(img.px.size(), 0);
    if (img.Empty()) return;
    const int w = img.w, h = img.h;
    std::vector<uint8_t> gray;
    ToGray(img, gray);
    // 块网格：块边 ≈ 短边/44（钳 8..40 px）。块判据（v1.4.1 推广）：
    //  ①暗块（v1.3.0 原口径）：块均值 <130——黑底超声类大面积暗图。整页
    //    均匀文字的块均值远在阈值之上（墨覆盖 <30% → 块均值 >180）。
    //  ②连续色调块：中间调占比 fracMid（灰度∈[36,232]）≥0.75 且灰阶数
    //    ≥5，或饱和占比 fracSat（(max-min)≥36）≥0.30 且灰阶数 ≥4。照片
    //    几乎全块中间调（pipebench 基准实测：真照片块 fracMid p10≈0.99、
    //    灰阶 p10≥14；正文块纸白墨黑两端分布，fracMid p90≈0.42、饱和
    //    ≈0），分隔干净——亮/中间调彩色照片由此入掩膜（v1.4.0 缺陷：
    //    只认暗区，彩色临床照片被 CLAHE/墨色全额作用而发灰断层）。灰阶
    //    门槛只作弱约束（慢渐变块局部近乎平坦、灰阶天然少；平坦块本身
    //    也不怕 CLAHE，真正的分隔靠 fracMid/fracSat 与双峰护栏）。
    //  ③双峰护栏：连续色调块再查灰度直方图——两峰相距 ≥60、次峰 ≥主峰
    //    15%、峰谷 ≤两峰较小者*0.35 判强双峰 = 文字类（纸/墨两峰），
    //    撤销该块的照片判定并记入 bimodalCell；连通域阶段再按分量包
    //    围盒内的双峰块密度（≥8%）整分量否决——灰纸文字页的纯纸块
    //    （单峰中间调）连成整页分量、盒内密布墨块，靠密度否决防整页
    //    误保护；独立照片分量盒内无双峰块，不受影响。
    int cell = ClampI(std::min(w, h) / 44, 8, 40);
    int gw = (w + cell - 1) / cell, gh = (h + cell - 1) / cell;
    std::vector<uint8_t> darkCell(static_cast<size_t>(gw) * gh, 0);
    std::vector<uint8_t> bimodalCell(static_cast<size_t>(gw) * gh, 0);
    for (int gy = 0; gy < gh; ++gy) {
        for (int gx = 0; gx < gw; ++gx) {
            int x0 = gx * cell, x1 = std::min(w, x0 + cell);
            int y0 = gy * cell, y1 = std::min(h, y0 + cell);
            long sum = 0, n = 0, nSat = 0, nMid = 0;
            uint32_t hist[256] = {};
            bool seenLvl[256] = {};
            int levels = 0;
            for (int yy = y0; yy < y1; yy += 2) {
                const uint8_t* row = &gray[static_cast<size_t>(yy) * w];
                const uint32_t* prow = &img.px[static_cast<size_t>(yy) * w];
                for (int xx = x0; xx < x1; xx += 2) {
                    int g = row[xx];
                    sum += g; ++n;
                    uint32_t c = prow[xx];
                    int r = (c >> 16) & 0xFF, gg = (c >> 8) & 0xFF, b = c & 0xFF;
                    int mx = std::max(r, std::max(gg, b));
                    int mn = std::min(r, std::min(gg, b));
                    if (mx - mn >= 36) ++nSat;
                    if (g >= 36 && g <= 232) ++nMid;
                    hist[g]++;
                    if (!seenLvl[g]) { seenLvl[g] = true; ++levels; }
                }
            }
            if (!n) continue;
            bool on = sum / n < 130;
            if (!on) {
                double fracMid = static_cast<double>(nMid) / n;
                double fracSat = static_cast<double>(nSat) / n;
                bool contTone = (fracMid >= 0.75 && levels >= 5) ||
                                (fracSat >= 0.30 && levels >= 4);
                if (contTone) {
                    int pk1 = 0;
                    for (int i = 1; i < 256; ++i)
                        if (hist[i] > hist[pk1]) pk1 = i;
                    int pk2 = -1;
                    for (int i = 0; i < 256; ++i) {
                        if (std::abs(i - pk1) < 60) continue;
                        if (pk2 < 0 || hist[i] > hist[pk2]) pk2 = i;
                    }
                    bool bimodal = false;
                    if (pk2 >= 0 && hist[pk1] > 0 &&
                        hist[pk2] * 20 >= hist[pk1] * 3) {  // 次峰 ≥ 主峰 15%
                        int lo = std::min(pk1, pk2), hi = std::max(pk1, pk2);
                        uint32_t valley = UINT32_MAX;
                        for (int i = lo; i <= hi; ++i) valley = std::min(valley, hist[i]);
                        bimodal = static_cast<double>(valley) <=
                                  std::min(hist[pk1], hist[pk2]) * 0.35;
                    }
                    if (bimodal)
                        bimodalCell[static_cast<size_t>(gy) * gw + gx] = 1;
                    on = !bimodal;
                }
            }
            if (on) darkCell[static_cast<size_t>(gy) * gw + gx] = 1;
        }
    }
    // 连通域（4 连通）：只保留成规模的图像区（小块孤立的深色标题块/图章/
    // 彩色标题文字不算图像区，不豁免正文处理）。
    std::vector<uint8_t> keep(darkCell.size(), 0), seen(darkCell.size(), 0);
    std::vector<int> stack, comp;
    const int minCells = std::max(10, gw * gh / 100);
    for (size_t s0 = 0; s0 < darkCell.size(); ++s0) {
        if (!darkCell[s0] || seen[s0]) continue;
        comp.clear();
        stack.clear();
        stack.push_back(static_cast<int>(s0));
        seen[s0] = 1;
        while (!stack.empty()) {
            int cur = stack.back();
            stack.pop_back();
            comp.push_back(cur);
            int cxp = cur % gw, cyp = cur / gw;
            const int nb[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
            for (auto& d : nb) {
                int nx = cxp + d[0], ny = cyp + d[1];
                if (nx < 0 || ny < 0 || nx >= gw || ny >= gh) continue;
                size_t ni = static_cast<size_t>(ny) * gw + nx;
                if (darkCell[ni] && !seen[ni]) {
                    seen[ni] = 1;
                    stack.push_back(static_cast<int>(ni));
                }
            }
        }
        if (static_cast<int>(comp.size()) >= minCells) {
            // 双峰密度否决（v1.4.1）：双峰块本身不入分量（判文字即不登
            // 记），故按分量包围盒计密度——盒内强双峰（文字）块 ≥8% 且
            // ≥4 块 → 该分量是文字区的纸面背景（灰纸页纯纸块与墨块在
            // 盒内共存），整分量撤销保护。独立照片分量的包围盒≈照片本
            // 身、盒内无双峰块，不受影响。
            int bx0 = gw, bx1 = -1, by0 = gh, by1 = -1;
            for (int ci : comp) {
                bx0 = std::min(bx0, ci % gw); bx1 = std::max(bx1, ci % gw);
                by0 = std::min(by0, ci / gw); by1 = std::max(by1, ci / gw);
            }
            int nBimodal = 0;
            for (int yy = by0; yy <= by1; ++yy)
                for (int xx = bx0; xx <= bx1; ++xx)
                    if (bimodalCell[static_cast<size_t>(yy) * gw + xx]) ++nBimodal;
            int bboxArea = (bx1 - bx0 + 1) * (by1 - by0 + 1);
            if (!(nBimodal >= 4 && nBimodal * 100 >= bboxArea * 8))
                for (int ci : comp) keep[static_cast<size_t>(ci)] = 1;
        }
    }
    // 膨胀 1 块（盖住图像区边缘的过渡带），写入像素掩膜后盒模糊羽化。
    std::vector<float> mf(mask.size(), 0.0f);
    for (int gy = 0; gy < gh; ++gy) {
        for (int gx = 0; gx < gw; ++gx) {
            bool on = false;
            for (int dy = -1; dy <= 1 && !on; ++dy)
                for (int dx = -1; dx <= 1 && !on; ++dx) {
                    int nx = gx + dx, ny = gy + dy;
                    if (nx < 0 || ny < 0 || nx >= gw || ny >= gh) continue;
                    if (keep[static_cast<size_t>(ny) * gw + nx] == 1) on = true;
                }
            if (!on) continue;
            int x0 = gx * cell, x1 = std::min(w, x0 + cell);
            int y0 = gy * cell, y1 = std::min(h, y0 + cell);
            for (int yy = y0; yy < y1; ++yy)
                for (int xx = x0; xx < x1; ++xx) mf[static_cast<size_t>(yy) * w + xx] = 255.0f;
        }
    }
    std::vector<float> blurred;
    BoxBlurFloat(mf, blurred, w, h, std::max(2, cell / 2));
    for (size_t i = 0; i < mask.size(); ++i)
        mask[i] = ClampU8(static_cast<int>(blurred[i] + 0.5f));
}

void Descreen(PixImage& img) {
    if (img.Empty()) return;
    const int w = img.w, h = img.h;
    const size_t n = static_cast<size_t>(w) * h;
    // 三通道各做三遍盒模糊（半径 2）≈ 高斯 σ≈2：网屏点阵（工作尺寸下
    // 周期约 3–6px）被平均掉，笔画级低频结构基本保留。
    for (int ch = 0; ch < 3; ++ch) {
        int shift = 16 - ch * 8;
        std::vector<uint8_t> plane(n);
        for (size_t i = 0; i < n; ++i) plane[i] = static_cast<uint8_t>((img.px[i] >> shift) & 0xFF);
        std::vector<float> blur;
        std::vector<uint8_t> b8(n);
        for (int pass = 0; pass < 3; ++pass) {
            BoxBlurGray(plane, blur, w, h, 2);
            for (size_t i = 0; i < n; ++i) b8[i] = ClampU8(static_cast<int>(blur[i] + 0.5f));
            plane.swap(b8);
        }
        uint32_t mask = ~(0xFFu << shift);
        for (size_t i = 0; i < n; ++i)
            img.px[i] = (img.px[i] & mask) | (static_cast<uint32_t>(plane[i]) << shift);
    }
}

void BinarizeAdaptive(PixImage& img, int window, int offset) {
    if (img.Empty()) return;
    std::vector<uint8_t> gray;
    ToGray(img, gray);
    const int w = img.w, h = img.h;
    int win = ClampI(window, 3, 99);
    if ((win & 1) == 0) ++win;
    int half = win / 2;
    // 流式局部均值：colSum[x] = 当前纵窗内灰度与；逐行滑动，内存 O(w)。
    std::vector<int> colSum(static_cast<size_t>(w), 0);
    for (int yy = 0; yy <= std::min(half, h - 1); ++yy)
        for (int xx = 0; xx < w; ++xx) colSum[static_cast<size_t>(xx)] += gray[static_cast<size_t>(yy) * w + xx];
    for (int y = 0; y < h; ++y) {
        int rowsInWin = std::min(h - 1, y + half) - std::max(0, y - half) + 1;
        int rowRun = 0;
        for (int xx = 0; xx <= std::min(half, w - 1); ++xx) rowRun += colSum[static_cast<size_t>(xx)];
        uint32_t* orow = &img.px[static_cast<size_t>(y) * w];
        const uint8_t* grow = &gray[static_cast<size_t>(y) * w];
        for (int x = 0; x < w; ++x) {
            int colsInWin = std::min(w - 1, x + half) - std::max(0, x - half) + 1;
            int mean = rowRun / (rowsInWin * colsInWin);
            int v = (grow[x] < mean - offset) ? 0 : 255;
            orow[x] = MakeRGB(v, v, v);
            int sub = x - half, add = x + half + 1;
            if (sub >= 0) rowRun -= colSum[static_cast<size_t>(sub)];
            if (add < w) rowRun += colSum[static_cast<size_t>(add)];
        }
        int subRow = y - half, addRow = y + half + 1;
        if (subRow >= 0)
            for (int xx = 0; xx < w; ++xx)
                colSum[static_cast<size_t>(xx)] -= gray[static_cast<size_t>(subRow) * w + xx];
        if (addRow < h)
            for (int xx = 0; xx < w; ++xx)
                colSum[static_cast<size_t>(xx)] += gray[static_cast<size_t>(addRow) * w + xx];
    }
}

// ---------- OpenCV 口径自适应二值化（v1.6.1 分支新增，算法借鉴） ----------
// 与现有 BinarizeAdaptive 的口径差异：现有方法在图像边界处把窗口截断
// （按实际行列数算均值）、等号归白（gray >= mean-offset -> 白）；
// OpenCV adaptiveThreshold 则以 replicate 补边凑满 blockSize 方窗、
// 阈值 T = 局部统计量 - C、gray > T -> 白（严格大于，等号归黑）。

void BinarizeCvMean(PixImage& img, int blockSize, int c) {
    if (img.Empty()) return;
    std::vector<uint8_t> gray;
    ToGray(img, gray);
    const int w = img.w, h = img.h;
    int bs = ClampI(blockSize, 3, 99);
    if ((bs & 1) == 0) ++bs;
    int half = bs / 2;
    auto gat = [&](int x, int y) -> int { // replicate 补边取灰度
        x = ClampI(x, 0, w - 1);
        y = ClampI(y, 0, h - 1);
        return gray[static_cast<size_t>(y) * w + x];
    };
    // colSum[x] = 当前纵窗（y-half..y+half，补边后恒 bs 行）的灰度和；
    // 行内再横向滑动（索引钳制即补边），窗面积恒 bs*bs。
    std::vector<int> colSum(static_cast<size_t>(w), 0);
    for (int yy = -half; yy <= half; ++yy)
        for (int xx = 0; xx < w; ++xx) colSum[static_cast<size_t>(xx)] += gat(xx, yy);
    const int area = bs * bs;
    for (int y = 0; y < h; ++y) {
        int rowRun = 0;
        for (int xx = -half; xx <= half; ++xx)
            rowRun += colSum[static_cast<size_t>(ClampI(xx, 0, w - 1))];
        uint32_t* orow = &img.px[static_cast<size_t>(y) * w];
        const uint8_t* grow = &gray[static_cast<size_t>(y) * w];
        for (int x = 0; x < w; ++x) {
            int mean = (rowRun + area / 2) / area; // 均值量化到整数电平（四舍五入）
            int v = (grow[x] > mean - c) ? 255 : 0;
            orow[x] = MakeRGB(v, v, v);
            rowRun -= colSum[static_cast<size_t>(ClampI(x - half, 0, w - 1))];
            rowRun += colSum[static_cast<size_t>(ClampI(x + half + 1, 0, w - 1))];
        }
        if (y + 1 < h) {
            int subRow = y - half, addRow = y + half + 1;
            for (int xx = 0; xx < w; ++xx)
                colSum[static_cast<size_t>(xx)] += gat(xx, addRow) - gat(xx, subRow);
        }
    }
}

void BinarizeCvGauss(PixImage& img, int blockSize, int c) {
    if (img.Empty()) return;
    std::vector<uint8_t> gray;
    ToGray(img, gray);
    const int w = img.w, h = img.h;
    int bs = ClampI(blockSize, 3, 99);
    if ((bs & 1) == 0) ++bs;
    int half = bs / 2;
    // OpenCV getGaussianKernel(n, sigma=0) 的 σ 推导公式。
    double sigma = 0.3 * ((bs - 1) * 0.5 - 1.0) + 0.8;
    std::vector<double> kern(static_cast<size_t>(bs));
    double ksum = 0;
    for (int i = 0; i < bs; ++i) {
        double d = i - (bs - 1) / 2.0;
        kern[static_cast<size_t>(i)] = std::exp(-(d * d) / (2.0 * sigma * sigma));
        ksum += kern[static_cast<size_t>(i)];
    }
    for (double& kv : kern) kv /= ksum;
    // 可分离卷积（replicate 补边，double 累加）；加权和四舍五入到整数
    // 电平后与原灰度比较（OpenCV 内部为定点核，个别像素可有 ±1 电平
    // 差，验证数据见本分支回报）。
    std::vector<double> tmp(static_cast<size_t>(w) * h);
    for (int y = 0; y < h; ++y) {
        const uint8_t* grow = &gray[static_cast<size_t>(y) * w];
        double* trow = &tmp[static_cast<size_t>(y) * w];
        for (int x = 0; x < w; ++x) {
            double acc = 0;
            for (int k = -half; k <= half; ++k)
                acc += kern[static_cast<size_t>(k + half)] * grow[ClampI(x + k, 0, w - 1)];
            trow[x] = acc;
        }
    }
    for (int y = 0; y < h; ++y) {
        uint32_t* orow = &img.px[static_cast<size_t>(y) * w];
        const uint8_t* grow = &gray[static_cast<size_t>(y) * w];
        for (int x = 0; x < w; ++x) {
            double acc = 0;
            for (int k = -half; k <= half; ++k)
                acc += kern[static_cast<size_t>(k + half)] *
                       tmp[static_cast<size_t>(ClampI(y + k, 0, h - 1)) * w + x];
            int mean = ClampU8(static_cast<int>(acc + 0.5));
            int v = (grow[x] > mean - c) ? 255 : 0;
            orow[x] = MakeRGB(v, v, v);
        }
    }
}

// ---------- 手动色调级（v1.6.1 分支新增：色阶＋曲线） ----------

bool CurveIsIdentity(const std::vector<CurvePoint>& pts) {
    // 空 = 恒等；全部锚点落在对角线上时样条退化为对角线，亦恒等。
    for (const auto& pt : pts)
        if (pt.x != pt.y) return false;
    return true;
}

void BuildLevelsLut(const LevelsParams& lv, uint8_t lut[256]) {
    int inB = ClampI(lv.inBlack, 0, 254);
    int inW = ClampI(lv.inWhite, inB + 1, 255);
    double gamma = ClampI(lv.gamma100, 10, 999) / 100.0;
    int outB = ClampI(lv.outBlack, 0, 255);
    int outW = ClampI(lv.outWhite, 0, 255);
    for (int i = 0; i < 256; ++i) {
        double t = (i - inB) / static_cast<double>(inW - inB);
        t = std::clamp(t, 0.0, 1.0);
        if (lv.gamma100 != 100) t = std::pow(t, 1.0 / gamma); // γ=1 时跳过 pow，保证恒等逐位精确
        double v = outB + t * (outW - outB);
        lut[i] = ClampU8(static_cast<int>(v + 0.5));
    }
}

std::vector<CurvePoint> NormalizeCurvePoints(const std::vector<CurvePoint>& ptsIn) {
    // 排序、x 去重（后者胜）、缺端点时以最近端点值平延补齐。
    std::vector<CurvePoint> pts = ptsIn;
    std::stable_sort(pts.begin(), pts.end(),
                     [](const CurvePoint& a, const CurvePoint& b) { return a.x < b.x; });
    std::vector<CurvePoint> u;
    for (const auto& pt : pts) {
        if (!u.empty() && u.back().x == pt.x) u.back().y = pt.y;
        else u.push_back(pt);
    }
    if (u.empty()) {
        CurvePoint a, b;
        a.x = 0; a.y = 0;
        b.x = 255; b.y = 255;
        return {a, b};
    }
    if (u.front().x != 0) {
        CurvePoint p;
        p.x = 0;
        p.y = u.front().y;
        u.insert(u.begin(), p);
    }
    if (u.back().x != 255) {
        CurvePoint p;
        p.x = 255;
        p.y = u.back().y;
        u.push_back(p);
    }
    return u;
}

void BuildCurveLut(const std::vector<CurvePoint>& ptsIn, uint8_t lut[256]) {
    std::vector<CurvePoint> u = NormalizeCurvePoints(ptsIn);
    if (u.size() == 2 && u[0].x == 0 && u[0].y == 0 && u[1].x == 255 && u[1].y == 255) {
        for (int i = 0; i < 256; ++i) lut[i] = static_cast<uint8_t>(i);
        return;
    }
    const int n = static_cast<int>(u.size());
    if (n == 2 && u[0].y == 0 && u[1].y == 255) { // 对角线直通（恒等快路径）
        for (int i = 0; i < 256; ++i) lut[i] = static_cast<uint8_t>(i);
        return;
    }
    // Fritsch–Carlson 单调三次 Hermite：割线斜率 d、节点切线 m 先取
    // 相邻割线均值，再按 α²+β²<=9 的圆域条件缩放——单调数据必得单
    // 调插值，且每段取值不越段端点范围（无过冲、无回环）。
    std::vector<double> d(static_cast<size_t>(n - 1)), m(static_cast<size_t>(n));
    for (int i = 0; i < n - 1; ++i)
        d[static_cast<size_t>(i)] =
            static_cast<double>(u[static_cast<size_t>(i + 1)].y - u[static_cast<size_t>(i)].y) /
            (u[static_cast<size_t>(i + 1)].x - u[static_cast<size_t>(i)].x);
    m[0] = d[0];
    m[static_cast<size_t>(n - 1)] = d[static_cast<size_t>(n - 2)];
    for (int i = 1; i < n - 1; ++i)
        m[static_cast<size_t>(i)] =
            (d[static_cast<size_t>(i - 1)] + d[static_cast<size_t>(i)]) / 2.0;
    for (int i = 0; i < n - 1; ++i) {
        double di = d[static_cast<size_t>(i)];
        if (di == 0.0) {
            m[static_cast<size_t>(i)] = 0.0;
            m[static_cast<size_t>(i + 1)] = 0.0;
            continue;
        }
        double a = m[static_cast<size_t>(i)] / di;
        double b = m[static_cast<size_t>(i + 1)] / di;
        if (a < 0) { m[static_cast<size_t>(i)] = 0.0; a = 0; }
        if (b < 0) { m[static_cast<size_t>(i + 1)] = 0.0; b = 0; }
        double q = a * a + b * b;
        if (q > 9.0) {
            double tau = 3.0 / std::sqrt(q);
            m[static_cast<size_t>(i)] = tau * a * di;
            m[static_cast<size_t>(i + 1)] = tau * b * di;
        }
    }
    for (int seg = 0; seg < n - 1; ++seg) {
        int x0 = u[static_cast<size_t>(seg)].x, x1 = u[static_cast<size_t>(seg + 1)].x;
        double h = x1 - x0;
        double y0 = u[static_cast<size_t>(seg)].y, y1 = u[static_cast<size_t>(seg + 1)].y;
        double m0 = m[static_cast<size_t>(seg)], m1 = m[static_cast<size_t>(seg + 1)];
        for (int x = x0; x <= x1; ++x) {
            double t = (x - x0) / h;
            double t2 = t * t, t3 = t2 * t;
            double v = (2 * t3 - 3 * t2 + 1) * y0 + (t3 - 2 * t2 + t) * h * m0 +
                       (-2 * t3 + 3 * t2) * y1 + (t3 - t2) * h * m1;
            lut[x] = ClampU8(static_cast<int>(v + 0.5));
        }
    }
}

namespace {

// 色调 LUT 统一应用：R/G/B 通道各走本通道 LUT（先行），亮度通道走
// 等量增减的增量法（与 InkDeepen 同口径，不动色度，在 RGB 结果上
// 按其现灰度计算增量）。
void ApplyToneLuts(PixImage& img, const uint8_t luts[4][256], const bool active[4]) {
    if (img.Empty()) return;
    if (active[1] || active[2] || active[3]) {
        for (uint32_t& c : img.px) {
            int r = active[1] ? luts[1][(c >> 16) & 0xFF] : static_cast<int>((c >> 16) & 0xFF);
            int g = active[2] ? luts[2][(c >> 8) & 0xFF] : static_cast<int>((c >> 8) & 0xFF);
            int b = active[3] ? luts[3][c & 0xFF] : static_cast<int>(c & 0xFF);
            c = (c & 0xFF000000u) | (static_cast<uint32_t>(r) << 16) |
                (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
        }
    }
    if (active[0]) {
        for (uint32_t& c : img.px) {
            int g0 = GrayOf(c);
            int delta = static_cast<int>(luts[0][g0]) - g0;
            if (!delta) continue;
            int r = ClampU8(static_cast<int>((c >> 16) & 0xFF) + delta);
            int g = ClampU8(static_cast<int>((c >> 8) & 0xFF) + delta);
            int b = ClampU8(static_cast<int>(c & 0xFF) + delta);
            c = (c & 0xFF000000u) | (static_cast<uint32_t>(r) << 16) |
                (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
        }
    }
}

} // namespace

void ApplyLevels(PixImage& img, const LevelsParams levels[4]) {
    uint8_t luts[4][256];
    bool active[4];
    for (int ch = 0; ch < 4; ++ch) {
        active[ch] = !levels[ch].IsIdentity();
        if (active[ch]) BuildLevelsLut(levels[ch], luts[ch]);
    }
    ApplyToneLuts(img, luts, active);
}

void ApplyCurves(PixImage& img, const std::vector<CurvePoint> curves[4]) {
    uint8_t luts[4][256];
    bool active[4];
    for (int ch = 0; ch < 4; ++ch) {
        active[ch] = !CurveIsIdentity(curves[ch]);
        if (active[ch]) BuildCurveLut(curves[ch], luts[ch]);
    }
    ApplyToneLuts(img, luts, active);
}

void ForceAlpha(PixImage& img) {
    if (img.Empty()) return;
    for (uint32_t& c : img.px) {
        int g = GrayOf(c);
        int a;
        if (g >= 250) a = 0;
        else if (g <= 40) a = 255;
        else a = (250 - g) * 255 / 210;
        c = (static_cast<uint32_t>(a) << 24) | (c & 0x00FFFFFFu);
    }
}

// ---------- 全管线 ----------

namespace {

// 图像区保护回混：processed（img）与处理前快照 before 按掩膜混合，
// out = img*(1-k) + before*k，k = mask/255 * keep。掩膜全 0 时调用方
// 不应启用（ApplyPipe 已先验全零并跳过快照，省全图拷贝）。
void BlendProtected(PixImage& img, const PixImage& before, const std::vector<uint8_t>& mask,
                    double keep) {
    if (before.px.size() != img.px.size() || mask.size() != img.px.size()) return;
    for (size_t i = 0; i < img.px.size(); ++i) {
        int m = mask[i];
        if (!m) continue;
        double k = m / 255.0 * keep;
        uint32_t a = img.px[i], b = before.px[i];
        int r = ClampU8(static_cast<int>(((a >> 16) & 0xFF) * (1.0 - k) +
                                         ((b >> 16) & 0xFF) * k + 0.5));
        int g = ClampU8(static_cast<int>(((a >> 8) & 0xFF) * (1.0 - k) +
                                         ((b >> 8) & 0xFF) * k + 0.5));
        int bl = ClampU8(static_cast<int>((a & 0xFF) * (1.0 - k) + (b & 0xFF) * k + 0.5));
        img.px[i] = (a & 0xFF000000u) | (static_cast<uint32_t>(r) << 16) |
                    (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(bl);
    }
}

// 掩膜平面随图同裁（钳制口径与 CropInPlace 一致）。
void CropMaskPlane(std::vector<uint8_t>& mask, int w, int h, int x, int y, int cw, int ch) {
    if (static_cast<int>(mask.size()) != w * h) return;
    x = ClampI(x, 0, w - 1);
    y = ClampI(y, 0, h - 1);
    cw = ClampI(cw, 1, w - x);
    ch = ClampI(ch, 1, h - y);
    std::vector<uint8_t> out(static_cast<size_t>(cw) * ch);
    for (int yy = 0; yy < ch; ++yy)
        std::memcpy(&out[static_cast<size_t>(yy) * cw],
                    &mask[static_cast<size_t>(y + yy) * w + x], static_cast<size_t>(cw));
    mask.swap(out);
}

} // namespace

// 裁边框计算（与 ApplyPipe 裁边步共用，逻辑自该处原样抽出）：分析内容框
// 映射到当前图尺寸，再按边距外扩。对称裁切（版心居中，v1.3.0）：目标框
// = 内容框 ± 等量边距；框越出页域时整体平移回域内而不是单侧削减——
// 版心在裁后画布上保持居中；仅当目标框比页域还大时才收为页域。
bool ComputePipeCropRect(int imgW, int imgH, const PipeParams& p, const PageAnalysis* ana,
                         int& x, int& y, int& w, int& h) {
    if (!p.crop || !ana || !ana->valid || !ana->hasCrop || ana->anaW <= 0 || ana->anaH <= 0)
        return false;
    double sx = static_cast<double>(imgW) / ana->anaW;
    double sy = static_cast<double>(imgH) / ana->anaH;
    int cx0 = static_cast<int>(ana->cropX * sx);
    int cy0 = static_cast<int>(ana->cropY * sy);
    int cw = static_cast<int>(ana->cropW * sx + 0.5);
    int ch = static_cast<int>(ana->cropH * sy + 0.5);
    int mx = imgW * p.cropMarginPct / 100;
    int my = imgH * p.cropMarginPct / 100;
    int bx = cx0 - mx, by = cy0 - my;
    cw += 2 * mx;
    ch += 2 * my;
    // 平移/钳制的域 = 页域（剥边后范围）：边距只许在页域内回补，
    // 不许回吃黑带；页域缺失（旧分析）时退回整图域。
    int domX = 0, domY = 0, domW = imgW, domH = imgH;
    if (ana->pageW > 0 && ana->pageH > 0) {
        domX = static_cast<int>(ana->pageX * sx);
        domY = static_cast<int>(ana->pageY * sy);
        domW = static_cast<int>(ana->pageW * sx + 0.5);
        domH = static_cast<int>(ana->pageH * sy + 0.5);
        domW = ClampI(domW, 1, imgW - domX);
        domH = ClampI(domH, 1, imgH - domY);
    }
    if (cw >= domW) { bx = domX; cw = domW; }
    else bx = ClampI(bx, domX, domX + domW - cw);
    if (ch >= domH) { by = domY; ch = domH; }
    else by = ClampI(by, domY, domY + domH - ch);
    x = bx;
    y = by;
    w = cw;
    h = ch;
    return true;
}

void ApplyPipe(PixImage& img, const PipeParams& p, const PageAnalysis* ana) {
    if (img.Empty()) return;
    // 0) 曲面展平（v1.4.0 实验，可选开关）：位移场在原始分析坐标里
    // 估得（基线曲率、线性倾斜分量已剥离），必须在纠斜旋转之前应用；
    // 残余倾角由纠斜随后处理。无场页（平页/图多字少/表格页）自动
    // 跳过（DewarpImage 内部判 hasDewarp）。
    if (p.dewarp && ana && ana->valid) DewarpImage(img, *ana, p.dewarpStrength);
    // 1) 纠斜：测角（分析）+ 手动微调，合计顺时针补正角 = -skew + manual。
    double corr = p.deskewManual100 / 100.0;
    if (p.deskew && ana && ana->valid) corr += -ana->skewDeg;
    if (std::fabs(corr) > 0.005) RotateImageCW(img, corr);
    // 1.5) 图像区保护掩膜（v1.3.0 暗区版；v1.4.1 推广到照片/图像区）：
    // 几何已定（纠斜保画布）；在照度之前算好，裁边时随图同裁。全图无
    // 成规模图像区时掩膜全 0 → 关闭回混通道（不做快照拷贝，纯文字页
    // 零额外成本）。
    std::vector<uint8_t> mask;
    bool useMask = false;
    if (!p.binarize && (p.illum || p.clahe || p.ink || p.sharpen)) {
        ComputeImageProtectMask(img, mask);
        for (uint8_t v : mask)
            if (v) { useMask = true; break; }
    }
    PixImage snap;
    // 2) 照度修正（图像区回混 92%：黑底照片/超声不被平场提灰）
    if (p.illum) {
        if (useMask) snap = img;
        IllumCorrect(img, p.illumStrength);
        if (useMask) BlendProtected(img, snap, mask, 0.92);
    }
    // 3) 裁边（框的计算在 ComputePipeCropRect，OCR 坐标换算共用同一出处）。
    {
        int x = 0, y = 0, cw = 0, ch = 0;
        if (ComputePipeCropRect(img.w, img.h, p, ana, x, y, cw, ch)) {
            int ow = img.w, oh = img.h;
            CropInPlace(img, x, y, cw, ch);
            if (useMask) CropMaskPlane(mask, ow, oh, x, y, cw, ch);
        }
    }
    // 3.5) 去网纹（在裁边后、一切对比/锐化之前：先杀网点频率，后面的
    // 锐化才不会把网纹当细节放大）。去网纹是用户对照片页的显式意图，
    // 不走保护回混。
    if (p.descreen) Descreen(img);
    // 4) 亮度/对比度/伽马（用户全局手调，不回混）
    if (p.BcgActive()) ApplyBcg(img, p.brightness, p.contrast, p.gamma100);
    // 4.5) CLAHE 局部对比（仅亮度；二值化自带局部阈值，开启时跳过）。
    // 图像区回混 97%（v1.4.1 由 90% 提高）：CLAHE 的局部均衡正是照片
    // 色阶断层/偏色的主因，照片区原则上近全额豁免。
    if (p.clahe && !p.binarize) {
        if (useMask) snap = img;
        ApplyClahe(img, p.claheClip10 / 10.0);
        if (useMask) BlendProtected(img, snap, mask, 0.97);
    }
    // 4.6) 墨色加深（仅亮度；二值化开启时跳过，同 CLAHE 口径）。电平
    // 估计避开图像区（掩膜），免得大面积暗照片劫持墨芯分位。
    if (p.ink && !p.binarize) {
        if (useMask) snap = img;
        InkDeepen(img, p.inkStrength, useMask ? &mask : nullptr);
        if (useMask) BlendProtected(img, snap, mask, 0.92);
    }
    // 4.7) 手动色调级：色阶 -> 曲线（v1.6.1 分支新增）。用户显式手调，
    // 全强度执行、不走图像区保护回混（与 BCG 同为手动级口径，区别于
    // 照度/CLAHE/墨色/锐化等自动级的保护衰减）。二值化开启时同样生效
    // 且排在二值化之前（先调色调再阈值）。两级恒等时整段跳过——管线
    // 输出与未加级前逐像素一致。
    if (p.LevelsActive()) ApplyLevels(img, p.levels);
    if (p.CurvesActive()) ApplyCurves(img, p.curvePts);
    // 5) 二值化与去噪/锐化的次序：二值化后做去噪＋去毛刺（锐化对二值
    // 图无意义）；否则先去噪后锐化（锐化已换引导滤波多尺度细节层，
    // 见 SharpenGuided）。非二值路径下去毛刺仅在去噪开启且图本身近二
    // 值时生效（DeburrBinary 内部自检二值性，灰度图自动跳过）。
    if (p.binarize) {
        // 方法分发（v1.6.1 分支新增）：0=现有方法（默认）；1/2=OpenCV
        // 口径均值/高斯法（参数走 binBlock/binC）。
        if (p.binMethod == 1) BinarizeCvMean(img, p.binBlock, p.binC);
        else if (p.binMethod == 2) BinarizeCvGauss(img, p.binBlock, p.binC);
        else BinarizeAdaptive(img, p.binWindow, p.binOffset);
        if (p.despeckle) Despeckle(img, p.despeckleSize);
        DeburrBinary(img);
    } else {
        if (p.despeckle) {
            Despeckle(img, p.despeckleSize);
            DeburrBinary(img);
        }
        if (p.sharpen) {
            if (useMask) snap = img;
            SharpenGuided(img, p.usmAmount, p.usmRadius);
            // 锐化回混 80%：图像区斑点噪声不被放大，正文区不受影响。
            if (useMask) BlendProtected(img, snap, mask, 0.80);
        }
    }
    // 6) 强制透明（最后：以最终灰度决定 alpha）
    if (p.forceAlpha) ForceAlpha(img);
}
