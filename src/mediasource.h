#pragma once
// 媒体文件来源（一期收尾）：多页 TIFF、PDF、DjVu。
// - TIFF：WIC 解码器逐帧为页，ReadPage 把该帧转码为 PNG 字节交回统一读链。
// - PDF：页结构（页数/MediaBox）由自有轻量解析给出（经典 xref 与常见
//   压缩对象流都能数页）；像素渲染经宿主注册的钩子走 Windows.Data.Pdf，
//   未注册/不可用时 ReadPage 返回 false（书可打开、页图缺失，不崩）。
// - DjVu：见 OpenDjvuBook 的说明（阻塞时明确报错，不假装支持）。
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "booksource.h"

std::unique_ptr<Book> OpenTiffBook(const std::wstring& path, std::wstring& err);
std::unique_ptr<Book> OpenPdfBook(const std::wstring& path, std::wstring& err);
std::unique_ptr<Book> OpenDjvuBook(const std::wstring& path, std::wstring& err);

// PDF 渲染钩子：把 path 的第 pageIndex 页（0 起）按页尺寸（pt）渲染到
// destWidth 像素宽，输出 PNG 字节。宿主（exe）在启动时注册 WinRT 实现。
using PdfRenderFn = std::function<bool(const std::wstring& path, int pageIndex,
                                       double pageWPt, double pageHPt, int destWidth,
                                       std::vector<uint8_t>& outPng)>;
void RegisterPdfRenderer(PdfRenderFn fn);
bool HasPdfRenderer();

// PDF 异步渲染宿主（视图通道）：宿主在专用渲染线程上排队渲染，完成时
// 在渲染线程上调用 notify(cookie)（回调只许做 PostMessage 级动作），
// 结果 PNG 字节经 take(cookie) 取走（一次性）。cancelPending 丢弃尚未
// 开始的可丢弃（视图）请求。宿主未注册时视图通道整体不可用。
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

// PDF 页数与文档 MediaBox 的轻量解析（供 PdfBook 与原生测试共用）。
// 页数取 /Type /Pages 的 /Count 最大值；找不到时数 /Type /Page 对象
// （含 FlateDecode 流内）。失败（不是 PDF / 数不出）返回 0。
// outMediaW/H 可为空；无 MediaBox 时回填 Letter 612×792。
int PdfCountPages(const uint8_t* data, size_t len, double* outMediaW, double* outMediaH);
