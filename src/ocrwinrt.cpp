// Windows 系统 OCR 服务实现（C++/WinRT）。见 ocrwinrt.h 的架构说明。
// 引擎选语言口径：优先简体中文（zh-Hans），其次繁体，再退到系统可用的
// 第一个识别语言；引擎对象只在服务线程上创建与使用，永不跨线程复用。
#include "ocrwinrt.h"

#include <windows.h>
#include <robuffer.h>

#include <winrt/windows.foundation.h>
#include <winrt/windows.foundation.collections.h>
#include <winrt/windows.globalization.h>
#include <winrt/windows.graphics.imaging.h>
#include <winrt/windows.media.ocr.h>
#include <winrt/windows.storage.streams.h>

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace {

namespace wocr = winrt::Windows::Media::Ocr;
namespace wgi = winrt::Windows::Graphics::Imaging;
namespace wglob = winrt::Windows::Globalization;
namespace wss = winrt::Windows::Storage::Streams;

// ---------- 服务线程独占区 ----------
bool g_apartmentOk = false;
wocr::OcrEngine g_engine{nullptr};
WinOcrProbe g_probeCache;
bool g_probeDone = false;

bool IsCjkTag(const std::wstring& tag) {
    return tag.rfind(L"zh", 0) == 0 || tag.rfind(L"ja", 0) == 0 || tag.rfind(L"ko", 0) == 0;
}

void DoProbeOnServiceThread() {
    g_probeCache = WinOcrProbe();
    if (!g_apartmentOk) return;
    try {
        g_probeCache.maxDim = wocr::OcrEngine::MaxImageDimension();
        auto langs = wocr::OcrEngine::AvailableRecognizerLanguages();
        if (langs.Size() == 0) return;
        // 候选顺序：简体 -> 繁体 -> 任一可用语言。
        wglob::Language chosen{nullptr};
        const wchar_t* prefs[] = {L"zh-Hans", L"zh-Hans-CN", L"zh-CN", L"zh-Hant",
                                  L"zh-Hant-TW", L"zh-TW", L"zh-HK"};
        for (const wchar_t* tag : prefs) {
            try {
                wglob::Language cand(tag);
                if (wocr::OcrEngine::IsLanguageSupported(cand)) {
                    chosen = cand;
                    break;
                }
            } catch (...) {
            }
        }
        if (!chosen) chosen = langs.GetAt(0);
        g_engine = wocr::OcrEngine::TryCreateFromLanguage(chosen);
        if (!g_engine) return;
        g_probeCache.langTag = chosen.LanguageTag().c_str();
        std::wstring disp;
        try {
            disp = chosen.DisplayName().c_str();
        } catch (...) {
        }
        if (disp.empty()) disp = g_probeCache.langTag;
        g_probeCache.engineName = L"Windows 系统 OCR（" + disp + L"）";
        g_probeCache.cjk = IsCjkTag(g_probeCache.langTag);
        g_probeCache.available = true;
    } catch (...) {
        g_engine = nullptr;
        g_probeCache.available = false;
    }
}

bool DoRecognizeOnServiceThread(const PixImage& img, OcrPageResult& out, std::wstring& err) {
    if (!g_probeDone) DoProbeOnServiceThread(), g_probeDone = true;
    if (!g_probeCache.available || !g_engine) {
        err = L"Windows 系统 OCR 不可用（运行时缺失或无可用识别语言）";
        return false;
    }
    try {
        const uint32_t byteCount = static_cast<uint32_t>(img.px.size() * 4);
        wss::Buffer buffer(byteCount);
        buffer.Length(byteCount);
        uint8_t* dest = nullptr;
        // IBufferByteAccess 是 ABI 侧 COM 接口，位于 ::Windows::Storage::Streams。
        auto byteAccess = buffer.as<::Windows::Storage::Streams::IBufferByteAccess>();
        if (FAILED(byteAccess->Buffer(&dest)) || !dest) {
            err = L"OCR 输入缓冲创建失败";
            return false;
        }
        memcpy(dest, img.px.data(), byteCount);
        auto bmp = wgi::SoftwareBitmap::CreateCopyFromBuffer(
            buffer, wgi::BitmapPixelFormat::Bgra8, img.w, img.h,
            wgi::BitmapAlphaMode::Ignore);
        if (!bmp) {
            err = L"OCR 输入位图创建失败";
            return false;
        }
        wocr::OcrResult res = g_engine.RecognizeAsync(bmp).get();
        if (!res) {
            err = L"OCR 识别无结果";
            return false;
        }
        out.imgW = img.w;
        out.imgH = img.h;
        out.engineName = g_probeCache.engineName;
        for (auto line : res.Lines()) {
            OcrLine ol;
            for (auto word : line.Words()) {
                OcrWord ow;
                auto r = word.BoundingRect();
                ow.box.x0 = static_cast<int>(r.X + 0.5);
                ow.box.y0 = static_cast<int>(r.Y + 0.5);
                ow.box.x1 = static_cast<int>(r.X + r.Width + 0.5);
                ow.box.y1 = static_cast<int>(r.Y + r.Height + 0.5);
                ow.text = word.Text().c_str();
                ol.words.push_back(std::move(ow));
            }
            ol.box = UnionBoxes(ol.words);
            ol.text = ComposeLineText(ol.words, g_probeCache.cjk);
            ol.conf = -1.0f; // Windows.Media.Ocr 不提供置信度
            if (!ol.text.empty()) out.lines.push_back(std::move(ol));
        }
        out.vertical = DetectVerticalPage(out.lines);
        return true;
    } catch (winrt::hresult_error const& e) {
        err = L"OCR 识别失败（HRESULT ";
        wchar_t num[16];
        swprintf_s(num, L"0x%08X", static_cast<unsigned>(e.code()));
        err += num;
        err += L"）";
        return false;
    } catch (...) {
        err = L"OCR 识别失败（未知异常）";
        return false;
    }
}

// ---------- 请求队列（任意线程投递，服务线程消费） ----------
struct Slot {
    HANDLE doneEvent = nullptr;
    bool ok = false;
    WinOcrProbe probe;
    OcrPageResult result;
    std::wstring err;
};

struct Request {
    int kind = 0; // 0 = 探测，1 = 识别
    PixImage img; // kind=1 时有效（按值搬入）
    std::shared_ptr<Slot> slot;
};

std::mutex g_qMu;
std::condition_variable g_qCv;
std::deque<Request> g_queue;
bool g_started = false;

void ServiceThreadMain() {
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        g_apartmentOk = true;
    } catch (...) {
        g_apartmentOk = false;
    }
    for (;;) {
        Request req;
        {
            std::unique_lock<std::mutex> lk(g_qMu);
            g_qCv.wait(lk, [] { return !g_queue.empty(); });
            req = std::move(g_queue.front());
            g_queue.pop_front();
        }
        if (req.kind == 0) {
            if (!g_probeDone) {
                DoProbeOnServiceThread();
                g_probeDone = true;
            }
            req.slot->probe = g_probeCache;
            req.slot->ok = g_probeCache.available;
        } else {
            OcrPageResult out;
            std::wstring err;
            bool ok = false;
            try {
                ok = DoRecognizeOnServiceThread(req.img, out, err);
            } catch (...) {
                ok = false;
                err = L"OCR 识别失败（服务线程异常）";
            }
            req.slot->result = std::move(out);
            req.slot->err = std::move(err);
            req.slot->ok = ok;
        }
        SetEvent(req.slot->doneEvent);
    }
}

void EnsureServiceStarted() {
    std::lock_guard<std::mutex> lk(g_qMu);
    if (g_started) return;
    g_started = true;
    std::thread(ServiceThreadMain).detach();
}

// 同 pdfwinrt：等待带消息泵，等待方与服务线程之间不存在互等。
bool WaitSlotPumped(Slot& slot) {
    for (;;) {
        DWORD r = MsgWaitForMultipleObjects(1, &slot.doneEvent, FALSE, INFINITE,
                                            QS_ALLINPUT);
        if (r == WAIT_OBJECT_0) return slot.ok;
        if (r == WAIT_OBJECT_0 + 1) {
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
            continue;
        }
        WaitForSingleObject(slot.doneEvent, INFINITE);
        return slot.ok;
    }
}

std::shared_ptr<Slot> Enqueue(Request req) {
    EnsureServiceStarted();
    auto slot = std::make_shared<Slot>();
    slot->doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    req.slot = slot;
    {
        std::lock_guard<std::mutex> lk(g_qMu);
        g_queue.push_back(std::move(req));
    }
    g_qCv.notify_one();
    return slot;
}

} // namespace

bool ProbeWinOcr(WinOcrProbe& out) {
    Request req;
    req.kind = 0;
    auto slot = Enqueue(std::move(req));
    if (!slot->doneEvent) return false;
    WaitSlotPumped(*slot);
    out = slot->probe;
    CloseHandle(slot->doneEvent);
    return out.available;
}

namespace {

class SystemOcrEngine : public IOcrEngine {
public:
    OcrEngineKind Kind() const override { return OcrEngineKind::System; }
    std::wstring DisplayName() const override {
        WinOcrProbe p;
        ProbeWinOcr(p);
        return p.available ? p.engineName : L"Windows 系统 OCR";
    }
    bool Available() const override {
        WinOcrProbe p;
        return ProbeWinOcr(p);
    }
    bool Recognize(const PixImage& img, OcrPageResult& out, std::wstring& err) override {
        return WinOcrRecognize(img, out, err);
    }
};

} // namespace

std::unique_ptr<IOcrEngine> CreateSystemOcrEngine() {
    return std::make_unique<SystemOcrEngine>();
}

bool WinOcrRecognize(const PixImage& img, OcrPageResult& out, std::wstring& err) {
    if (img.Empty()) {
        err = L"OCR 输入图为空";
        return false;
    }
    Request req;
    req.kind = 1;
    req.img = img;
    auto slot = Enqueue(std::move(req));
    if (!slot->doneEvent) {
        err = L"OCR 服务启动失败";
        return false;
    }
    bool ok = WaitSlotPumped(*slot);
    if (ok) out = std::move(slot->result);
    err = slot->err;
    CloseHandle(slot->doneEvent);
    return ok;
}
