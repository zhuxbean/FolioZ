// ViewLogic 实现：双页配对 / 分段映射 / INI 持久化（设置、MRU、书签、每书页码）。
#include "viewlogic.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <cwctype>

namespace {

std::wstring IniGetString(const std::wstring& path, const wchar_t* section, const wchar_t* key,
                          const std::wstring& def) {
    wchar_t buf[1024];
    DWORD n = GetPrivateProfileStringW(section, key, def.c_str(), buf, static_cast<DWORD>(std::size(buf)),
                                       path.c_str());
    return std::wstring(buf, n);
}

int IniGetInt(const std::wstring& path, const wchar_t* section, const wchar_t* key, int def) {
    return static_cast<int>(GetPrivateProfileIntW(section, key, def, path.c_str()));
}

bool IniSetString(const std::wstring& path, const wchar_t* section, const wchar_t* key,
                  const std::wstring& value) {
    return WritePrivateProfileStringW(section, key, value.c_str(), path.c_str()) != FALSE;
}

bool IniSetInt(const std::wstring& path, const wchar_t* section, const wchar_t* key, int value) {
    return IniSetString(path, section, key, std::to_wstring(value));
}

// profile API 只有在文件带 UTF-16LE BOM 时才按 Unicode 读写；
// 新建/空文件先写 BOM，否则中文路径与书签名会被按 ANSI 代码页写坏。
void EnsureUnicodeIni(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz{};
        GetFileSizeEx(h, &sz);
        CloseHandle(h);
        if (sz.QuadPart > 0) return; // 已有内容：不动（有 BOM 自然按 Unicode，无则旧文件维持原样）
    }
    h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    const uint8_t bom[2] = {0xFF, 0xFE};
    DWORD written = 0;
    WriteFile(h, bom, 2, &written, nullptr);
    CloseHandle(h);
}

} // namespace

// ---------- 双页配对 ----------
int DpiScaleValue(int v, int dpi) {
    long long num = static_cast<long long>(v) * dpi;
    if (num >= 0) return static_cast<int>((num + 48) / 96);
    return static_cast<int>((num - 48) / 96);
}

int DualGroupCount(int pageCount, bool firstAlone) {
    if (pageCount <= 0) return 0;
    if (firstAlone) return 1 + (pageCount - 1 + 1) / 2;
    return (pageCount + 1) / 2;
}

int DualGroupOfPage(int pageIndex, bool firstAlone) {
    if (pageIndex <= 0) return 0;
    if (firstAlone) return 1 + (pageIndex - 1) / 2;
    return pageIndex / 2;
}

int DualGroupStartPage(int group, bool firstAlone) {
    if (group <= 0) return 0;
    if (firstAlone) return 1 + (group - 1) * 2;
    return group * 2;
}

std::vector<int> DualGroupPages(int group, int pageCount, bool firstAlone) {
    std::vector<int> out;
    if (pageCount <= 0 || group < 0 || group >= DualGroupCount(pageCount, firstAlone)) return out;
    int start = DualGroupStartPage(group, firstAlone);
    int want = (firstAlone && group == 0) ? 1 : 2;
    for (int i = 0; i < want && start + i < pageCount; ++i) out.push_back(start + i);
    return out;
}

// ---------- 右下角图片读数（v1.6.2） ----------
int FirstShownPage(int cur, int pageCount, bool dualLayout, bool firstAlone) {
    if (cur < 0 || pageCount <= 0 || cur >= pageCount) return -1;
    if (!dualLayout) return cur;
    return DualGroupStartPage(DualGroupOfPage(cur, firstAlone), firstAlone);
}

std::wstring FormatImageReadout(int seq, int total, int w, int h, bool hasDims,
                                int dpiX, int dpiY, bool hasDpi) {
    if (seq < 1 || total < 1 || seq > total) return L"";
    wchar_t buf[96];
    if (hasDims && w > 0 && h > 0) {
        if (hasDpi && dpiX > 0 && dpiY > 0) {
            if (dpiX == dpiY)
                swprintf_s(buf, L"%d / %d  %d*%d  %d DPI", seq, total, w, h, dpiX);
            else
                swprintf_s(buf, L"%d / %d  %d*%d  %dx%d DPI", seq, total, w, h, dpiX, dpiY);
        } else {
            swprintf_s(buf, L"%d / %d  %d*%d", seq, total, w, h);
        }
    } else {
        swprintf_s(buf, L"%d / %d", seq, total);
    }
    return buf;
}

// ---------- 页图密度（DPI）解析（v1.6.7，口径见 viewlogic.h） ----------
namespace {

int DensityRounded(double v) {
    if (!(v > 0.0) || v > 100000.0) return 0;
    long r = std::lround(v);
    return (r >= 1 && r <= 100000) ? static_cast<int>(r) : 0;
}
int DensityFromPerCm(double perCm) { return DensityRounded(perCm * 2.54); }
int DensityFromPerMeter(uint32_t ppm) {
    if (ppm == 0) return 0;
    return DensityRounded(static_cast<double>(ppm) * 0.0254);
}
uint16_t Rd16(const uint8_t* p, bool le) {
    return le ? static_cast<uint16_t>(p[0] | (p[1] << 8))
              : static_cast<uint16_t>((p[0] << 8) | p[1]);
}
uint32_t Rd32(const uint8_t* p, bool le) {
    return le ? (uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
                 (uint32_t(p[3]) << 24))
              : ((uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) |
                 uint32_t(p[3]));
}

// TIFF 结构 base[0..size) 中第 frameIndex 个 IFD 的密度（EXIF 块同构）。
bool ParseTiffIfdDensity(const uint8_t* base, size_t size, int frameIndex, int& dpiX,
                         int& dpiY) {
    if (!base || size < 8 || frameIndex < 0) return false;
    bool le;
    if (base[0] == 'I' && base[1] == 'I')
        le = true;
    else if (base[0] == 'M' && base[1] == 'M')
        le = false;
    else
        return false;
    if (Rd16(base + 2, le) != 42) return false; // BigTIFF(43) 不处理
    uint32_t ifdOff = Rd32(base + 4, le);
    for (int f = 0; f < frameIndex; ++f) {
        if (ifdOff == 0 || static_cast<size_t>(ifdOff) + 2 > size) return false;
        uint16_t cnt = Rd16(base + ifdOff, le);
        size_t nextPos = static_cast<size_t>(ifdOff) + 2 + static_cast<size_t>(cnt) * 12;
        if (nextPos + 4 > size) return false;
        ifdOff = Rd32(base + nextPos, le);
    }
    if (ifdOff == 0 || static_cast<size_t>(ifdOff) + 2 > size) return false;
    uint16_t count = Rd16(base + ifdOff, le);
    size_t entries = static_cast<size_t>(ifdOff) + 2;
    if (entries + static_cast<size_t>(count) * 12 > size) return false;
    bool haveX = false, haveY = false;
    double resX = 0.0, resY = 0.0;
    int unit = 2; // 单位标签缺失时按 TIFF/EXIF 规范缺省作英寸
    for (uint16_t i = 0; i < count; ++i) {
        const uint8_t* e = base + entries + static_cast<size_t>(i) * 12;
        uint16_t tag = Rd16(e, le);
        uint16_t type = Rd16(e + 2, le);
        uint32_t cnt = Rd32(e + 4, le);
        if (tag == 0x0128 && type == 3 && cnt >= 1) { // ResolutionUnit (SHORT)
            unit = Rd16(e + 8, le);
        } else if ((tag == 0x011A || tag == 0x011B) && type == 5 && cnt >= 1) {
            uint32_t off = Rd32(e + 8, le); // RATIONAL 在偏移处（8 字节）
            if (static_cast<size_t>(off) + 8 > size) continue;
            uint32_t num = Rd32(base + off, le);
            uint32_t den = Rd32(base + off + 4, le);
            if (den == 0) continue;
            if (tag == 0x011A) {
                resX = static_cast<double>(num) / static_cast<double>(den);
                haveX = true;
            } else {
                resY = static_cast<double>(num) / static_cast<double>(den);
                haveY = true;
            }
        }
    }
    if (!haveX) return false;
    if (unit != 2 && unit != 3) return false; // 1 = 无绝对单位，其余未定义
    if (!haveY) resY = resX;
    dpiX = (unit == 3) ? DensityFromPerCm(resX) : DensityRounded(resX);
    dpiY = (unit == 3) ? DensityFromPerCm(resY) : DensityRounded(resY);
    return dpiX > 0 && dpiY > 0;
}

bool ParseJpegDensity(const uint8_t* d, size_t n, int& dpiX, int& dpiY) {
    size_t pos = 2; // SOI 之后
    bool haveJfif = false;
    int jx = 0, jy = 0;
    const uint8_t* exif = nullptr;
    size_t exifLen = 0;
    while (pos + 4 <= n) {
        if (d[pos] != 0xFF) break;
        uint8_t marker = d[pos + 1];
        if (marker == 0xDA || marker == 0xD9) break; // SOS / EOI：元数据区结束
        if (marker == 0xFF) {                        // 填充字节
            ++pos;
            continue;
        }
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) { // 无长度段
            pos += 2;
            continue;
        }
        uint32_t len = (uint32_t(d[pos + 2]) << 8) | d[pos + 3]; // 含长度字段自身
        if (len < 2 || pos + 2 + len > n) break;
        const uint8_t* seg = d + pos + 4;
        size_t segLen = len - 2;
        if (marker == 0xE0 && segLen >= 12 && std::memcmp(seg, "JFIF\0", 5) == 0) {
            uint8_t units = seg[7];
            uint32_t xd = (uint32_t(seg[8]) << 8) | seg[9];
            uint32_t yd = (uint32_t(seg[10]) << 8) | seg[11];
            if (xd > 0 && yd > 0 && units == 1) {
                jx = DensityRounded(xd);
                jy = DensityRounded(yd);
                haveJfif = jx > 0 && jy > 0;
            } else if (xd > 0 && yd > 0 && units == 2) {
                jx = DensityFromPerCm(xd);
                jy = DensityFromPerCm(yd);
                haveJfif = jx > 0 && jy > 0;
            }
            // units==0：只有长宽比，无绝对密度——不算数，继续看 EXIF
        } else if (marker == 0xE1 && segLen > 6 && std::memcmp(seg, "Exif\0\0", 6) == 0 &&
                   !exif) {
            exif = seg + 6;
            exifLen = segLen - 6;
        }
        pos += 2 + len;
    }
    if (haveJfif) { // JFIF 与 EXIF 冲突时取 JFIF
        dpiX = jx;
        dpiY = jy;
        return true;
    }
    if (exif) return ParseTiffIfdDensity(exif, exifLen, 0, dpiX, dpiY);
    return false;
}

bool ParsePngDensity(const uint8_t* d, size_t n, int& dpiX, int& dpiY) {
    size_t pos = 8; // 签名之后
    while (pos + 8 <= n) {
        uint32_t len = Rd32(d + pos, false);
        const uint8_t* type = d + pos + 4;
        if (std::memcmp(type, "pHYs", 4) == 0) {
            if (len < 9 || pos + 8 + 9 > n) return false;
            const uint8_t* p = d + pos + 8;
            if (p[8] != 1) return false; // unit=0 只有长宽比
            dpiX = DensityFromPerMeter(Rd32(p, false));
            dpiY = DensityFromPerMeter(Rd32(p + 4, false));
            return dpiX > 0 && dpiY > 0;
        }
        if (std::memcmp(type, "IDAT", 4) == 0 || std::memcmp(type, "IEND", 4) == 0)
            return false; // pHYs 必在 IDAT 之前
        if (static_cast<size_t>(len) > n) return false; // 损坏的长度字段
        pos += 12 + static_cast<size_t>(len);
    }
    return false;
}

bool ParseBmpDensity(const uint8_t* d, size_t n, int& dpiX, int& dpiY) {
    if (n < 46) return false;
    if (Rd32(d + 14, true) < 40) return false; // OS/2 core header 无 ppm 字段
    int32_t ppmX = static_cast<int32_t>(Rd32(d + 38, true));
    int32_t ppmY = static_cast<int32_t>(Rd32(d + 42, true));
    if (ppmX <= 0) return false;
    if (ppmY <= 0) ppmY = ppmX;
    dpiX = DensityFromPerMeter(static_cast<uint32_t>(ppmX));
    dpiY = DensityFromPerMeter(static_cast<uint32_t>(ppmY));
    return dpiX > 0 && dpiY > 0;
}

} // namespace

bool ParseTiffDensity(const uint8_t* data, size_t size, int frameIndex, int& dpiX,
                      int& dpiY) {
    dpiX = dpiY = 0;
    if (!data) return false;
    return ParseTiffIfdDensity(data, size, frameIndex, dpiX, dpiY);
}

bool ParseImageDensity(const uint8_t* data, size_t size, int& dpiX, int& dpiY) {
    dpiX = dpiY = 0;
    if (!data || size < 8) return false;
    if (data[0] == 0xFF && data[1] == 0xD8) return ParseJpegDensity(data, size, dpiX, dpiY);
    static const uint8_t kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    if (std::memcmp(data, kPngSig, 8) == 0) return ParsePngDensity(data, size, dpiX, dpiY);
    if (data[0] == 'B' && data[1] == 'M') return ParseBmpDensity(data, size, dpiX, dpiY);
    if ((data[0] == 'I' && data[1] == 'I') || (data[0] == 'M' && data[1] == 'M'))
        return ParseTiffDensity(data, size, 0, dpiX, dpiY);
    return false;
}

// ---------- 状态栏读数分栏几何（v1.6.7） ----------
int StatusReadoutPartStart(int statusWidth, int minStart, int textWidth, int textInset,
                           int rightMargin) {
    if (statusWidth <= 0) return 0;
    int want = statusWidth - rightMargin - textInset - (textWidth > 0 ? textWidth : 0);
    if (want < minStart) want = minStart;
    if (want > statusWidth) want = statusWidth;
    return want;
}

std::wstring BuildTabTooltip(const std::wstring& title, const std::wstring& path) {
    // 与 v1.6.2 书签两处同一口径：显式截断 + 省略号，长度恒有界
    // （<= 200+1 + 2 + 400+1），调用方定长缓冲怎么接都不会溢出。
    std::wstring t = title;
    if (t.size() > 200) t = t.substr(0, 200) + L"…";
    std::wstring p = path;
    if (p.size() > 400) p = p.substr(0, 400) + L"…";
    return t + L"\r\n" + p;
}

// ---------- 分段跳转 ----------
std::array<int, 8> SegmentFirstPages(const std::vector<PageRef>& pages) {
    std::array<int, 8> first;
    first.fill(-1);
    for (size_t i = 0; i < pages.size(); ++i) {
        int s = static_cast<int>(pages[i].seg);
        if (s >= 0 && s < 8 && first[static_cast<size_t>(s)] < 0)
            first[static_cast<size_t>(s)] = static_cast<int>(i);
    }
    return first;
}

const wchar_t* SegmentName(int seg) {
    static const wchar_t* names[8] = {L"封面", L"书名页", L"版权页", L"前言",
                                      L"目录", L"正文",   L"附属页", L"封底"};
    if (seg < 0 || seg > 7) return L"";
    return names[seg];
}

std::vector<FrontTocItem> PlanFrontTocItems(const std::array<int, 8>& first,
                                            const std::set<std::wstring>& topTitles) {
    // 原版短名（注意与 SegmentName 不同：第 2/3 段是「书名」「版权」）。
    static const wchar_t* kShort[5] = {L"封面", L"书名", L"版权", L"前言", L"目录"};
    std::vector<FrontTocItem> out;
    for (int seg = 0; seg < 5; ++seg) {
        if (first[static_cast<size_t>(seg)] < 0) continue;      // 书里无该段
        if (topTitles.count(kShort[seg])) continue;             // dat 已有同名顶层条目
        out.push_back({kShort[seg], seg});
    }
    return out;
}

// ---------- 设置 ----------
ReaderSettings LoadSettings(const std::wstring& iniPath) {
    ReaderSettings s;
    s.hasWindowRect = IniGetInt(iniPath, L"Window", L"HasRect", 0) != 0;
    s.winX = IniGetInt(iniPath, L"Window", L"X", s.winX);
    s.winY = IniGetInt(iniPath, L"Window", L"Y", s.winY);
    s.winW = IniGetInt(iniPath, L"Window", L"W", s.winW);
    s.winH = IniGetInt(iniPath, L"Window", L"H", s.winH);
    s.maximized = IniGetInt(iniPath, L"Window", L"Maximized", 0) != 0;
    int icon = IniGetInt(iniPath, L"View", L"ToolbarIconSize", s.toolbarIconSize);
    s.toolbarIconSize = (icon == 16 || icon == 24 || icon == 32) ? icon : 24;
    int dm = IniGetInt(iniPath, L"View", L"DisplayMode", s.displayMode);
    s.displayMode = (dm >= 0 && dm <= 3) ? dm : 0;
    s.flipRTL = IniGetInt(iniPath, L"View", L"FlipRTL", 0) != 0;
    s.firstAlone = IniGetInt(iniPath, L"View", L"FirstAlone", 1) != 0;
    int zm = IniGetInt(iniPath, L"View", L"ZoomMode", s.zoomMode);
    s.zoomMode = (zm >= 0 && zm <= 4) ? zm : 0;
    s.customScalePct = std::clamp(IniGetInt(iniPath, L"View", L"CustomScalePct", 100), 5, 800);
    s.showToolbar = IniGetInt(iniPath, L"View", L"ShowToolbar", 1) != 0;
    s.showStatus = IniGetInt(iniPath, L"View", L"ShowStatus", 1) != 0;
    s.showPanel = IniGetInt(iniPath, L"View", L"ShowPanel", 1) != 0;
    int tab = IniGetInt(iniPath, L"View", L"PanelTab", 0);
    s.panelTab = (tab >= 0 && tab <= 2) ? tab : 0;
    s.restoreSession = IniGetInt(iniPath, L"Session", L"RestoreSession", 1) != 0;
    s.restoreLastPage = IniGetInt(iniPath, L"Session", L"RestoreLastPage", 1) != 0;
    s.lastBook = IniGetString(iniPath, L"Session", L"LastBook", L"");
    s.lastPage = IniGetInt(iniPath, L"Session", L"LastPage", 0);
    s.pipeOn = IniGetInt(iniPath, L"Pipe", L"Enabled", 0) != 0;
    int ab = IniGetInt(iniPath, L"Pipe", L"AlphaBg", 0);
    s.alphaBg = (ab >= 0 && ab <= 3) ? ab : 0;
    // v1.6.6 一次性迁移：TocPageV166 标记不存在时不采信旧版存下的
    // TocShowPage（旧默认开），一律关；标记存在后按存值走（用户可在
    // 设置里重新勾开并被持久化）。SaveSettings 每次都补写标记键。
    bool tocMigrated = IniGetInt(iniPath, L"View", L"TocPageV166", 0) != 0;
    s.tocShowPage = tocMigrated && IniGetInt(iniPath, L"View", L"TocShowPage", 0) != 0;
    s.hiddenTbCmds = IniGetString(iniPath, L"View", L"HiddenTbCmds", L"");
    int ov = IniGetInt(iniPath, L"Ocr", L"Variant", 0);
    s.ocrVariant = (ov >= 0 && ov <= 3) ? ov : 0;
    return s;
}

bool SaveSettings(const std::wstring& iniPath, const ReaderSettings& s) {
    EnsureUnicodeIni(iniPath);
    bool ok = true; // &= 不短路：失败也把其余项写完，只汇总成败（v1.6.4 B1）
    ok &= IniSetInt(iniPath, L"Window", L"HasRect", s.hasWindowRect ? 1 : 0);
    ok &= IniSetInt(iniPath, L"Window", L"X", s.winX);
    ok &= IniSetInt(iniPath, L"Window", L"Y", s.winY);
    ok &= IniSetInt(iniPath, L"Window", L"W", s.winW);
    ok &= IniSetInt(iniPath, L"Window", L"H", s.winH);
    ok &= IniSetInt(iniPath, L"Window", L"Maximized", s.maximized ? 1 : 0);
    ok &= IniSetInt(iniPath, L"View", L"ToolbarIconSize", s.toolbarIconSize);
    ok &= IniSetInt(iniPath, L"View", L"DisplayMode", s.displayMode);
    ok &= IniSetInt(iniPath, L"View", L"FlipRTL", s.flipRTL ? 1 : 0);
    ok &= IniSetInt(iniPath, L"View", L"FirstAlone", s.firstAlone ? 1 : 0);
    ok &= IniSetInt(iniPath, L"View", L"ZoomMode", s.zoomMode);
    ok &= IniSetInt(iniPath, L"View", L"CustomScalePct", s.customScalePct);
    ok &= IniSetInt(iniPath, L"View", L"ShowToolbar", s.showToolbar ? 1 : 0);
    ok &= IniSetInt(iniPath, L"View", L"ShowStatus", s.showStatus ? 1 : 0);
    ok &= IniSetInt(iniPath, L"View", L"ShowPanel", s.showPanel ? 1 : 0);
    ok &= IniSetInt(iniPath, L"View", L"PanelTab", s.panelTab);
    ok &= IniSetInt(iniPath, L"Session", L"RestoreSession", s.restoreSession ? 1 : 0);
    ok &= IniSetInt(iniPath, L"Session", L"RestoreLastPage", s.restoreLastPage ? 1 : 0);
    ok &= IniSetString(iniPath, L"Session", L"LastBook", s.lastBook);
    ok &= IniSetInt(iniPath, L"Session", L"LastPage", s.lastPage);
    ok &= IniSetInt(iniPath, L"Pipe", L"Enabled", s.pipeOn ? 1 : 0);
    ok &= IniSetInt(iniPath, L"Pipe", L"AlphaBg", s.alphaBg);
    ok &= IniSetInt(iniPath, L"View", L"TocShowPage", s.tocShowPage ? 1 : 0);
    ok &= IniSetInt(iniPath, L"View", L"TocPageV166", 1); // v1.6.6 迁移标记（见 LoadSettings）
    ok &= IniSetString(iniPath, L"View", L"HiddenTbCmds", s.hiddenTbCmds);
    ok &= IniSetInt(iniPath, L"Ocr", L"Variant", s.ocrVariant);
    return ok;
}

// ---------- Zip 密码表 ----------
std::vector<std::wstring> LoadPasswords(const std::wstring& iniPath) {
    std::vector<std::wstring> out;
    int n = IniGetInt(iniPath, L"Passwords", L"Count", 0);
    for (int i = 0; i < n && i < 200; ++i) {
        std::wstring p = IniGetString(iniPath, L"Passwords", (L"P" + std::to_wstring(i)).c_str(), L"");
        if (!p.empty()) out.push_back(p);
    }
    return out;
}

bool SavePasswords(const std::wstring& iniPath, const std::vector<std::wstring>& pwds) {
    EnsureUnicodeIni(iniPath);
    bool ok = WritePrivateProfileStringW(L"Passwords", nullptr, nullptr, iniPath.c_str()) != FALSE;
    ok &= IniSetInt(iniPath, L"Passwords", L"Count", static_cast<int>(pwds.size()));
    for (size_t i = 0; i < pwds.size(); ++i)
        ok &= IniSetString(iniPath, L"Passwords", (L"P" + std::to_wstring(i)).c_str(), pwds[i]);
    return ok;
}

bool AddPassword(std::vector<std::wstring>& pwds, const std::wstring& pwd) {
    if (pwd.empty()) return false;
    for (const auto& p : pwds)
        if (p == pwd) return false;
    pwds.push_back(pwd);
    return true;
}

// ---------- 多书会话 ----------
bool SaveSessionBooks(const std::wstring& iniPath, const std::vector<std::wstring>& paths,
                      int active) {
    EnsureUnicodeIni(iniPath);
    bool ok = true;
    // 只清旧的 Book* 键（防缩组后残留）——同段还有 RestoreSession（设置项），整段删会误伤。
    for (int i = 0; i < 64; ++i)
        ok &= WritePrivateProfileStringW(L"Session", (L"Book" + std::to_wstring(i)).c_str(),
                                         nullptr, iniPath.c_str()) != FALSE;
    ok &= IniSetInt(iniPath, L"Session", L"Count", static_cast<int>(paths.size()));
    int act = paths.empty() ? 0 : std::clamp(active, 0, static_cast<int>(paths.size()) - 1);
    ok &= IniSetInt(iniPath, L"Session", L"Active", act);
    for (size_t i = 0; i < paths.size(); ++i)
        ok &= IniSetString(iniPath, L"Session", (L"Book" + std::to_wstring(i)).c_str(), paths[i]);
    return ok;
}

SessionBooks LoadSessionBooks(const std::wstring& iniPath) {
    SessionBooks sb;
    int n = IniGetInt(iniPath, L"Session", L"Count", 0);
    for (int i = 0; i < n && i < 64; ++i) {
        std::wstring p = IniGetString(iniPath, L"Session", (L"Book" + std::to_wstring(i)).c_str(), L"");
        if (!p.empty()) sb.paths.push_back(p);
    }
    sb.active = sb.paths.empty()
                    ? 0
                    : std::clamp(IniGetInt(iniPath, L"Session", L"Active", 0), 0,
                                 static_cast<int>(sb.paths.size()) - 1);
    return sb;
}

std::wstring NormalizePathKey(const std::wstring& path) {
    wchar_t full[1024];
    DWORD n = GetFullPathNameW(path.c_str(), static_cast<DWORD>(std::size(full)), full, nullptr);
    std::wstring s = (n > 0 && n < std::size(full)) ? std::wstring(full, n) : path;
    for (auto& c : s) {
        if (c == L'/') c = L'\\';
        c = static_cast<wchar_t>(towlower(c));
    }
    // 去尾部分隔符（但保留盘根 "c:\" 的那一个）。
    while (s.size() > 1 && s.back() == L'\\' &&
           !(s.size() == 3 && s[1] == L':'))
        s.pop_back();
    return s;
}

// ---------- 工具栏缩放组合框 ----------
const int kZoomComboPresets[] = {25, 50, 75, 100, 125, 150, 200, 300, 400};
const int kZoomComboPresetCount = 9;

double ComputeZoomScale(int zoomMode, bool contScroll, int vw, int vh,
                        int contentW, int contentH, double customScale) {
    if (contentW <= 0 || contentH <= 0) return 1.0;
    int zm = zoomMode;
    if (contScroll && (zm == 0 || zm == 2)) zm = 1; // 连续模式适页/适高退化适宽
    switch (zm) {
        case 0: return std::min(static_cast<double>(vw) / contentW,
                                static_cast<double>(vh) / contentH);
        case 1: return static_cast<double>(vw) / contentW;
        case 2: return static_cast<double>(vh) / contentH;
        case 3: return 1.0;
        case 4: return customScale;
    }
    return 1.0;
}

int ZoomDisplayPct(double scale) {
    if (!(scale > 0)) return 100;
    return static_cast<int>(scale * 100 + 0.5);
}

double ZoomScaleForPct(int pct) {
    pct = std::clamp(pct, 25, 400);
    return pct / 100.0;
}

bool ParseZoomPctInput(const std::wstring& text, int& outPct) {
    auto trim = [](const std::wstring& s) {
        size_t b = s.find_first_not_of(L" \t");
        if (b == std::wstring::npos) return std::wstring();
        size_t e = s.find_last_not_of(L" \t");
        return s.substr(b, e - b + 1);
    };
    std::wstring s = trim(text);
    if (!s.empty() && s.back() == L'%') s = trim(s.substr(0, s.size() - 1));
    if (s.empty()) return false;
    long v = 0;
    for (wchar_t c : s) {
        if (c < L'0' || c > L'9') return false;
        v = v * 10 + (c - L'0');
        if (v > 100000) return false; // 防溢出（合法域远小于此）
    }
    outPct = std::clamp(static_cast<int>(v), 25, 400);
    return true;
}

bool ZoomFocusClearSel(bool editFocused, bool userTouched) {
    return editFocused && !userTouched;
}

// ---------- 缩放框显示/编辑状态机（v1.4.1） ----------
ZoomBoxState ZoomBoxTransition(ZoomBoxState s, ZoomBoxEvent e) {
    using S = ZoomBoxState;
    using E = ZoomBoxEvent;
    switch (s) {
        case S::Display:
            if (e == E::ClickText) return S::Edit;
            if (e == E::ClickChevron || e == E::DropdownOpen) return S::Drop;
            return S::Display;
        case S::Edit:
            if (e == E::DropdownOpen || e == E::ClickChevron) return S::Drop;
            if (e == E::SelCommit || e == E::EditCommit || e == E::EditCancel ||
                e == E::FocusLost)
                return S::Display;
            return S::Edit;
        case S::Drop:
            if (e == E::SelCommit || e == E::FocusLost) return S::Display;
            if (e == E::DropdownCloseIdle) return S::Edit;
            return S::Drop;
    }
    return S::Display;
}

// ---------- 主窗口初始状态（v1.4.1） ----------
bool RectVisibleOnAnyMonitor(const WinRectI& r, const std::vector<WinRectI>& monitors) {
    if (r.w <= 0 || r.h <= 0) return false;
    for (const auto& m : monitors) {
        int ow = std::min(r.x + r.w, m.x + m.w) - std::max(r.x, m.x);
        int oh = std::min(r.y + r.h, m.y + m.h) - std::max(r.y, m.y);
        if (ow >= 100 && oh >= 60) return true;
    }
    return false;
}

InitialShow DecideInitialShow(bool hasSavedRect, bool savedMaximized, bool savedRectVisible) {
    if (!hasSavedRect) return InitialShow::Maximized;
    if (savedMaximized) return InitialShow::Maximized;
    return savedRectVisible ? InitialShow::Normal : InitialShow::Maximized;
}

// ---------- 连续滚动锚点补偿 ----------
double AnchorScrollY(const std::vector<AnchorPlaced>& oldLayout, double oldScale,
                     double oldScrollY, const std::vector<AnchorPlaced>& newLayout,
                     double newScale) {
    if (oldLayout.empty() || newLayout.empty() || oldScale <= 0 || newScale <= 0 ||
        oldScrollY <= 0)
        return -1.0;
    double scrollContent = oldScrollY / oldScale; // 视口顶边的内容坐标
    const AnchorPlaced* anchor = nullptr;
    for (const auto& p : oldLayout) {
        if (p.y + p.h > scrollContent) { anchor = &p; break; }
    }
    if (!anchor) return -1.0;
    double off = scrollContent - anchor->y; // 视口顶在锚点页内的偏移（内容坐标，可为负=落在行间隙）
    for (const auto& p : newLayout) {
        if (p.page == anchor->page) return (p.y + off) * newScale;
    }
    return -1.0;
}

// ---------- 打印页集与版式 ----------
std::vector<int> ComputePrintPages(int total, PrintRangeMode mode, int current,
                                   int from1, int to1, PrintParity parity) {
    std::vector<int> out;
    if (total <= 0) return out;
    int lo = 0, hi = total - 1;
    switch (mode) {
        case PrintRangeMode::All: break;
        case PrintRangeMode::Current:
            if (current < 0 || current >= total) return out;
            lo = hi = current;
            break;
        case PrintRangeMode::Range:
            // 只钳 from 的下限与 to 的上限；整段落在书外时 hi<lo → 空集，
            // 不把越界范围偷偷折到最后一页。
            lo = std::max(from1, 1) - 1;
            hi = std::min(to1, total) - 1;
            if (hi < lo) return out;
            break;
    }
    for (int i = lo; i <= hi; ++i) {
        int pageNo = i + 1; // 奇偶按 1 起页码
        if (parity == PrintParity::Odd && pageNo % 2 == 0) continue;
        if (parity == PrintParity::Even && pageNo % 2 == 1) continue;
        out.push_back(i);
    }
    return out;
}

PrintRect PrintSlotRect(int paperW, int paperH, int margin, bool twoUp, int slot, int gap) {
    PrintRect avail{margin, margin, std::max(0, paperW - margin * 2),
                    std::max(0, paperH - margin * 2)};
    if (!twoUp) return avail;
    // 沿长边二等分：横向纸左右分，纵向纸上下分。
    if (avail.w >= avail.h) {
        int half = (avail.w - gap) / 2;
        return slot == 0 ? PrintRect{avail.x, avail.y, half, avail.h}
                         : PrintRect{avail.x + half + gap, avail.y, avail.w - half - gap, avail.h};
    }
    int half = (avail.h - gap) / 2;
    return slot == 0 ? PrintRect{avail.x, avail.y, avail.w, half}
                     : PrintRect{avail.x, avail.y + half + gap, avail.w, avail.h - half - gap};
}

PrintRect PrintFitRect(int imgW, int imgH, const PrintRect& slot) {
    if (imgW <= 0 || imgH <= 0 || slot.w <= 0 || slot.h <= 0) return slot;
    double scale = std::min(static_cast<double>(slot.w) / imgW,
                            static_cast<double>(slot.h) / imgH);
    int w = std::max(1, static_cast<int>(imgW * scale));
    int h = std::max(1, static_cast<int>(imgH * scale));
    return PrintRect{slot.x + (slot.w - w) / 2, slot.y + (slot.h - h) / 2, w, h};
}

int LoadBookLastPage(const std::wstring& iniPath, const std::wstring& bookPath) {
    if (bookPath.empty()) return -1;
    return IniGetInt(iniPath, L"LastPages", bookPath.c_str(), -1);
}

bool SaveBookLastPage(const std::wstring& iniPath, const std::wstring& bookPath, int page) {
    if (bookPath.empty()) return false;
    EnsureUnicodeIni(iniPath);
    return IniSetInt(iniPath, L"LastPages", bookPath.c_str(), page);
}

// ---------- 二期：图像处理预设 ----------
// 序列化串是纯 ASCII（见 imgpipe），宽窄转换逐字直转即可。
namespace {
std::wstring SigToWide(const std::string& s) { return std::wstring(s.begin(), s.end()); }
std::string SigToNarrow(const std::wstring& w) {
    std::string s;
    s.reserve(w.size());
    for (wchar_t c : w) s.push_back(static_cast<char>(c & 0x7F));
    return s;
}
} // namespace

std::string LoadPipePresetForBook(const std::wstring& iniPath, const std::wstring& bookPath) {
    if (bookPath.empty()) return "";
    return SigToNarrow(IniGetString(iniPath, L"PipeBooks", bookPath.c_str(), L""));
}

bool SavePipePresetForBook(const std::wstring& iniPath, const std::wstring& bookPath,
                           const std::string& sig) {
    if (bookPath.empty()) return false;
    EnsureUnicodeIni(iniPath);
    return IniSetString(iniPath, L"PipeBooks", bookPath.c_str(), SigToWide(sig));
}

std::wstring LoadOcrIgnoreForBook(const std::wstring& iniPath, const std::wstring& bookPath) {
    if (bookPath.empty()) return L"";
    return IniGetString(iniPath, L"OcrIgnore", bookPath.c_str(), L"");
}

bool SaveOcrIgnoreForBook(const std::wstring& iniPath, const std::wstring& bookPath,
                          const std::wstring& rects) {
    if (bookPath.empty()) return false;
    EnsureUnicodeIni(iniPath);
    return IniSetString(iniPath, L"OcrIgnore", bookPath.c_str(), rects);
}

std::string LoadPipeDefault(const std::wstring& iniPath) {
    return SigToNarrow(IniGetString(iniPath, L"Pipe", L"Default", L""));
}

bool SavePipeDefault(const std::wstring& iniPath, const std::string& sig) {
    EnsureUnicodeIni(iniPath);
    return IniSetString(iniPath, L"Pipe", L"Default", SigToWide(sig));
}

// ---------- MRU ----------
void MruList::Add(const std::wstring& path) {
    if (path.empty()) return;
    Remove(path);
    items.insert(items.begin(), path);
    if (items.size() > kMax) items.resize(kMax);
}

void MruList::Remove(const std::wstring& path) {
    items.erase(std::remove(items.begin(), items.end(), path), items.end());
}

MruList LoadMru(const std::wstring& iniPath) {
    MruList m;
    int count = IniGetInt(iniPath, L"MRU", L"Count", 0);
    for (int i = 0; i < count && m.items.size() < MruList::kMax; ++i) {
        std::wstring key = L"File" + std::to_wstring(i);
        std::wstring v = IniGetString(iniPath, L"MRU", key.c_str(), L"");
        if (!v.empty() &&
            std::find(m.items.begin(), m.items.end(), v) == m.items.end())
            m.items.push_back(v);
    }
    return m;
}

bool SaveMru(const std::wstring& iniPath, const MruList& mru) {
    EnsureUnicodeIni(iniPath);
    // 先整节清空再重写，避免删项后残留旧键。
    bool ok = WritePrivateProfileStringW(L"MRU", nullptr, nullptr, iniPath.c_str()) != FALSE;
    ok &= IniSetInt(iniPath, L"MRU", L"Count", static_cast<int>(mru.items.size()));
    for (size_t i = 0; i < mru.items.size(); ++i) {
        std::wstring key = L"File" + std::to_wstring(static_cast<int>(i));
        ok &= IniSetString(iniPath, L"MRU", key.c_str(), mru.items[i]);
    }
    return ok;
}

// ---------- 书签 ----------
std::vector<BookmarkItem> LoadBookmarks(const std::wstring& iniPath) {
    std::vector<BookmarkItem> out;
    int count = IniGetInt(iniPath, L"Bookmarks", L"Count", 0);
    for (int i = 0; i < count; ++i) {
        std::wstring base = std::to_wstring(i);
        BookmarkItem bm;
        bm.bookPath = IniGetString(iniPath, L"Bookmarks", (L"Path" + base).c_str(), L"");
        bm.page = IniGetInt(iniPath, L"Bookmarks", (L"Page" + base).c_str(), 0);
        bm.name = IniGetString(iniPath, L"Bookmarks", (L"Name" + base).c_str(), L"");
        if (!bm.bookPath.empty()) out.push_back(bm);
    }
    return out;
}

bool SaveBookmarks(const std::wstring& iniPath, const std::vector<BookmarkItem>& items) {
    EnsureUnicodeIni(iniPath);
    // 失败保护（v1.6.4 B1）：先探写 Count——INI 完全不可写时在此返回
    // false，旧 [Bookmarks] 整段原样保留；探写成功后才清段重写，中途
    // 失败汇总返回 false（调用方提示用户，内存中的书签仍在）。
    if (!IniSetInt(iniPath, L"Bookmarks", L"Count", static_cast<int>(items.size())))
        return false;
    bool ok = WritePrivateProfileStringW(L"Bookmarks", nullptr, nullptr, iniPath.c_str()) != FALSE;
    ok &= IniSetInt(iniPath, L"Bookmarks", L"Count", static_cast<int>(items.size()));
    for (size_t i = 0; i < items.size(); ++i) {
        std::wstring base = std::to_wstring(static_cast<int>(i));
        ok &= IniSetString(iniPath, L"Bookmarks", (L"Path" + base).c_str(), items[i].bookPath);
        ok &= IniSetInt(iniPath, L"Bookmarks", (L"Page" + base).c_str(), items[i].page);
        ok &= IniSetString(iniPath, L"Bookmarks", (L"Name" + base).c_str(), items[i].name);
    }
    return ok;
}

bool UpsertBookmark(std::vector<BookmarkItem>& items, const BookmarkItem& bm) {
    for (auto& it : items) {
        if (it.bookPath == bm.bookPath && it.page == bm.page) {
            it.name = bm.name;
            return false;
        }
    }
    items.push_back(bm);
    return true;
}

bool RemoveBookmarkAt(std::vector<BookmarkItem>& items, size_t index) {
    if (index >= items.size()) return false;
    items.erase(items.begin() + static_cast<long>(index));
    return true;
}

std::vector<size_t> BookmarkIndicesForBook(const std::vector<BookmarkItem>& items,
                                           const std::wstring& bookPath) {
    std::vector<size_t> out;
    for (size_t i = 0; i < items.size(); ++i)
        if (items[i].bookPath == bookPath) out.push_back(i);
    return out;
}
