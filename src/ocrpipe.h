#pragma once
// OcrPipe：PP-OCR（RapidOCR 口径）纯管线数学——与模型推理（ORT 会话）
// 解耦的全部前后处理，供组件包引擎（ocrort.cpp）调用、供原生测试覆盖。
// 参数口径逐项对齐定版基准所用 rapidocr-onnxruntime 1.4.4 的默认配置
// （见《三期OCR定版报告_v1.5.0》）：
//   主预处理 max 边 2000（reduce_max_side，round32 半偶舍入）/min 边 30；
//   letterbox 触发 h<=30 或 w/h>8，黑边上下各半；
//   检测 resize limit_type=min、limit_side_len=736；归一化 (x/255-0.5)/0.5；
//   DB 后处理 thresh=0.3、2x2 膨胀（源像素向右下扩）、box_thresh=0.5、
//   unclip_ratio=1.6、min_size=3（扩张后 sside>=5）；
//   方向分类 48x192、180 度概率 >0.9 才旋转；识别高 48、字典末尾空格；
//   CTC 贪心解码、行置信度=选中步概率均值、text_score=0.5 过滤。
// 颜色口径：模型按 BGR 喂数（基准经 PIL RGB->BGR）；PixImage 为 RGB，
// 本模块的张量构建统一做 R/B 交换。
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
// 四点框（顺序与 RapidOCR get_mini_boxes 一致：大体 [左上, 右上, 右下, 左下]，
// 精确规则见实现注释）。坐标为 double，帧间换算在调用方。
struct Quad {
    std::array<double, 8> p{}; // x0 y0 x1 y1 x2 y2 x3 y3
    double AabbW() const;
    double AabbH() const;
};
// prob: detH x detW 概率图（行主序）。返回检测框（已映射到 letterbox 后
// 帧坐标，即 padded 帧），顺序同 RapidOCR（未排序）。
std::vector<Quad> DbPostProcess(const std::vector<float>& prob, int detW, int detH,
                                const DetPlan& plan);

// 把 padded 帧的框映回输入图帧：去 letterbox 偏移 -> 乘 ratio -> 钳制。
Quad MapQuadToInput(const Quad& q, const DetPlan& plan);

// ---------- 裁剪 / 分类 / 识别张量 ----------
// 透视裁剪（双线性采样、边缘复制），cropH/cropW>=1.5 时逆时针旋 90 度
// （numpy rot90 口径，与 RapidOCR 一致）。quad 为 padded 帧坐标。
PixImage WarpQuadCrop(const PixImage& padded, const Quad& q);
// 180 度旋转（分类判 180 时用）。
PixImage Rotate180(const PixImage& img);

// 分类张量：3xHxW，图按高 H 等比缩放后右补 0（归一化后空间补零）。
// v4 分类模型为 48x192；v5（PP-LCNet）为 80x160——尺寸由引擎按模型
// 自报输入形状传入（见 ocrort 的会话初始化查询）。
std::vector<float> BuildClsTensor(const PixImage& crop, int imgH = 48, int imgW = 192);
// 识别张量：高 imgH（两代 rec 均为 48），宽按 max(320/48, w/h) 定
// 上限、实际宽 ceil(imgH*w/h) 钳制，右补 0。outImgW 返回张量宽。
std::vector<float> BuildRecTensor(const PixImage& crop, int& outImgW, int imgH = 48);

// ---------- CTC 解码 ----------
// probs: T x C 行主序（已 softmax）。字符表规则：0=blank，1..N=dict，
// N+1=空格（字典末尾追加，与 PP-OCR 口径一致）。贪心去重去 blank，
// 置信度 = 选中步最大概率均值（无选中时 0）。
struct CtcResult {
    std::wstring text;
    double conf = 0.0;
};
CtcResult CtcGreedyDecode(const float* probs, int T, int C,
                          const std::vector<std::wstring>& dict);
