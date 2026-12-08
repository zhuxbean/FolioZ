#pragma once
// 组件包引擎：PP-OCR（v4 默认 / v5 可选）+ ONNX Runtime 推理；ORT 动态加载、不链接导入库，缺失时报不可用。
// 前后处理在 ocrpipe.*，本文件只管会话与调度；参数对齐 rapidocr-onnxruntime 1.4.4（见 ocrpipe.h）。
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
    // DLL 与三模型齐备（会话懒加载，失败由 Recognize 报错）。
    bool Available() const override;
    bool Recognize(const PixImage& img, OcrPageResult& out, std::wstring& err) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
