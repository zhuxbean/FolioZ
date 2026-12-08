#include "cpconv.h"

#include <windows.h>

namespace {

// 严格 UTF-8 校验（拒绝过长编码、代理区、>U+10FFFF）；同时报告是否含多字节序列。
bool ValidateUtf8(const uint8_t* p, size_t len, bool& hasMulti) {
    hasMulti = false;
    size_t i = 0;
    while (i < len) {
        uint8_t c = p[i];
        if (c < 0x80) { ++i; continue; }
        hasMulti = true;
        uint32_t cp;
        size_t extra;
        if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; if (cp < 2) return false; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; if (cp > 4) return false; }
        else return false;
        if (i + extra >= len) return false;
        for (size_t k = 1; k <= extra; ++k) {
            uint8_t t = p[i + k];
            if ((t & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (t & 0x3F);
        }
        if (extra == 2) {
            if (cp < 0x800) return false;                       // 过长
            if (cp >= 0xD800 && cp <= 0xDFFF) return false;     // 代理区
        }
        if (extra == 3) {
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
        }
        i += extra + 1;
    }
    return true;
}

std::wstring MbToWide(UINT cp, const uint8_t* data, size_t len, DWORD flags) {
    if (len == 0) return L"";
    int need = MultiByteToWideChar(cp, flags, reinterpret_cast<const char*>(data),
                                   static_cast<int>(len), nullptr, 0);
    if (need <= 0) return L"";
    std::wstring out(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(cp, flags, reinterpret_cast<const char*>(data),
                        static_cast<int>(len), out.data(), need);
    return out;
}

} // namespace

std::wstring DecodeText(const uint8_t* data, size_t len) {
    if (len == 0) return L"";
    // 跳过 UTF-8 BOM
    if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) {
        return MbToWide(CP_UTF8, data + 3, len - 3, MB_ERR_INVALID_CHARS);
    }
    bool hasMulti = false;
    if (ValidateUtf8(data, len, hasMulti) && hasMulti) {
        std::wstring u = MbToWide(CP_UTF8, data, len, MB_ERR_INVALID_CHARS);
        if (!u.empty()) return u;
    }
    // GBK：先严格，失败再宽容（个别坏字节不整段放弃）
    std::wstring g = MbToWide(936, data, len, MB_ERR_INVALID_CHARS);
    if (!g.empty()) return g;
    return MbToWide(936, data, len, 0);
}

std::string EncodeGbk(const std::wstring& s) {
    if (s.empty()) return "";
    int need = WideCharToMultiByte(936, 0, s.data(), static_cast<int>(s.size()),
                                   nullptr, 0, nullptr, nullptr);
    if (need <= 0) return "";
    std::string out(static_cast<size_t>(need), '\0');
    WideCharToMultiByte(936, 0, s.data(), static_cast<int>(s.size()),
                        out.data(), need, nullptr, nullptr);
    return out;
}

std::string EncodeUtf8(const std::wstring& s) {
    if (s.empty()) return "";
    int need = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                   nullptr, 0, nullptr, nullptr);
    if (need <= 0) return "";
    std::string out(static_cast<size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                        out.data(), need, nullptr, nullptr);
    return out;
}
