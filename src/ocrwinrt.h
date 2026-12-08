#pragma once
// Windows 系统 OCR 服务（Windows.Media.Ocr，仅主程序）：专用 MTA 线程独占引擎，WinRT .get() 只在该线程，调用方带消息泵等待。
// 运行时不可用时探测返回 false、识别快速失败。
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
// 识别一页；out.lines 为引擎原始顺序（阅读序/段落合并由调用方处理），out.vertical 已判定。
bool WinOcrRecognize(const PixImage& img, OcrPageResult& out, std::wstring& err);

// IOcrEngine 适配（主程序经引擎抽象统一调用；内部走上面的探测/识别）。
std::unique_ptr<IOcrEngine> CreateSystemOcrEngine();
