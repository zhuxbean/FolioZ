#pragma once
// OcrBatch：整本批量 OCR 的数据层（与 GUI 解耦）——单页结果的 JSON
// 序列化（= jsonl 导出的行 schema，也是断点缓存的落盘格式）、按书
// 缓存目录、忽略区域过滤、目录页解析、txt/md 导出文本拼装。
// 全部纯函数或薄文件 IO，供原生测试覆盖；批量调度与对话框在 main.cpp。
#include <string>
#include <vector>

#include "datcodec.h" // TocEntry
#include "ocr.h"

// 一页批量结果：OcrPageResult（res.imgW/imgH = OCR 输入图尺寸）+
// 导出页图信息（页图为全分辨率渲染图，尺寸/DPI 决定可搜索 PDF 的
// 页尺寸；文字层坐标由 res 行框按 pageImg/img 之比换算）。
struct OcrBatchPage {
    OcrPageResult res;
    int pageImgW = 0, pageImgH = 0;
    double dpiX = 300.0, dpiY = 300.0;
    int variant = 0; // 产出引擎变体：4/5 = 组件包，0 = 系统/其他
};

// ---------- JSON（jsonl schema 的单一出处） ----------
// 一页 = 一个 JSON 对象（UTF-8，单行）。字段：
//   page（显示页下标） src（源页下标） imgW imgH（OCR 输入图尺寸）
//   pageImgW pageImgH dpiX dpiY（导出页图） engine variant vertical
//   lines: [{box:[x0,y0,x1,y1], text, conf, v}]（坐标为 OCR 输入图帧）
// jsonl 文件 = 每页一行、按显示页升序、'\n' 分隔。
std::string SerializeBatchPageJson(const OcrBatchPage& p);
bool ParseBatchPageJson(const std::string& utf8, OcrBatchPage& out);
std::string BuildJsonl(const std::vector<OcrBatchPage>& pages);

// ---------- 按书缓存（断点续跑） ----------
// 目录：<程序目录>/ocrdata/<书键>/，书键 = NormalizePathKey 归一路径的
// FNV-1a 64 位十六进制。meta.txt（key=value）记 book/variant/version/
// pages，v1.6.4 起另有 meta=2 与 fingerprint=（内容指纹，见下）；每页
// 一份 p%04d.json（序号 = 显示页下标），格式同 jsonl 行。
std::wstring OcrBookKey(const std::wstring& bookPath);
std::wstring OcrCacheDir(const std::wstring& baseDir, const std::wstring& bookPath);
// 逐级建目录（各级已存在不算失败）；成败由调用方查目录属性另行确认。
void EnsureDir(const std::wstring& path);
// meta 格式版本：1 = v1.6.3 及以前（只有 book/variant/version/pages）；
// 2 = v1.6.4 起，加 meta= 与 fingerprint= 两行。旧文件无 meta 行 -> 读为 1。
inline constexpr int kOcrCacheMetaVersion = 2;
struct OcrCacheMeta {
    std::wstring bookPath;
    int variant = 0;
    std::wstring packVersion;
    int pageCount = 0;
    int metaVersion = 1;      // 读入的格式版本（旧文件 = 1）
    std::wstring fingerprint; // v2 起：内容指纹（ComputeOcrFingerprint），v1 恒空
};
bool SaveOcrCacheMeta(const std::wstring& dir, const OcrCacheMeta& meta);
bool LoadOcrCacheMeta(const std::wstring& dir, OcrCacheMeta& meta);
// 内容指纹（16 位十六进制）：书文件本体（文件 = 大小+修改时间；文件夹 =
// 逐条目 名+大小+修改时间）＋管线签名＋旋转＋忽略区域串的 FNV-1a 混合。
// 同路径换书、改管线/旋转/忽略区域都会使指纹变化——断点认账必须指纹
// 一致，防止静默混用旧识别结果（v1.6.4 C3）。
std::wstring ComputeOcrFingerprint(const std::wstring& bookPath, const std::string& pipeSig,
                                   int rot, const std::wstring& ignoreStr);
// 断点认账：格式须为 v2 且 变体/包版本/总页数/指纹 全一致才可续跑。
bool OcrCacheMetaMatches(const OcrCacheMeta& stored, const OcrCacheMeta& want);
// 整本 OCR 跑完后的汇总行文案（纯函数，主程序与测试共用同一实现）。
// made/failedOutputs = 成功/失败的输出格式名（顺序即展示顺序）；
// outputsAllFailed = 有输出被勾选但全部失败——此时首行不报「完成」；
// cacheSaveFails > 0 时如实注明断点保存失败次数（v1.6.4 A2/B4）。
std::wstring BuildOcrRunSummary(bool cancel, int doneCount, int fresh, int skipped,
                                int failedPages, const std::wstring& lastErr,
                                const std::vector<std::wstring>& made,
                                const std::vector<std::wstring>& failedOutputs,
                                bool outputsAllFailed, const std::wstring& baseName,
                                int cacheSaveFails);
bool SaveOcrCachedPage(const std::wstring& dir, const OcrBatchPage& p);
bool LoadOcrCachedPage(const std::wstring& dir, int dispPage, OcrBatchPage& out);

// ---------- 忽略区域 ----------
// 矩形以「源页千分比」表示（x0,y0,x1,y1 ∈ [0,1000]），与具体页像素
// 尺寸无关；与二期裁边同属源页坐标系。INI 串格式："x0,y0,x1,y1;…"。
struct IgnoreRect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool operator==(const IgnoreRect& o) const {
        return x0 == o.x0 && y0 == o.y0 && x1 == o.x1 && y1 == o.y1;
    }
};
std::wstring FormatIgnoreRects(const std::vector<IgnoreRect>& rects);
bool ParseIgnoreRects(const std::wstring& s, std::vector<IgnoreRect>& out);
// 剔除与任一忽略区交叠面积 >= 自身面积 50% 的行（行框先经 xform 映回
// 源页坐标再按千分比比对）。返回剔除行数；blocks 不在此重建（调用方
// 随后走 SortReadingOrder + MergeParagraphs 或自行重建）。
int FilterIgnoredLines(OcrPageResult& res, const std::vector<IgnoreRect>& regions);

// ---------- 目录页解析 ----------
// 初版规则（单栏目录；多栏只给疑似标记，不做栏切分）：
//  1) 行尾页码：行文本尾部的阿拉伯数字（可含全角）为页码，其前的
//     点线引导符（. ． · … ─ - — 与空格）从标题尾部剥除；
//  2) 只有引导符+页码的行：页码补给上一条尚无页码的条目；
//  3) 标题续行：上一条目页码尚待定、本行无编号前缀时并入上一条目——
//     无页码行直接续标题；带页码行在与上一行紧邻（行距 <= 1.2 倍中位
//     行高）时视为长标题折行的末行，续标题并落其页码。不满足续行
//     条件的无页码行自成条目、页码待定，解析结束后用下一条目的页码
//     回填（无下一条则用上一条，再无则 1）；
//  4) 层级推断：编号优先——「第X章/篇/部/卷」=1、「第X节/讲」=2、
//     点分编号 1 / 1.1 / 1.1.1 的段数即层级、「N、」=1、「（N）」=2；
//     无编号时按缩进（行首 x 相对全页最小标题 x 的差，以 1.2 倍中位
//     行高为一级）推断，行高 >= 1.35 倍中位行高的大标题归 1 级；
//     最后做防跳级钳制（depth <= 前条 depth+1）。
//  条目的 page 为目录页上的印刷页码（写回时由对话框的「页码偏移」
//  统一调整到本书页序口径）；field5 恒取 5（存储值 = PageType 6 - 1，
//  与页码无关——真实书逐行实证恒为原始值 6，v1.6.4 修 A1）。
struct TocParseOut {
    std::vector<TocEntry> entries;
    bool multiColumnSuspected = false;
};
TocParseOut ParseTocFromOcr(const OcrPageResult& res);

// ---------- txt / md 导出 ----------
std::wstring BuildTxtExport(const std::vector<OcrBatchPage>& pages);
std::wstring BuildMdExport(const std::vector<OcrBatchPage>& pages);
