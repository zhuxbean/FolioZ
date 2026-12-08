#pragma once
// OCR 子系统（三期第一块）：引擎抽象 + 结果结构 + 纯逻辑（进 uvzcore 供原生测试）。
//
// 结果结构契约（下一块「可搜索 PDF / jsonl / 目录页生成目录」直接吃此结构）：
// - OcrPageResult 对应一个显示页（disp）的一次识别；imgW/imgH 是送入引擎的
//   页面图（全分辨率、已过二期管线、含旋转）尺寸，lines[].box 坐标以该图
//   左上为原点、单位为该图像素（半开区间 [x0,x1)×[y0,y1)）。
// - lines 已按阅读序排列（line.order == 下标）；line.blockId 指向 blocks，
//   blocks 按阅读序排列，block.paraId == block 下标（本轮一段一 block，
//   段落合并初版即在此赋值；后续块若引入更细的文块/段落两级划分，只许
//   追加字段，不改既有字段语义）。
// - line.conf 为 0..1 的置信度；引擎不提供时（如 Windows 系统 OCR）为
//   -1，表示「未知」——UI 的低置信低亮只对 conf>=0 且低于阈值者生效。
// - line.vertical 表示该行是否为竖排（列）文本；result.vertical 为整页
//   判定（多数行竖排时为真），阅读序与段落合并按此选择方向规则。
// - 坐标回原图：result.xform 把 lines 的坐标（OCR 输入图坐标系）映射回
//   原始源页图坐标系（未旋转、未过管线）。MapBoxToSource 做此换算；
//   其中纠斜/展平的亚度级像素重映射不做逆变换（回原图坐标为近似值，
//   误差在数像素内——可搜索 PDF 的文字层应优先用 OCR 输入图坐标系，
//   它与导出页面图同系；原图坐标供与原图对照的场景使用）。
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

// OCR 输入图坐标 -> 原始源页图坐标的换算记录（在 RenderPageFullRes 处与
// 渲染同源生成：旋转 -> 管线裁边偏移 -> 分割偏移，另加 OCR 前的等比缩小）。
struct OcrCoordXform {
    double inScale = 1.0; // OCR 输入图 = 全分辨率显示页图 × inScale（DownscaleTo 后 <1）
    int offX = 0, offY = 0; // 全分辨率显示页图原点在「旋转后源图」中的偏移（裁边+分割）
    int rotDeg = 0;         // 源图被顺时针旋转的角度（0/90/180/270）
    int rotW = 0, rotH = 0; // 旋转后源图尺寸
    int srcW = 0, srcH = 0; // 原始源页图尺寸
};

// OCR 框（输入图坐标）-> 源页图坐标（四角换算后取外接框，结果钳制进源图范围）。
OcrBox MapBoxToSource(const OcrCoordXform& xf, const OcrBox& b);
// 源页图坐标 -> OCR 输入图坐标（正向，供测试往返校验与后续块贴回文字层）。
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
// 阅读序排序（原地重排 lines 并回填 order）：横排 = 自上而下分行组、组内
// 自左而右；竖排 = 自右而左分列组、列内自上而下。分组容差 = 中位行高
// （竖排时为中位列宽）的 0.5 倍，与基准脚本 bench_ocr.py 同口径。
void SortReadingOrder(std::vector<OcrLine>& lines, bool vertical);
// 段落合并初版（在 SortReadingOrder 之后调用）：相邻两行并入同段的条件 =
// 行间净距 <= 中位行高 ×1.6，且横向衔接合理（下一行行首不超出上一行行尾
// 右侧、缩进差 < 中位行高 ×1.2；竖排时镜像为纵向口径）。赋值 line.blockId
// 并生成 blocks（一段一 block，box 为并集，paraId == block 下标）。
void MergeParagraphs(OcrPageResult& r);
// 结果纯文本（复制/导出用）：段内行直接相连（同一逻辑行的视觉折行，
// CJK 口径，横竖排同），段间以空行（CRLF+CRLF）分隔；blocks 为空时
// 退化为逐行 CRLF 相接。
std::wstring BuildPlainText(const OcrPageResult& r);
// OCR 输入限幅：最长边超过 maxDim 时给出等比缩小后的尺寸与系数（与
// DownscaleTo 的盒采样口径配合；不放大）。
void CalcOcrDownscale(int w, int h, int maxDim, int& outW, int& outH, double& scale);

// ---------- 引擎抽象 ----------
enum class OcrEngineKind { None, System, Pack };

struct IOcrEngine {
    virtual ~IOcrEngine() = default;
    virtual OcrEngineKind Kind() const = 0;
    virtual std::wstring DisplayName() const = 0; // UI 显示名（含语言/版本信息）
    virtual bool Available() const = 0;
    // 识别一页（img 为 OCR 输入图，坐标契约见文件头）。disp/src 与 xform 由
    // 调用方在成功后回填进 out（引擎只产 lines 与 vertical 判定）。
    virtual bool Recognize(const PixImage& img, OcrPageResult& out, std::wstring& err) = 0;
};

// 组件包实体引擎（PP-OCR + ONNX Runtime）在 ocrort.h 的 PackOcrEngine
// （三期第二块接入，替换第一块的探测桩）。

// ---------- 组件包探测 ----------
// 组件包目录：<程序目录>/ocrpack/，内含 version.txt（首行形如 "1.0"，
// 主版本须等于 kOcrPackMajor 才认）。探测只认目录+版本文件存在且可解析。
inline constexpr const wchar_t* kOcrPackDirName = L"ocrpack";
inline constexpr const wchar_t* kOcrPackVersionFile = L"version.txt";
inline constexpr int kOcrPackMajor = 1;

struct OcrPackProbe {
    bool present = false;      // 目录与版本文件齐备且主版本匹配
    bool dirExists = false;    // 仅目录存在（用于 UI 区分「未安装/版本不对」）
    std::wstring version;      // 解析出的版本串（解析失败为空）
    bool v5Present = false;    // models-v5/ 三件套齐全（三期第二块追加）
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
// 版本串解析：接受 "1" / "1.0" / "1.0.3"（可带前后空白与尾随说明文字中的
// 首个版本号），输出主/次版本。纯函数。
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
// 纯汇总：按变体偏好选活动引擎——组件包（v4/v5）优先于系统 OCR；
// 指定变体不可用时回落并在状态文案里注明；都无则 None 并给出明示文案。
OcrEngineStatus SummarizeOcrEngines(const OcrPackProbe& pack, bool systemAvailable,
                                    const std::wstring& systemName,
                                    OcrVariantPref pref = OcrVariantPref::Auto);
