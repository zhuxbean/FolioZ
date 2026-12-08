#pragma once
// Windows.Data.Pdf 渲染服务注册入口（见 pdfwinrt.cpp）；未链接/不可用时 PDF 书仍可打开（页图读不到）。
void RegisterWinRtPdfRenderer();
