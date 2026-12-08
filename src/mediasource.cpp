#include "mediasource.h"

#include <windows.h>
#include <wincodec.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <utility>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "cpconv.h" // EncodeUtf8
#include "miniz.h"
#include "viewlogic.h" // ParseTiffDensity（v1.6.7 TIFF 密度探查）
#include "ziputil.h" // ReadWholeFileBytes

namespace {

std::wstring FileBaseTitle(const std::wstring& path) {
    std::wstring trimmed = path;
    while (trimmed.size() > 1 && (trimmed.back() == L'\\' || trimmed.back() == L'/'))
        trimmed.pop_back();
    size_t slash = trimmed.find_last_of(L"\\/");
    std::wstring base = slash == std::wstring::npos ? trimmed : trimmed.substr(slash + 1);
    size_t dot = base.rfind(L'.');
    if (dot != std::wstring::npos && dot > 0) base = base.substr(0, dot);
    return base.empty() ? path : base;
}

// 无 dat 来源的平铺目录回退（与 BookSource 的回退口径一致）。
void FillFallbackToc(Book& book) {
    book.hasContentsDat = false;
    for (size_t i = 0; i < book.pages.size(); ++i) {
        const auto& p = book.pages[i];
        TocEntry e;
        size_t dot = p.name.rfind(L'.');
        e.title = dot == std::wstring::npos ? p.name : p.name.substr(0, dot);
        e.depth = 1;
        e.page = p.seg == SegKind::Body ? p.number : 0;
        e.field5 = 5;
        book.toc.push_back(std::move(e));
        book.tocTarget.push_back(static_cast<int>(i));
    }
}

void AddFlatPages(Book& book, int count, const wchar_t* ext) {
    for (int i = 0; i < count; ++i) {
        PageRef pr;
        wchar_t name[32];
        swprintf_s(name, L"%06d%s", i + 1, ext);
        pr.name = name;
        pr.seg = SegKind::Body;
        pr.number = i + 1;
        book.pages.push_back(std::move(pr));
    }
}

// ---------------- TIFF ----------------
class TiffBook : public Book {
public:
    IWICImagingFactory* factory = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    bool comOwned = false; // 本对象 CoInitialize 过且需配平 Uninitialize
    std::wstring path;     // v1.6.7：密度探查需按帧走查原文件 IFD 链
    mutable bool densityScanned = false;
    mutable std::map<size_t, std::pair<int, int>> frameDensity; // 帧 -> (dpiX, dpiY)

    // 密度只认原文件各帧 IFD 的 XResolution 标签：首次探查时整文件
    // 读入一次、逐帧走查并缓存。ReadPage 转码出的 PNG 字节不作数
    // （转码分辨率是 WIC 参数，不是文件元数据）。文件读不到或该帧
    // 无标签一律 None，绝不让上层去解析转码字节。
    DensityProbe ProbePageDensity(size_t seqIndex, int& outDpiX, int& outDpiY) override {
        if (!densityScanned) {
            densityScanned = true;
            std::vector<uint8_t> bytes;
            if (!path.empty() && ReadWholeFileBytes(path, bytes) && !bytes.empty()) {
                for (size_t i = 0; i < pages.size(); ++i) {
                    int dx = 0, dy = 0;
                    if (ParseTiffDensity(bytes.data(), bytes.size(), static_cast<int>(i),
                                         dx, dy))
                        frameDensity[i] = {dx, dy};
                }
            }
        }
        auto it = frameDensity.find(seqIndex);
        if (it == frameDensity.end()) return DensityProbe::None;
        outDpiX = it->second.first;
        outDpiY = it->second.second;
        return DensityProbe::Has;
    }

    ~TiffBook() override {
        if (decoder) decoder->Release();
        if (factory) factory->Release();
        if (comOwned) CoUninitialize();
    }

    bool ReadPage(size_t seqIndex, std::vector<uint8_t>& out) override {
        if (!decoder || seqIndex >= pages.size()) return false;
        IWICBitmapFrameDecode* frame = nullptr;
        if (FAILED(decoder->GetFrame(static_cast<UINT>(seqIndex), &frame)) || !frame)
            return false;
        bool ok = false;
        IStream* stream = nullptr;
        if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) && stream) {
            IWICBitmapEncoder* enc = nullptr;
            if (SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
                enc) {
                if (SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache))) {
                    IWICBitmapFrameEncode* fe = nullptr;
                    IPropertyBag2* props = nullptr;
                    if (SUCCEEDED(enc->CreateNewFrame(&fe, &props)) && fe) {
                        if (SUCCEEDED(fe->Initialize(props)) &&
                            SUCCEEDED(fe->WriteSource(frame, nullptr)) &&
                            SUCCEEDED(fe->Commit()) && SUCCEEDED(enc->Commit()))
                            ok = true;
                        fe->Release();
                    }
                    if (props) props->Release();
                }
                enc->Release();
            }
            if (ok) {
                HGLOBAL hg = nullptr;
                if (SUCCEEDED(GetHGlobalFromStream(stream, &hg)) && hg) {
                    SIZE_T n = GlobalSize(hg);
                    const void* p = GlobalLock(hg);
                    if (p && n > 0) {
                        out.assign(static_cast<const uint8_t*>(p),
                                   static_cast<const uint8_t*>(p) + n);
                    } else {
                        ok = false;
                    }
                    if (p) GlobalUnlock(hg);
                } else {
                    ok = false;
                }
            }
            stream->Release();
        }
        frame->Release();
        return ok;
    }
};

} // namespace

std::unique_ptr<Book> OpenTiffBook(const std::wstring& path, std::wstring& err) {
    auto book = std::make_unique<TiffBook>();
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    book->comOwned = (hrInit == S_OK || hrInit == S_FALSE);
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&book->factory)))) {
        err = L"无法创建 WIC 组件，TIFF 来源不可用";
        return nullptr;
    }
    if (FAILED(book->factory->CreateDecoderFromFilename(
            path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
            &book->decoder))) {
        err = L"不是有效的 TIFF 文件（WIC 解码器拒绝打开）：" + path;
        return nullptr;
    }
    UINT frames = 0;
    if (FAILED(book->decoder->GetFrameCount(&frames)) || frames == 0) {
        err = L"TIFF 文件没有任何页帧：" + path;
        return nullptr;
    }
    AddFlatPages(*book, static_cast<int>(frames), L".tif");
    FillFallbackToc(*book);
    book->title = FileBaseTitle(path);
    book->path = path;
    return book;
}

// ---------------- PDF ----------------
PdfRenderFn g_pdfRenderer;

void RegisterPdfRenderer(PdfRenderFn fn) { g_pdfRenderer = std::move(fn); }
bool HasPdfRenderer() { return static_cast<bool>(g_pdfRenderer); }

PdfAsyncHost g_pdfAsyncHost;

void RegisterPdfAsyncHost(PdfAsyncHost host) { g_pdfAsyncHost = std::move(host); }
bool PdfAsyncTake(uint64_t cookie, std::vector<uint8_t>& outPng) {
    if (!g_pdfAsyncHost.take) return false;
    return g_pdfAsyncHost.take(cookie, outPng);
}
void PdfAsyncCancelPending() {
    if (g_pdfAsyncHost.cancelPending) g_pdfAsyncHost.cancelPending();
}

namespace {

// 在 hay 中找 needle 后第一个整数（跳过空白与一个可选的 '/' 名分隔）。
bool IntAfter(const std::string& s, size_t from, long& out) {
    size_t i = from;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    if (i >= s.size() || (s[i] < '0' || s[i] > '9')) return false;
    long v = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (s[i] - '0');
        ++i;
    }
    out = v;
    return true;
}

// 数一段字节里 "/Type /Page"（非 /Pages）的出现次数。
int CountPageDicts(const uint8_t* data, size_t len) {
    std::string s(reinterpret_cast<const char*>(data), len);
    int n = 0;
    size_t pos = 0;
    while ((pos = s.find("/Type", pos)) != std::string::npos) {
        size_t i = pos + 5;
        while (i < s.size() && isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (s.compare(i, 5, "/Page") == 0) {
            char next = i + 5 < s.size() ? s[i + 5] : '\0';
            if (next != 's') ++n;
            i += 5;
        }
        pos = i;
    }
    return n;
}

// 遍历 stream…endstream，对 FlateDecode 流尝试 zlib 解压后回调计数。
int CountPageDictsInStreams(const uint8_t* data, size_t len) {
    std::string s(reinterpret_cast<const char*>(data), len);
    int total = 0;
    size_t pos = 0;
    while ((pos = s.find("stream", pos)) != std::string::npos) {
        size_t begin = pos + 6;
        if (begin < s.size() && s[begin] == '\r') ++begin;
        if (begin < s.size() && s[begin] == '\n') ++begin;
        size_t end = s.find("endstream", begin);
        if (end == std::string::npos) break;
        if (end > begin) {
            const auto* src = reinterpret_cast<const uint8_t*>(s.data() + begin);
            size_t srcLen = end - begin;
            mz_ulong cap = static_cast<mz_ulong>(srcLen * 6 + 65536);
            for (int attempt = 0; attempt < 4; ++attempt) {
                std::vector<uint8_t> buf(cap);
                mz_ulong outLen = cap;
                if (mz_uncompress(buf.data(), &outLen, src,
                                  static_cast<mz_ulong>(srcLen)) == MZ_OK) {
                    total += CountPageDicts(buf.data(), outLen);
                    break;
                }
                cap *= 4;
            }
        }
        pos = end + 9;
    }
    return total;
}

} // namespace

int PdfCountPages(const uint8_t* data, size_t len, double* outMediaW, double* outMediaH) {
    if (outMediaW) *outMediaW = 612.0;
    if (outMediaH) *outMediaH = 792.0;
    if (!data || len < 8 || std::memcmp(data, "%PDF-", 5) != 0) return 0;
    std::string s(reinterpret_cast<const char*>(data), len);
    // MediaBox（第一个即可，文档级缺省页尺寸）。
    size_t mb = s.find("/MediaBox");
    if (mb != std::string::npos) {
        size_t lb = s.find('[', mb);
        if (lb != std::string::npos) {
            double v[4] = {0, 0, 0, 0};
            const char* p = s.c_str() + lb + 1;
            char* endp = nullptr;
            bool okv = true;
            for (int i = 0; i < 4; ++i) {
                v[i] = std::strtod(p, &endp);
                if (endp == p) { okv = false; break; }
                p = endp;
            }
            if (okv && v[2] > v[0] && v[3] > v[1]) {
                if (outMediaW) *outMediaW = v[2] - v[0];
                if (outMediaH) *outMediaH = v[3] - v[1];
            }
        }
    }
    // 1) /Type /Pages 字典的 /Count（取最大值 = 根 Pages 节点）。
    long best = 0;
    size_t pos = 0;
    while ((pos = s.find("/Type", pos)) != std::string::npos) {
        size_t i = pos + 5;
        while (i < s.size() && isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (s.compare(i, 6, "/Pages") == 0) {
            size_t cnt = s.find("/Count", i);
            if (cnt != std::string::npos && cnt - i < 512) {
                long v = 0;
                if (IntAfter(s, cnt + 6, v) && v > best) best = v;
            }
            i += 6;
        }
        pos = i;
    }
    if (best > 0) return static_cast<int>(best);
    // 2) 数页字典（明文 + 压缩流内）。
    int n = CountPageDicts(data, len) + CountPageDictsInStreams(data, len);
    return n;
}

class PdfBook : public Book {
public:
    std::wstring path;
    double mediaW = 612.0, mediaH = 792.0;

    // 渲染目标宽：150 DPI，钳制 [200, 4096]。ReadPage 与 ProbePageSize
    // 共用此公式——探尺寸报出的像素尺寸必须与渲染产物逐像素一致，
    // 否则位图落地时布局会跳。
    int DestWidth() const {
        int destW = static_cast<int>(mediaW * 150.0 / 72.0 + 0.5);
        if (destW < 200) destW = 200;
        if (destW > 4096) destW = 4096;
        return destW;
    }
    int DestHeight() const {
        if (mediaW <= 0) return DestWidth();
        return static_cast<int>(mediaH * static_cast<double>(DestWidth()) / mediaW + 0.5);
    }

    bool ReadPage(size_t seqIndex, std::vector<uint8_t>& out) override {
        if (seqIndex >= pages.size() || !g_pdfRenderer) return false;
        return g_pdfRenderer(path, static_cast<int>(seqIndex), mediaW, mediaH,
                             DestWidth(), out);
    }

    // 布局探尺寸：按 MediaBox×150 DPI 推算，绝不触发渲染（417 页 PDF
    // 打开时逐页探尺寸若走渲染，UI 线程会被拖死——见 P0 修复说明）。
    bool ProbePageSize(size_t seqIndex, int& outW, int& outH) override {
        if (seqIndex >= pages.size()) return false;
        outW = DestWidth();
        outH = DestHeight();
        return outW > 0 && outH > 0;
    }

    // PDF 页没有文件自带的密度元数据（150 是本程序的渲染参数，
    // 不是文件属性）——明确 None，读数不显示 DPI 段（v1.6.7）。
    DensityProbe ProbePageDensity(size_t /*seqIndex*/, int& /*outDpiX*/,
                                  int& /*outDpiY*/) override {
        return DensityProbe::None;
    }

    bool AsyncRenderBacked() override { return static_cast<bool>(g_pdfAsyncHost.request); }

    uint64_t RequestPageAsync(size_t seqIndex, void (*notify)(uint64_t)) override {
        if (seqIndex >= pages.size() || !g_pdfAsyncHost.request) return 0;
        return g_pdfAsyncHost.request(path, static_cast<int>(seqIndex), DestWidth(),
                                      notify);
    }
};

std::unique_ptr<Book> OpenPdfBook(const std::wstring& path, std::wstring& err) {
    std::vector<uint8_t> bytes;
    if (!ReadWholeFileBytes(path, bytes)) {
        err = L"无法读取文件：" + path;
        return nullptr;
    }
    double mw = 612.0, mh = 792.0;
    int count = PdfCountPages(bytes.data(), bytes.size(), &mw, &mh);
    if (count <= 0) {
        err = L"无法解析 PDF 页数（文件损坏或格式不受支持）：" + path;
        return nullptr;
    }
    auto book = std::make_unique<PdfBook>();
    book->path = path;
    book->mediaW = mw;
    book->mediaH = mh;
    AddFlatPages(*book, count, L".pdf");
    FillFallbackToc(*book);
    book->title = FileBaseTitle(path);
    return book;
}

// ---------------- DjVu ----------------
// .djvu/.djv 文件按扩展名路由到这里。
std::unique_ptr<Book> OpenDjvuBook(const std::wstring& path, std::wstring& err) {
    err = L"不支持此文件格式：" + path;
    return nullptr;
}
