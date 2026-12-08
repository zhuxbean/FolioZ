#include "ocrort.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <vector>

#include "ocrpipe.h"
#include "third_party/onnxruntime/include/onnxruntime_c_api.h"

namespace {

std::wstring Utf8ToWide(const char* s) {
    if (!s) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(static_cast<size_t>(n) - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    return w;
}

// ---------- ORT 运行时（进程级单例，动态加载） ----------
struct OrtRt {
    HMODULE dll = nullptr;
    const OrtApi* api = nullptr;
    OrtEnv* env = nullptr;
    OrtAllocator* alloc = nullptr;
    int state = 0; // 0 未试 1 就绪 -1 失败（err 留因）
    std::wstring err;
};

OrtRt& Rt() {
    static OrtRt rt;
    return rt;
}

std::wstring OrtStatusText(OrtStatus* st) {
    OrtRt& rt = Rt();
    const char* msg = rt.api ? rt.api->GetErrorMessage(st) : "ONNX Runtime error";
    std::wstring w = Utf8ToWide(msg);
    if (rt.api) rt.api->ReleaseStatus(st);
    return w;
}

bool EnsureOrt(const std::wstring& packDir, std::wstring& err) {
    OrtRt& rt = Rt();
    if (rt.state == 1) return true;
    if (rt.state == -1) {
        err = rt.err;
        return false;
    }
    rt.state = -1;
    std::wstring dllPath = packDir + L"\\onnxruntime.dll";
    rt.dll = LoadLibraryW(dllPath.c_str());
    if (!rt.dll) {
        rt.err = L"无法加载组件包 onnxruntime.dll：" + dllPath;
        err = rt.err;
        return false;
    }
    using GetApiBaseFn = const OrtApiBase* (ORT_API_CALL*)(void);
    auto getBase = reinterpret_cast<GetApiBaseFn>(GetProcAddress(rt.dll, "OrtGetApiBase"));
    if (!getBase) {
        rt.err = L"onnxruntime.dll 缺少 OrtGetApiBase 导出";
        err = rt.err;
        return false;
    }
    rt.api = getBase()->GetApi(ORT_API_VERSION);
    if (!rt.api) {
        rt.err = L"onnxruntime.dll 不支持 API 版本 " + std::to_wstring(ORT_API_VERSION);
        err = rt.err;
        return false;
    }
    OrtStatus* st = rt.api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "folioz-ocr", &rt.env);
    if (st) {
        rt.err = L"ONNX Runtime 环境创建失败：" + OrtStatusText(st);
        err = rt.err;
        return false;
    }
    rt.api->GetAllocatorWithDefaultOptions(&rt.alloc);
    rt.state = 1;
    return true;
}

struct OrtSessionWrap {
    OrtSession* s = nullptr; // ORT C API 类型
    std::string inName;
    std::string outName;
    ~OrtSessionWrap() {
        if (s && Rt().api) Rt().api->ReleaseSession(s);
    }
};

bool CreateOrtSession(const std::wstring& path, OrtSessionWrap& out, std::wstring& err) {
    OrtRt& rt = Rt();
    OrtSessionOptions* opts = nullptr;
    OrtStatus* st = rt.api->CreateSessionOptions(&opts);
    if (st) {
        err = OrtStatusText(st);
        return false;
    }
    rt.api->SetIntraOpNumThreads(opts, 0); // 0 = ORT 默认（物理核数）
    rt.api->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL);
    st = rt.api->CreateSession(rt.env, path.c_str(), opts, &out.s);
    rt.api->ReleaseSessionOptions(opts);
    if (st) {
        err = L"模型加载失败（" + path + L"）：" + OrtStatusText(st);
        return false;
    }
    char* name = nullptr;
    if (!rt.api->SessionGetInputName(out.s, 0, rt.alloc, &name) && name) {
        out.inName = name;
        rt.api->AllocatorFree(rt.alloc, name);
    }
    name = nullptr;
    if (!rt.api->SessionGetOutputName(out.s, 0, rt.alloc, &name) && name) {
        out.outName = name;
        rt.api->AllocatorFree(rt.alloc, name);
    }
    if (out.inName.empty() || out.outName.empty()) {
        err = L"模型输入/输出名读取失败：" + path;
        return false;
    }
    return true;
}

bool RunSession(OrtSessionWrap& sess, const std::vector<float>& data,
                const std::vector<int64_t>& shape, std::vector<float>& outData,
                std::vector<int64_t>& outShape, std::wstring& err) {
    OrtRt& rt = Rt();
    OrtMemoryInfo* mem = nullptr;
    OrtStatus* st = rt.api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &mem);
    if (st) {
        err = OrtStatusText(st);
        return false;
    }
    OrtValue* inVal = nullptr;
    st = rt.api->CreateTensorWithDataAsOrtValue(
        mem, const_cast<float*>(data.data()), data.size() * sizeof(float), shape.data(),
        shape.size(), ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &inVal);
    rt.api->ReleaseMemoryInfo(mem);
    if (st) {
        err = OrtStatusText(st);
        return false;
    }
    const char* inNames[] = {sess.inName.c_str()};
    const char* outNames[] = {sess.outName.c_str()};
    OrtValue* outVal = nullptr;
    st = rt.api->Run(sess.s, nullptr, inNames, &inVal, 1, outNames, 1, &outVal);
    rt.api->ReleaseValue(inVal);
    if (st) {
        err = OrtStatusText(st);
        return false;
    }
    OrtTensorTypeAndShapeInfo* info = nullptr;
    st = rt.api->GetTensorTypeAndShape(outVal, &info);
    if (st) {
        rt.api->ReleaseValue(outVal);
        err = OrtStatusText(st);
        return false;
    }
    size_t nd = 0;
    rt.api->GetDimensionsCount(info, &nd);
    outShape.assign(nd, 0);
    if (nd) rt.api->GetDimensions(info, outShape.data(), nd);
    size_t total = 0;
    rt.api->GetTensorShapeElementCount(info, &total);
    float* p = nullptr;
    rt.api->GetTensorMutableData(outVal, reinterpret_cast<void**>(&p));
    outData.assign(p, p + total);
    rt.api->ReleaseTensorTypeAndShapeInfo(info);
    rt.api->ReleaseValue(outVal);
    return true;
}

// 查询模型自报的输入张量 H/W（固定维有效时返回 true）：v5 分类模型
// 固定 80x160、两代 rec 固定高 48，动态维则回落调用方缺省。
bool QueryInputHW(OrtSessionWrap& sess, int& hOut, int& wOut) {
    OrtRt& rt = Rt();
    OrtTypeInfo* ti = nullptr;
    OrtStatus* st = rt.api->SessionGetInputTypeInfo(sess.s, 0, &ti);
    if (st) {
        rt.api->ReleaseStatus(st);
        return false;
    }
    const OrtTensorTypeAndShapeInfo* info = nullptr;
    st = rt.api->CastTypeInfoToTensorInfo(ti, &info);
    bool ok = false;
    if (!st && info) {
        size_t nd = 0;
        rt.api->GetDimensionsCount(info, &nd);
        if (nd == 4) {
            int64_t dims[4] = {0, 0, 0, 0};
            rt.api->GetDimensions(info, dims, 4);
            if (dims[2] > 0 && dims[3] > 0) {
                hOut = static_cast<int>(dims[2]);
                wOut = static_cast<int>(dims[3]);
                ok = true;
            }
        }
    }
    if (st) rt.api->ReleaseStatus(st);
    rt.api->ReleaseTypeInfo(ti);
    return ok;
}

// 识别字典：rec 模型元数据 custom_metadata_map["character"]，'\n' 分隔
// 的 UTF-8 字符表（PP-OCR 导出模型口径）。
bool LoadRecDict(OrtSessionWrap& rec, std::vector<std::wstring>& dict, std::wstring& err) {
    OrtRt& rt = Rt();
    OrtModelMetadata* meta = nullptr;
    OrtStatus* st = rt.api->SessionGetModelMetadata(rec.s, &meta);
    if (st) {
        err = OrtStatusText(st);
        return false;
    }
    char* raw = nullptr;
    st = rt.api->ModelMetadataLookupCustomMetadataMap(meta, rt.alloc, "character", &raw);
    rt.api->ReleaseModelMetadata(meta);
    if (st) {
        err = L"识别模型元数据读取失败：" + OrtStatusText(st);
        return false;
    }
    if (!raw) {
        err = L"识别模型缺少 character 字典元数据";
        return false;
    }
    std::string bytes = raw;
    rt.api->AllocatorFree(rt.alloc, raw);
    dict.clear();
    size_t pos = 0;
    while (pos <= bytes.size()) {
        size_t nl = bytes.find('\n', pos);
        std::string piece = bytes.substr(pos, nl == std::string::npos ? nl : nl - pos);
        if (!piece.empty() && piece.back() == '\r') piece.pop_back();
        dict.push_back(Utf8ToWide(piece.c_str()));
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    if (!dict.empty() && dict.back().empty()) dict.pop_back(); // 尾随换行
    if (dict.empty()) {
        err = L"识别模型字典为空";
        return false;
    }
    return true;
}

} // namespace

struct PackOcrEngine::Impl {
    std::wstring packDir;
    int variant = 4;
    std::wstring version;
    std::mutex mu;
    bool initTried = false;
    bool initOk = false;
    std::wstring initErr;
    OrtSessionWrap det, cls, rec;
    std::vector<std::wstring> dict;
    int clsH = 48, clsW = 192; // 会话初始化时按模型自报形状修正（v5 为 80x160）
    int recH = 48;
};

PackOcrEngine::PackOcrEngine(std::wstring packDir, int variant, std::wstring version)
    : impl_(std::make_unique<Impl>()) {
    impl_->packDir = std::move(packDir);
    impl_->variant = variant;
    impl_->version = std::move(version);
}

PackOcrEngine::~PackOcrEngine() = default;

std::wstring PackOcrEngine::DisplayName() const {
    std::wstring n = L"PP-OCR 组件包";
    if (!impl_->version.empty()) n += L" " + impl_->version;
    n += impl_->variant == 5 ? L"（v5 mobile）" : L"（v4 mobile）";
    return n;
}

bool PackOcrEngine::Available() const {
    if (!ProbePackModelSet(impl_->packDir, impl_->variant).complete) return false;
    DWORD a = GetFileAttributesW((impl_->packDir + L"\\onnxruntime.dll").c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool PackOcrEngine::Recognize(const PixImage& img, OcrPageResult& out, std::wstring& err) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (img.Empty()) {
        err = L"输入图像为空";
        return false;
    }
    PackModelSet models = ProbePackModelSet(impl_->packDir, impl_->variant);
    if (!models.complete) {
        err = L"组件包模型文件不齐（需要 det/cls/rec 三个 .onnx）：" + impl_->packDir;
        return false;
    }
    if (!EnsureOrt(impl_->packDir, err)) return false;
    if (!impl_->initTried) {
        impl_->initTried = true;
        std::wstring e;
        if (!CreateOrtSession(models.detPath, impl_->det, e) ||
            !CreateOrtSession(models.clsPath, impl_->cls, e) ||
            !CreateOrtSession(models.recPath, impl_->rec, e) ||
            !LoadRecDict(impl_->rec, impl_->dict, e)) {
            impl_->initErr = e;
        } else {
            int qh = 0, qw = 0;
            if (QueryInputHW(impl_->cls, qh, qw)) {
                impl_->clsH = qh;
                impl_->clsW = qw;
            }
            if (QueryInputHW(impl_->rec, qh, qw)) impl_->recH = qh;
            impl_->initOk = true;
        }
    }
    if (!impl_->initOk) {
        err = impl_->initErr;
        return false;
    }

    // ---- 检测 ----
    DetPlan plan = CalcDetPlan(img.w, img.h);
    PixImage work = (img.w == plan.workW && img.h == plan.workH)
                        ? img
                        : ResizeBilinear(img, plan.workW, plan.workH);
    PixImage padded = LetterboxPad(work, plan.padTop);
    std::vector<float> detTensor = BuildDetTensor(padded, plan.detW, plan.detH);
    std::vector<float> detOut;
    std::vector<int64_t> detShape;
    if (!RunSession(impl_->det, detTensor, {1, 3, plan.detH, plan.detW}, detOut, detShape, err))
        return false;
    if (detOut.size() < static_cast<size_t>(plan.detW) * static_cast<size_t>(plan.detH)) {
        err = L"检测模型输出尺寸异常";
        return false;
    }
    std::vector<Quad> quads = DbPostProcess(detOut, plan.detW, plan.detH, plan);

    // ---- 逐框：裁剪 -> 方向分类 -> 识别 ----
    out.lines.clear();
    for (const Quad& q : quads) {
        PixImage crop = WarpQuadCrop(padded, q);
        if (crop.Empty()) continue;
        std::vector<float> clsTensor = BuildClsTensor(crop, impl_->clsH, impl_->clsW);
        std::vector<float> clsOut;
        std::vector<int64_t> clsShape;
        if (!RunSession(impl_->cls, clsTensor, {1, 3, impl_->clsH, impl_->clsW}, clsOut,
                        clsShape, err))
            return false;
        if (clsOut.size() >= 2 && clsOut[1] > clsOut[0] && clsOut[1] > 0.9f)
            crop = Rotate180(crop); // 标签 '180' 且概率 >0.9 才旋转（上游口径）
        int recW = 0;
        std::vector<float> recTensor = BuildRecTensor(crop, recW, impl_->recH);
        std::vector<float> recOut;
        std::vector<int64_t> recShape;
        if (!RunSession(impl_->rec, recTensor, {1, 3, impl_->recH, recW}, recOut, recShape,
                        err))
            return false;
        if (recShape.size() != 3 || recShape[0] != 1) {
            err = L"识别模型输出形状异常";
            return false;
        }
        int T = static_cast<int>(recShape[1]);
        int C = static_cast<int>(recShape[2]);
        CtcResult dec = CtcGreedyDecode(recOut.data(), T, C, impl_->dict);
        if (dec.text.empty() || dec.conf < 0.5) continue; // text_score 过滤
        Quad oq = MapQuadToInput(q, plan);
        OcrLine line;
        double mnx = oq.p[0], mxx = oq.p[0], mny = oq.p[1], mxy = oq.p[1];
        for (int i = 1; i < 4; ++i) {
            mnx = std::min(mnx, oq.p[2 * i]);
            mxx = std::max(mxx, oq.p[2 * i]);
            mny = std::min(mny, oq.p[2 * i + 1]);
            mxy = std::max(mxy, oq.p[2 * i + 1]);
        }
        line.box.x0 = std::max(0, static_cast<int>(std::lround(mnx)));
        line.box.y0 = std::max(0, static_cast<int>(std::lround(mny)));
        line.box.x1 = std::min(img.w, static_cast<int>(std::lround(mxx)));
        line.box.y1 = std::min(img.h, static_cast<int>(std::lround(mxy)));
        line.text = dec.text;
        line.conf = dec.conf;
        out.lines.push_back(std::move(line));
    }
    out.vertical = DetectVerticalPage(out.lines);
    out.engineName = DisplayName();
    return true;
}
