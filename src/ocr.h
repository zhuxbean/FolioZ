#pragma once
// OCR：引擎抽象、结果结构与纯逻辑。
// OcrPageResult 对应一个显示页；坐标以 OCR 输入图左上为原点、像素半开区间；lines 按阅读序，block.paraId == block 下标。
// conf 为 0..1，引擎不提供时 -1（未知）；vertical 表示竖排。
// xform 把输入图坐标映射回源页图（纠斜/展平不做逆变换，为近似值）；文字层优先用输入图坐标。
#include <cstdint>
#include <string>
#include <vector>

#include "imgpipe.h" // PixImage

// ---------- 基础结构 ----------
struct OcrBox {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0; // 半开区间
    int W() const { return x1 - x0; }
    int H() const { return y1 - y0; }
    bool Empty() const { return x1 <= x0 || y1 <= y0; }
};

struct OcrWord {
    OcrBox box;
    std::wstring text;
    float conf = -1.0f; // -1 = 引擎未提供
};

struct OcrLine {
    OcrBox box;
    std::wstring text;
    float conf = -1.0f;       // -1 = 引擎未提供
    std::vector<OcrWord> words; // 引擎不给词级结果时为空（如 PP-OCR 只有行级）
    bool vertical = false;      // 该行（列）为竖排文本
    int blockId = -1;           // 所属 block 下标（MergeParagraphs 后赋值）
    int order = 0;              // 阅读序（SortReadingOrder 后 == 在 lines 中的下标）
};

struct OcrBlock {
    OcrBox box;                    // 所属各行框的并集
    std::vector<int> lineIdx;      // lines 下标，按阅读序
    int paraId = -1;               // 段落号（本轮 == block 下标）
};

// 输入图坐标 -> 源页图坐标的换算记录（旋转、裁边/分割偏移、OCR 前等比缩小）。
struct OcrCoordXform {
    double inScale = 1.0; // OCR 输入图 = 全分辨率显示页图 × inScale（DownscaleTo 后 <1）
    int offX = 0, offY = 0; // 全分辨率显示页图原点在「旋转后源图」中的偏移（裁边+分割）
    int rotDeg = 0;         // 源图被顺时针旋转的角度（0/90/180/270）
    int rotW = 0, rotH = 0; // 旋转后源图尺寸
    int srcW = 0, srcH = 0; // 原始源页图尺寸
};

// OCR 框（输入图坐标）-> 源页图坐标（四角换算后取外接框，结果钳制进源图范围）。
OcrBox MapBoxToSource(const OcrCoordXform& xf, const OcrBox& b);
// 源页图坐标 -> OCR 输入图坐标（正向）。
OcrBox MapBoxFromSource(const OcrCoordXform& xf, const OcrBox& b);

struct OcrPageResult {
    int dispPage = -1;   // 显示页下标
    int srcPage = -1;    // 源页下标
    int imgW = 0, imgH = 0; // OCR 输入图尺寸
    std::vector<OcrLine> lines;
    std::vector<OcrBlock> blocks;
    bool vertical = false; // 整页竖排判定
    std::wstring engineName; // 产出该结果的引擎显示名
    OcrCoordXform xform;     // 回原图坐标的换算记录
};

// ---------- 纯逻辑 ----------
// 词框并集（系统 OCR 只给词级框，行框由此合成）。
OcrBox UnionBoxes(const std::vector<OcrWord>& words);
// 由词合成行文本：CJK 语言词间不加空格，其余以单空格连接。
std::wstring ComposeLineText(const std::vector<OcrWord>& words, bool cjk);
// 整页竖排判定：行（列）框高 > 2×宽 的行占比 >= 60% 时为真。
bool DetectVerticalPage(const std::vector<OcrLine>& lines);
// 阅读序排序：横排自上而下、组内自左而右；竖排自右而左、列内自上而下；分组容差 = 中位行高（竖排为列宽）的 0.5 倍。
void SortReadingOrder(std::vector<OcrLine>& lines, bool vertical);
// 段落合并（SortReadingOrder 后调用）：净距 <= 中位行高×1.6 且衔接合理才并段（竖排镜像）；生成 blocks，一段一 block。
void MergeParagraphs(OcrPageResult& r);
// 结果纯文本：段内行直连，段间空行分隔；blocks 为空时逐行 CRLF 相接。
std::wstring BuildPlainText(const OcrPageResult& r);
// OCR 输入限幅：最长边超过 maxDim 时等比缩小，不放大。
void CalcOcrDownscale(int w, int h, int maxDim, int& outW, int& outH, double& scale);

// ---------- 引擎抽象 ----------
enum class OcrEngineKind { None, System, Pack };

struct IOcrEngine {
    virtual ~IOcrEngine() = default;
    virtual OcrEngineKind Kind() const = 0;
    virtual std::wstring DisplayName() const = 0; // UI 显示名（含语言/版本信息）
    virtual bool Available() const = 0;
    // 识别一页；disp/src 与 xform 由调用方回填，引擎只产 lines 与 vertical。
    virtual bool Recognize(const PixImage& img, OcrPageResult& out, std::wstring& err) = 0;
};

// 组件包引擎 PackOcrEngine 见 ocrort.h。

// ---------- 组件包探测 ----------
// 组件包目录 <程序目录>/ocrpack/，version.txt 主版本须等于 kOcrPackMajor 才认。
inline constexpr const wchar_t* kOcrPackDirName = L"ocrpack";
inline constexpr const wchar_t* kOcrPackVersionFile = L"version.txt";
inline constexpr int kOcrPackMajor = 1;

struct OcrPackProbe {
    bool present = false;      // 目录与版本文件齐备且主版本匹配
    bool dirExists = false;    // 仅目录存在（用于 UI 区分「未安装/版本不对」）
    std::wstring version;      // 解析出的版本串（解析失败为空）
    bool v5Present = false;    // models-v5/ 三件套齐全
};

// 组件包内一套模型三件套的探测（variant: 4 = models/，5 = models-v5/）。
struct PackModelSet {
    bool complete = false;
    std::wstring detPath;
    std::wstring clsPath;
    std::wstring recPath;
};
PackModelSet ProbePackModelSet(const std::wstring& packDir, int variant);

// 引擎变体偏好（设置项，持久化于 ReaderSettings.ocrVariant）。
enum class OcrVariantPref {
    Auto = 0,   // 组件包 v4 > 系统 OCR
    V4 = 1,     // 指定组件包 v4（缺包时回落系统 OCR 并在状态行注明）
    V5 = 2,     // 指定组件包 v5（缺 v5 模型时回落 v4 并注明）
    System = 3, // 指定系统 OCR（不可用时回落组件包并注明）
};
// 版本串解析：接受 "1"/"1.0"/"1.0.3"，输出主/次版本。
bool ParsePackVersion(const std::wstring& text, int& major, int& minor);
// 文件系统探测（Win32 API；baseDir 为程序目录，不带尾随斜杠亦可）。
OcrPackProbe ProbeOcrPack(const std::wstring& baseDir);

// ---------- 引擎状态汇总（UI 文案单一出处） ----------
struct OcrEngineStatus {
    OcrEngineKind active = OcrEngineKind::None; // 实际用于识别的引擎
    int activeVariant = 0;                      // Pack 时的模型变体：4 / 5
    std::wstring activeName;                    // 活动引擎显示名（无可用引擎时为空）
    std::wstring statusLine;                    // 一行状态文案（菜单/设置共用）
    OcrPackProbe pack;                          // 组件包探测结果
    bool systemAvailable = false;
    std::wstring systemName;
};
// 按偏好选活动引擎：组件包优先于系统 OCR，不可用时回落并在文案注明。
OcrEngineStatus SummarizeOcrEngines(const OcrPackProbe& pack, bool systemAvailable,
                                    const std::wstring& systemName,
                                    OcrVariantPref pref = OcrVariantPref::Auto);
