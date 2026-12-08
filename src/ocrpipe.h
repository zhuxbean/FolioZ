#pragma once
// OcrPipe：PP-OCR 纯管线前后处理（与 ORT 会话解耦）。
// 参数对齐 rapidocr-onnxruntime 1.4.4：预处理 max 边 2000/min 边 30，letterbox h<=30 或 w/h>8，检测 limit_side_len=736，DB thresh=0.3/box_thresh=0.5/unclip=1.6/min_size=3，分类 48x192 且 180 度概率 >0.9 才旋转，识别高 48，text_score=0.5。
// 模型按 BGR 喂数，PixImage 为 RGB，张量构建统一做 R/B 交换。
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "imgpipe.h" // PixImage

// 半偶舍入（Python round / numpy round 口径）：x.5 取最近偶数。
long long RoundHalfEven(double x);
// v 先按浮点缩再取整到 32 的倍数（RapidOCR round_32 的 int 链）。
int Round32HalfEven(int v);

// ---------- 检测几何链 ----------
// 输入图 inW x inH -> 工作图（主预处理后）-> letterbox 后 -> 检测张量图。
struct DetPlan {
    int inW = 0, inH = 0;
    int workW = 0, workH = 0;     // 主预处理后（未 letterbox）
    double ratioW = 1.0, ratioH = 1.0; // in / work（回映射倍率）
    int padTop = 0;               // letterbox 上填充行数（下同）
    int padW = 0, padH = 0;       // letterbox 后尺寸
    int detW = 0, detH = 0;       // 检测张量尺寸（32 倍数）
};
DetPlan CalcDetPlan(int inW, int inH);

// OpenCV INTER_LINEAR 等价双线性缩放（源坐标 (d+0.5)*scale-0.5，边缘钳制）。
PixImage ResizeBilinear(const PixImage& img, int outW, int outH);

// 工作图加 letterbox 黑边（padTop>0 时上下各 padTop 行黑像素）。
PixImage LetterboxPad(const PixImage& work, int padTop);

// 检测张量：图缩放到 detW x detH 后按 BGR 通道优先 (x/255-0.5)/0.5。
std::vector<float> BuildDetTensor(const PixImage& padded, int detW, int detH);

// ---------- DB 后处理 ----------
// 四点框（顺序同 RapidOCR get_mini_boxes：[左上, 右上, 右下, 左下]）。
struct Quad {
    std::array<double, 8> p{}; // x0 y0 x1 y1 x2 y2 x3 y3
    double AabbW() const;
    double AabbH() const;
};
// prob 为 detH x detW 概率图；返回 padded 帧检测框，顺序同 RapidOCR（未排序）。
std::vector<Quad> DbPostProcess(const std::vector<float>& prob, int detW, int detH,
                                const DetPlan& plan);

// 把 padded 帧的框映回输入图帧：去 letterbox 偏移 -> 乘 ratio -> 钳制。
Quad MapQuadToInput(const Quad& q, const DetPlan& plan);

// ---------- 裁剪 / 分类 / 识别张量 ----------
// 透视裁剪（双线性、边缘复制），cropH/cropW>=1.5 时逆时针旋 90 度；quad 为 padded 帧坐标。
PixImage WarpQuadCrop(const PixImage& padded, const Quad& q);
// 180 度旋转（分类判 180 时用）。
PixImage Rotate180(const PixImage& img);

// 分类张量：按高 H 等比缩放后右补 0；尺寸由模型自报形状传入（v4 为 48x192，v5 为 80x160）。
std::vector<float> BuildClsTensor(const PixImage& crop, int imgH = 48, int imgW = 192);
// 识别张量：高 imgH（48），宽 ceil(imgH*w/h) 钳制、右补 0；outImgW 返回张量宽。
std::vector<float> BuildRecTensor(const PixImage& crop, int& outImgW, int imgH = 48);

// ---------- CTC 解码 ----------
// probs 为 T x C（已 softmax）；字符表 0=blank、1..N=dict、N+1=空格；贪心去重去 blank，置信度为选中步概率均值。
struct CtcResult {
    std::wstring text;
    double conf = 0.0;
};
CtcResult CtcGreedyDecode(const float* probs, int T, int C,
                          const std::vector<std::wstring>& dict);
