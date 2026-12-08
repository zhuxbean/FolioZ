#pragma once
// Windows 系统 OCR 服务（Windows.Media.Ocr，C++/WinRT，仅主程序链接）。
// 架构与 pdfwinrt 完全同构：进程级专用 MTA 服务线程独占引擎对象，所有
// WinRT .get() 只出现在该线程上；调用方经同步槽等待（等待带消息泵，
// 单向依赖、无死锁环）。运行时不可用（如 Wine 无 WinRT OCR 运行时）时
// 探测返回 false、识别逐个快速失败——UI 据此明示「系统 OCR 不可用」。
#include <cstdint>
#include <memory>
#include <string>

#include "ocr.h"

struct WinOcrProbe {
    bool available = false;
    std::wstring engineName; // 例：L"Windows 系统 OCR（简体中文）"
    std::wstring langTag;    // 实际选用的识别语言 BCP47 标签
    bool cjk = false;        // 选用语言是否为中日韩（决定合成行文本的词间空格口径）
    uint32_t maxDim = 0;     // 引擎 MaxImageDimension（0 = 未知）
};

// 探测系统 OCR（结果进程内缓存；首调在服务线程上真实创建引擎验证）。
bool ProbeWinOcr(WinOcrProbe& out);
// 识别一页（img 为 OCR 输入图）。成功时 out.lines 已按引擎原始顺序填好
// （阅读序/段落合并由调用方用 ocr.cpp 纯逻辑统一处理），out.vertical 已
// 按几何判定。失败时 err 给出可读原因。
bool WinOcrRecognize(const PixImage& img, OcrPageResult& out, std::wstring& err);

// IOcrEngine 适配（主程序经引擎抽象统一调用；内部走上面的探测/识别）。
std::unique_ptr<IOcrEngine> CreateSystemOcrEngine();
