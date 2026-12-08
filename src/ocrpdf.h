#pragma once
// 可搜索 PDF：页图在上、不可见文字层在下（渲染模式 3，只供检索/复制）。
// 文字层用 Type0/CIDFontType2 + Identity-H + ToUnicode，字宽统一 1000，Tz 拉满行框宽，字号 = 行框高；字体不嵌入。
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
