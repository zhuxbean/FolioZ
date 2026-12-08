// 封面缩略图渲染实现（见 cover.h）。
// 解码管线与主程序 DecodePageImage（main.cpp）同口径：
// SHCreateMemStream → WIC 自动识别解码器 → 32bppBGRA 转换；
// 缩放后按白底合成，与主程序缩略图的白底规则一致。
#include "cover.h"

#include <algorithm>
#include <vector>

#include <shlwapi.h>
#include <wincodec.h>

#include "zipread.h"

namespace {
// 简化 COM 指针释放的 RAII。
template <typename T> struct ComPtr {
    T* p = nullptr;
    ~ComPtr() {
        if (p) p->Release();
    }
    T** operator&() { return &p; }
    T* operator->() const { return p; }
    operator T*() const { return p; }
};
} // namespace

HRESULT RenderCoverThumbnail(IStream* stream, UINT cx, HBITMAP* outBmp) {
    if (!stream || !outBmp || cx == 0 || cx > 1024) return E_INVALIDARG;
    *outBmp = nullptr;

    // 1) 封面页图字节：首选随机读（只读中央目录 + 封面条目，大包也不整包
    //    加载）；流不可 Seek、或随机读失败时，回退整包读入（512 MB 上限）。
    std::vector<uint8_t> imgBytes;
    bool got = false;
    {
        StreamZipSource src(stream);
        std::vector<ZipMemberInfo> members;
        ZipMemberInfo cover;
        std::vector<std::string> passwords = LoadThumbPasswords();
        if (src.Seekable() && OpenZipPackage(&src, members) &&
            PickCoverMember(members, cover) &&
            ExtractMemberFromSource(&src, cover, passwords, imgBytes) &&
            !imgBytes.empty())
            got = true;
    }
    if (!got) {
        // 回退前把流倒回开头：随机读用 Seek 移动过位置，顺序读须从头开始。
        LARGE_INTEGER zero{};
        stream->Seek(zero, STREAM_SEEK_SET, nullptr);
        std::vector<uint8_t> zipBytes;
        if (!ReadStreamFully(stream, zipBytes)) return E_FAIL;
        std::vector<ZipMemberInfo> members;
        if (!ListZipMembers(zipBytes.data(), zipBytes.size(), members)) return E_FAIL;
        ZipMemberInfo cover;
        if (!PickCoverMember(members, cover)) return E_FAIL;
        std::vector<std::string> passwords = LoadThumbPasswords();
        if (!ExtractMemberBytes(zipBytes.data(), zipBytes.size(), cover, passwords,
                                imgBytes) ||
            imgBytes.empty())
            return E_FAIL;
    }

    // 2) WIC 解码。
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                  CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    ComPtr<IStream> memStream;
    memStream.p = SHCreateMemStream(imgBytes.data(), static_cast<UINT>(imgBytes.size()));
    if (!memStream) return E_FAIL;
    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromStream(memStream, nullptr,
                                          WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr)) return hr;
    UINT w = 0, h = 0;
    hr = frame->GetSize(&w, &h);
    if (FAILED(hr) || w == 0 || h == 0) return E_FAIL;

    // 3) 等比缩放到 cx×cx 以内（允许放大：Explorer 要的是 cx×cx 的位图）。
    UINT dw = cx, dh = cx;
    if (w > h) {
        dh = static_cast<UINT>(static_cast<double>(h) * cx / w);
    } else if (h > w) {
        dw = static_cast<UINT>(static_cast<double>(w) * cx / h);
    }
    if (dw == 0) dw = 1;
    if (dh == 0) dh = 1;
    ComPtr<IWICBitmapScaler> scaler;
    hr = factory->CreateBitmapScaler(&scaler);
    if (FAILED(hr)) return hr;
    hr = scaler->Initialize(frame, dw, dh, WICBitmapInterpolationModeFant);
    if (FAILED(hr)) return hr;
    ComPtr<IWICFormatConverter> conv;
    hr = factory->CreateFormatConverter(&conv);
    if (FAILED(hr)) return hr;
    hr = conv->Initialize(scaler, GUID_WICPixelFormat32bppBGRA,
                          WICBitmapDitherTypeNone, nullptr, 0.0,
                          WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) return hr;

    // 4) 建 cx×cx 白底 DIB（32bpp，自顶向下），居中贴入缩放后的封面。
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(cx);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(cx);
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        return E_FAIL;
    }
    // 白底（A=255，Explorer 按 ARGB 读时不透明）。
    uint32_t* px = static_cast<uint32_t*>(bits);
    std::fill_n(px, static_cast<size_t>(cx) * cx, 0xFFFFFFFFu);
    UINT ox = (cx - dw) / 2;
    UINT oy = (cx - dh) / 2;
    // 注意：CopyPixels 的 cbStride 是目标缓冲的行距（DIB 行距 cx*4），
    // 不是缩放后图像的行距 dw*4——写错会在每行后错位。
    UINT dstStride = cx * 4;
    hr = conv->CopyPixels(nullptr, dstStride, dh * dstStride,
                          reinterpret_cast<BYTE*>(px) +
                              (static_cast<size_t>(oy) * cx + ox) * 4);
    if (FAILED(hr)) {
        DeleteObject(bmp);
        return hr;
    }
    *outBmp = bmp;
    return S_OK;
}
