#pragma once
// 可搜索 PDF 写入器：页图在上、不可见文字层在下（按 OCR 行框定位）。
// 自有手写 PDF（与 pdfexport.cpp 同一套对象/xref 纪律，不引第三方库）。
// 文字层用 Type0/CIDFontType2 + Identity-H + ToUnicode CMap：字形宽度
// 统一 1000（/DW），每行以 Tz 横向缩放把文本拉满行框宽，字号 = 行框高；
// 渲染模式 3（不可见）只供检索/复制，不参与显示。字体程序不嵌入
// （检索不依赖字形渲染；主流阅读器对无嵌入的 Identity-H 字体抽取
// 文本走 ToUnicode，实证见 smoke-v160）。
#include <cstdint>
#include <string>
#include <vector>

#include "ocr.h"
#include "pdfexport.h" // PdfImageInfo

struct SearchPdfPage {
    std::vector<uint8_t> jpeg; // 页图字节（JPEG）
    PdfImageInfo info;         // 页图宽高/DPI（DPI 决定页尺寸 pt）
    const OcrPageResult* res = nullptr; // 文字层来源（nullptr = 纯图页）
};

bool WriteSearchablePdf(const std::wstring& outPath, const std::wstring& title,
                        const std::wstring& author,
                        const std::vector<SearchPdfPage>& pages, std::wstring& err);
