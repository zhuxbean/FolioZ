#pragma once
// 组件包实体引擎：PP-OCR（v4 默认 / v5 变体）+ ONNX Runtime 进程内推理。
// ORT 以动态加载方式接入（ocrpack/onnxruntime.dll，LoadLibrary +
// OrtGetApiBase），主程序不链接 ORT 导入库：无组件包时零负担，DLL
// 缺失/版本不符时引擎如实报不可用。三段式管线（检测->方向分类->识别）
// 的全部前后处理在 ocrpipe.*（纯函数、可测），本文件只管会话与调度。
// 识别口径对齐定版基准 rapidocr-onnxruntime 1.4.4（参数见 ocrpipe.h）；
// v5 变体复用同一管线参数（近似口径，v5 定版数据出自 rapidocr 3.x，
// 其后处理细节略有差异——v5 仅作可选变体，不作定版默认）。
#include <memory>
#include <string>

#include "ocr.h"

class PackOcrEngine : public IOcrEngine {
public:
    // packDir: ocrpack 目录绝对路径；variant: 4 / 5；version: 探测版本串。
    PackOcrEngine(std::wstring packDir, int variant, std::wstring version);
    ~PackOcrEngine() override;
    PackOcrEngine(const PackOcrEngine&) = delete;
    PackOcrEngine& operator=(const PackOcrEngine&) = delete;

    OcrEngineKind Kind() const override { return OcrEngineKind::Pack; }
    std::wstring DisplayName() const override;
    // DLL 与三模型文件齐备（会话首次识别时懒加载，加载失败由
    // Recognize 如实报错，不在此处吞掉）。
    bool Available() const override;
    bool Recognize(const PixImage& img, OcrPageResult& out, std::wstring& err) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
