#pragma once
// Windows.Data.Pdf 渲染服务的注册入口（实现于 pdfwinrt.cpp，C++/WinRT）。
// 注册后 mediasource 同时获得同步渲染钩子（导出/打印/自检用）与异步
// 视图通道（专用渲染线程排队渲染、完成回调、结果取走）。仅主程序链接
// 该 TU；未链接/运行时不可用时 PDF 书仍可打开（页图读不到）。
void RegisterWinRtPdfRenderer();
