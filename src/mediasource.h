#pragma once
// 媒体来源：TIFF（WIC 逐帧转 PNG）、PDF（自有解析数页，渲染走宿主钩子）、DjVu。
// PDF 渲染钩子未注册时 ReadPage 返回 false，书可打开、页图缺失。
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "booksource.h"

std::unique_ptr<Book> OpenTiffBook(const std::wstring& path, std::wstring& err);
std::unique_ptr<Book> OpenPdfBook(const std::wstring& path, std::wstring& err);
std::unique_ptr<Book> OpenDjvuBook(const std::wstring& path, std::wstring& err);

// PDF 渲染钩子：渲染第 pageIndex 页（0 起）到 destWidth 像素宽，输出 PNG；宿主启动时注册。
using PdfRenderFn = std::function<bool(const std::wstring& path, int pageIndex,
                                       double pageWPt, double pageHPt, int destWidth,
                                       std::vector<uint8_t>& outPng)>;
void RegisterPdfRenderer(PdfRenderFn fn);
bool HasPdfRenderer();

// PDF 异步渲染宿主：专用线程排队渲染，notify 回调只许 PostMessage 级动作，结果经 take 一次性取走。
struct PdfAsyncHost {
    std::function<uint64_t(const std::wstring& path, int pageIndex, int destWidth,
                           void (*notify)(uint64_t))>
        request;
    std::function<bool(uint64_t cookie, std::vector<uint8_t>& outPng)> take;
    std::function<void()> cancelPending;
};
void RegisterPdfAsyncHost(PdfAsyncHost host);
bool PdfAsyncTake(uint64_t cookie, std::vector<uint8_t>& outPng);
void PdfAsyncCancelPending();

// PDF 页数/MediaBox 轻量解析：取 /Count 最大值，无则数 /Type /Page（含压缩流内）；失败返回 0，无 MediaBox 回填 Letter 612×792。
int PdfCountPages(const uint8_t* data, size_t len, double* outMediaW, double* outMediaH);
