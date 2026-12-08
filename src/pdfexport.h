#pragma once
// PdfExport：整本/区间转 PDF（图片版），手写 PDF 写出，无第三方库。
// 页尺寸 = 图像像素 ÷ DPI × 72（DPI 取图像内嵌值，无则 300）；
// JPEG 页图直接嵌入原流不重编码；非 JPEG 页经注入的转码回调转 JPEG 质量 90；
// 书签由 BookContents.dat 层级生成、页码按页序列对齐；标题/作者取 BookInfo。
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "booksource.h"

struct PdfImageInfo {
    int width = 0;
    int height = 0;
    double dpiX = 300.0;
    double dpiY = 300.0;
    int components = 3; // JPEG SOF 分量数：1 灰度 / 3 RGB / 4 CMYK
    bool isJpeg = false;
};

// 纯字节解析 JPEG（尺寸/JFIF DPI/分量）与 PNG（IHDR 尺寸/pHYs DPI）。
// 认不出格式返回 false；PNG 时 isJpeg=false 但尺寸/DPI 有效。
bool ProbeImageInfo(const std::vector<uint8_t>& bytes, PdfImageInfo& info);

// 非 JPEG 页转码回调（GUI 侧以 WIC 实现）：把页图字节转成 JPEG，info 回填尺寸/DPI。
using PdfTranscodeFn =
    std::function<bool(const std::vector<uint8_t>& in, std::vector<uint8_t>& outJpeg,
                       PdfImageInfo& info)>;

struct PdfExportOptions {
    size_t from = 0; // 页序列下标闭区间
    size_t to = 0;
    PdfTranscodeFn transcode; // 可为空：遇非 JPEG 页报错
    // 每完成一页回调 (done, total)；返回 false = 取消（不留半成品文件）。
    std::function<bool(size_t done, size_t total)> progress;
};

// 把 book 的 [from, to] 页导出为 PDF 到 outPath（先写 .tmp，成功才换上，取消删临时文件）。
bool ExportPdf(Book& book, const std::wstring& outPath, const PdfExportOptions& opt,
               std::wstring& err);

// ---- 二期：由调用方逐页备好图像的导出（处理管线输出走此路） ----
struct PdfPageImage {
    std::vector<uint8_t> jpeg; // 必须是 JPEG 流（管线输出由 GUI 侧 WIC 编码）
    PdfImageInfo info;         // width/height/dpi/components 必备
};
struct PdfOutlineItem {
    std::wstring title;
    int depth = 1; // 1 起
    int page = 0;  // 输出页序（0 起）
};
// pages 为已编码页图（顺序即页序）；outline 可为空。落盘纪律同 ExportPdf。
bool ExportPdfFromImages(const std::wstring& outPath, const std::wstring& title,
                         const std::wstring& author, const std::vector<PdfPageImage>& pages,
                         const std::vector<PdfOutlineItem>& outline,
                         const std::function<bool(size_t, size_t)>& progress, std::wstring& err);
