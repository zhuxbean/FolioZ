#pragma once
// OcrBatch：批量 OCR 数据层——JSON 序列化、按书缓存、忽略区域、目录页解析、txt/md 拼装。
#include <string>
#include <vector>

#include "datcodec.h" // TocEntry
#include "ocr.h"

// 一页批量结果：OcrPageResult + 导出页图信息（文字层坐标按 pageImg/img 之比换算）。
struct OcrBatchPage {
    OcrPageResult res;
    int pageImgW = 0, pageImgH = 0;
    double dpiX = 300.0, dpiY = 300.0;
    int variant = 0; // 产出引擎变体：4/5 = 组件包，0 = 系统/其他
};

// ---------- JSON（jsonl schema 的单一出处） ----------
// 一页 = 一个 JSON 对象（UTF-8 单行）：page/src/imgW/imgH/pageImgW/pageImgH/dpiX/dpiY/engine/variant/vertical/lines；jsonl 每页一行、按页升序。
std::string SerializeBatchPageJson(const OcrBatchPage& p);
bool ParseBatchPageJson(const std::string& utf8, OcrBatchPage& out);
std::string BuildJsonl(const std::vector<OcrBatchPage>& pages);

// ---------- 按书缓存（断点续跑） ----------
// 缓存目录 <程序目录>/ocrdata/<书键>/（书键 = 归一路径的 FNV-1a 64 位十六进制）；meta.txt 记 book/variant/version/pages/meta/fingerprint，每页一份 p%04d.json。
std::wstring OcrBookKey(const std::wstring& bookPath);
std::wstring OcrCacheDir(const std::wstring& baseDir, const std::wstring& bookPath);
// 逐级建目录（各级已存在不算失败）；成败由调用方查目录属性另行确认。
void EnsureDir(const std::wstring& path);
// meta 版本：1 = 只有 book/variant/version/pages；2 = 另加 meta= 与 fingerprint=；无 meta 行读为 1。
inline constexpr int kOcrCacheMetaVersion = 2;
struct OcrCacheMeta {
    std::wstring bookPath;
    int variant = 0;
    std::wstring packVersion;
    int pageCount = 0;
    int metaVersion = 1;      // 读入的格式版本（旧文件 = 1）
    std::wstring fingerprint; // 内容指纹（v2 起，v1 恒空）
};
bool SaveOcrCacheMeta(const std::wstring& dir, const OcrCacheMeta& meta);
bool LoadOcrCacheMeta(const std::wstring& dir, OcrCacheMeta& meta);
// 内容指纹：书本体（大小+修改时间）＋管线签名＋旋转＋忽略区域的 FNV-1a 混合；断点认账必须指纹一致。
std::wstring ComputeOcrFingerprint(const std::wstring& bookPath, const std::string& pipeSig,
                                   int rot, const std::wstring& ignoreStr);
// 断点认账：v2 且变体/包版本/总页数/指纹全一致才可续跑。
bool OcrCacheMetaMatches(const OcrCacheMeta& stored, const OcrCacheMeta& want);
// 整本 OCR 汇总文案（纯函数）；outputsAllFailed 时首行不报「完成」，cacheSaveFails > 0 时注明。
std::wstring BuildOcrRunSummary(bool cancel, int doneCount, int fresh, int skipped,
                                int failedPages, const std::wstring& lastErr,
                                const std::vector<std::wstring>& made,
                                const std::vector<std::wstring>& failedOutputs,
                                bool outputsAllFailed, const std::wstring& baseName,
                                int cacheSaveFails);
bool SaveOcrCachedPage(const std::wstring& dir, const OcrBatchPage& p);
bool LoadOcrCachedPage(const std::wstring& dir, int dispPage, OcrBatchPage& out);

// ---------- 忽略区域 ----------
// 矩形以源页千分比表示（∈[0,1000]）；INI 串格式："x0,y0,x1,y1;…"。
struct IgnoreRect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool operator==(const IgnoreRect& o) const {
        return x0 == o.x0 && y0 == o.y0 && x1 == o.x1 && y1 == o.y1;
    }
};
std::wstring FormatIgnoreRects(const std::vector<IgnoreRect>& rects);
bool ParseIgnoreRects(const std::wstring& s, std::vector<IgnoreRect>& out);
// 剔除与忽略区交叠 >= 自身面积 50% 的行（行框先映回源页坐标）；blocks 不在此重建。
int FilterIgnoredLines(OcrPageResult& res, const std::vector<IgnoreRect>& regions);

// ---------- 目录页解析 ----------
// 目录页解析（单栏；多栏只标记疑似）：行尾数字为页码并剥除引导符；只有页码的行补给上一条；标题续行并入上一条，无页码条目用下/上一条页码回填（再无则 1）。
// 层级：编号优先（章=1、节=2、点分段数、N、=1、（N）=2），无编号按缩进/行高推断，最后防跳级钳制。
// page 为印刷页码（写回时统一加偏移）；field5 恒 5（PageType 存储值，与页码无关）。
struct TocParseOut {
    std::vector<TocEntry> entries;
    bool multiColumnSuspected = false;
};
TocParseOut ParseTocFromOcr(const OcrPageResult& res);

// ---------- txt / md 导出 ----------
std::wstring BuildTxtExport(const std::vector<OcrBatchPage>& pages);
std::wstring BuildMdExport(const std::vector<OcrBatchPage>& pages);
