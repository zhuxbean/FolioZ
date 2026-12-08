// ViewLogic 实现：双页配对 / 分段映射 / INI 持久化（设置、MRU、书签、每书页码）。
#include "viewlogic.h"

#include <windows.h>

#include <algorithm>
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

namespace {
// 读数文案的公共实现：dpiSlot=true（7 参口径）时 DPI 位置恒有内容——
// 有值写数字，未知写横杠 "-"（v3.1.5，Mars：没有 dpi 就显示横杠）；
// dpiSlot=false（旧 5 参口径）时保持原版式样，不写 DPI 段。
std::wstring FormatImageReadoutImpl(int seq, int total, int w, int h, bool hasDims,
                                    double dpiX, double dpiY, bool dpiSlot) {
    if (seq < 1 || total < 1 || seq > total) return L"";
    wchar_t buf[96];
    if (hasDims && w > 0 && h > 0) {
        // DPI：横纵一致只写一个数，否则写 WxH；<=0 表示未知。
        int dx = static_cast<int>(dpiX + 0.5);
        int dy = static_cast<int>(dpiY + 0.5);
        if (dx > 0 && dy > 0) {
            if (dx == dy)
                swprintf_s(buf, L"%d / %d  %d*%d  %ddpi", seq, total, w, h, dx);
            else
                swprintf_s(buf, L"%d / %d  %d*%d  %dx%ddpi", seq, total, w, h, dx, dy);
        } else if (dpiSlot) {
            swprintf_s(buf, L"%d / %d  %d*%d  -", seq, total, w, h);
        } else {
            swprintf_s(buf, L"%d / %d  %d*%d", seq, total, w, h);
        }
    } else {
        swprintf_s(buf, L"%d / %d", seq, total);
    }
    return buf;
}
} // namespace

std::wstring FormatImageReadout(int seq, int total, int w, int h, bool hasDims) {
    return FormatImageReadoutImpl(seq, total, w, h, hasDims, 0, 0, false);
}

std::wstring FormatImageReadout(int seq, int total, int w, int h, bool hasDims,
                                double dpiX, double dpiY) {
    return FormatImageReadoutImpl(seq, total, w, h, hasDims, dpiX, dpiY, true);
}

// ---------- 源图像字节 DPI 解析（WIC 无元数据时的兜底，v3.1.5） ----------
// 只认内嵌的真实值：找到才返回 true；未找到返回 false，绝不给默认值。
namespace {

uint16_t RdU16(const uint8_t* p, bool le) {
    return le ? static_cast<uint16_t>(p[0] | (p[1] << 8))
              : static_cast<uint16_t>((p[0] << 8) | p[1]);
}
uint32_t RdU32(const uint8_t* p, bool le) {
    return le ? (static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                 (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24))
              : ((static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
                 (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]));
}

// TIFF IFD0 的 Resolution：XResolution 0x011A、YResolution 0x011B
//（RATIONAL = num/den 两个 uint32）、ResolutionUnit 0x0128（SHORT：
// 2=英寸，3=厘米，1=无单位则视为未找到）。p 指向 TIFF 头（"II*\0" /
// "MM\0*"），EXIF 的 APP1 段去掉 "Exif\0\0" 后也是这个布局。
bool ParseTiffDpi(const uint8_t* p, size_t n, double& dx, double& dy) {
    if (n < 8) return false;
    bool le;
    if (p[0] == 'I' && p[1] == 'I') le = true;
    else if (p[0] == 'M' && p[1] == 'M') le = false;
    else return false;
    if (RdU16(p + 2, le) != 42) return false;
    uint32_t ifdOff = RdU32(p + 4, le);
    if (ifdOff + 2 > n) return false;
    uint16_t count = RdU16(p + ifdOff, le);
    double rx = 0, ry = 0;
    int unit = 2; // 缺省按英寸计
    size_t pos = static_cast<size_t>(ifdOff) + 2;
    for (uint16_t i = 0; i < count; ++i) {
        if (pos + 12 > n) break;
        uint16_t tag = RdU16(p + pos, le);
        uint16_t type = RdU16(p + pos + 2, le);
        uint32_t cnt = RdU32(p + pos + 4, le);
        const uint8_t* val = p + pos + 8;
        if (tag == 0x011A || tag == 0x011B) {
            // RATIONAL：count 个 num/den；只要第 1 个。8 字节存不进值域，
            // val 字段放的是偏移。
            if (type == 5 && cnt >= 1) {
                uint32_t off = RdU32(val, le);
                if (off + 8 <= n) {
                    uint32_t num = RdU32(p + off, le);
                    uint32_t den = RdU32(p + off + 4, le);
                    if (den != 0) {
                        double v = static_cast<double>(num) / den;
                        if (tag == 0x011A) rx = v;
                        else ry = v;
                    }
                }
            }
        } else if (tag == 0x0128 && type == 3 && cnt >= 1) {
            unit = RdU16(val, le);
        }
        pos += 12;
    }
    if (rx <= 0 && ry <= 0) return false;
    if (unit == 1) return false; // 无单位：数值没有物理意义
    if (unit == 3) { // 厘米 → 英寸
        if (rx > 0) rx *= 2.54;
        if (ry > 0) ry *= 2.54;
    }
    dx = rx > 0 ? rx : ry;
    dy = ry > 0 ? ry : rx;
    return dx > 0 && dy > 0;
}

bool ParseJpegDpi(const uint8_t* p, size_t n, double& dx, double& dy) {
    if (n < 4 || p[0] != 0xFF || p[1] != 0xD8) return false;
    size_t i = 2;
    while (i + 4 <= n) {
        if (p[i] != 0xFF) {
            ++i;
            continue;
        }
        uint8_t marker = p[i + 1];
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD9)) {
            i += 2;
            continue;
        }
        if (marker == 0xDA) break; // SOS：头部信息已齐
        size_t segLen = (static_cast<size_t>(p[i + 2]) << 8) | p[i + 3];
        if (segLen < 2 || i + 2 + segLen > n) break;
        if (marker == 0xE0 && segLen >= 16 && std::memcmp(p + i + 4, "JFIF\0", 5) == 0) {
            uint8_t units = p[i + 11];
            int xd = (p[i + 12] << 8) | p[i + 13];
            int yd = (p[i + 14] << 8) | p[i + 15];
            if (units == 1 && xd > 0 && yd > 0) {
                dx = xd;
                dy = yd;
                return true;
            }
            if (units == 2 && xd > 0 && yd > 0) {
                dx = xd * 2.54;
                dy = yd * 2.54;
                return true;
            }
        }
        if (marker == 0xE1 && segLen >= 8 && std::memcmp(p + i + 4, "Exif\0\0", 6) == 0) {
            if (ParseTiffDpi(p + i + 10, segLen - 8, dx, dy)) return true;
        }
        i += 2 + segLen;
    }
    return false;
}

bool ParsePngDpi(const uint8_t* p, size_t n, double& dx, double& dy) {
    static const uint8_t kSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    if (n < 8 || std::memcmp(p, kSig, 8) != 0) return false;
    size_t pos = 8;
    while (pos + 8 <= n) {
        uint32_t len = (static_cast<uint32_t>(p[pos]) << 24) |
                       (static_cast<uint32_t>(p[pos + 1]) << 16) |
                       (static_cast<uint32_t>(p[pos + 2]) << 8) | p[pos + 3];
        if (pos + 12 + len > n) break;
        const uint8_t* type = p + pos + 4;
        const uint8_t* data = p + pos + 8;
        if (std::memcmp(type, "pHYs", 4) == 0 && len >= 9 && data[8] == 1) {
            uint32_t px = (static_cast<uint32_t>(data[0]) << 24) |
                          (static_cast<uint32_t>(data[1]) << 16) |
                          (static_cast<uint32_t>(data[2]) << 8) | data[3];
            uint32_t py = (static_cast<uint32_t>(data[4]) << 24) |
                          (static_cast<uint32_t>(data[5]) << 16) |
                          (static_cast<uint32_t>(data[6]) << 8) | data[7];
            if (px > 0 && py > 0) {
                dx = px * 0.0254; // 像素/米 → DPI
                dy = py * 0.0254;
                return true;
            }
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + len;
    }
    return false;
}

} // namespace

bool ParseImageDpiFromBytes(const std::vector<uint8_t>& bytes, double& dpiX, double& dpiY) {
    if (bytes.empty()) return false;
    const uint8_t* p = bytes.data();
    size_t n = bytes.size();
    if (ParseJpegDpi(p, n, dpiX, dpiY)) return true;
    if (ParsePngDpi(p, n, dpiX, dpiY)) return true;
    // 裸 TIFF（"II*\0" / "MM\0*" 开头）直接按 IFD 解析。
    if (ParseTiffDpi(p, n, dpiX, dpiY)) return true;
    return false;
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
    s.explorerShell = IniGetInt(iniPath, L"View", L"ExplorerShell", 0) != 0;
    s.fileAssoc = IniGetInt(iniPath, L"View", L"FileAssoc", 0) != 0;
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
    ok &= IniSetInt(iniPath, L"View", L"ExplorerShell", s.explorerShell ? 1 : 0);
    ok &= IniSetInt(iniPath, L"View", L"FileAssoc", s.fileAssoc ? 1 : 0);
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

// ---------- 剪贴板导入（v3.1.6） ----------
namespace {

// datcodec 的 Trim/SplitLines 在其匿名命名空间，不跨文件；这里自备一份。
std::wstring ClipTrim(const std::wstring& s) {
    size_t b = s.find_first_not_of(L" \t");
    if (b == std::wstring::npos) return L"";
    size_t e = s.find_last_not_of(L" \t");
    return s.substr(b, e - b + 1);
}

std::vector<std::wstring> ClipSplitLines(const std::wstring& text) {
    std::vector<std::wstring> lines;
    std::wstring cur;
    auto flush = [&]() {
        if (!cur.empty()) {
            lines.push_back(cur);
            cur.clear();
        }
    };
    for (wchar_t ch : text) {
        if (ch == L'\r' || ch == L'\n') flush();
        else cur.push_back(ch);
    }
    flush();
    return lines;
}

} // namespace

// 剪贴板键 → FolioZ 键。映射口径来自显SS v6.0.3 的两条路径：
// formatBookInfo 的固定 10 字段（书名、ss号、作者、出版社、出版日期、ISBN号、
// 页数、中图分类号、dxNumber、URL）与 GetBookInfoByHtml 从详情页 dd/li 行
// 抓的标签（冒号前原文，如 内容简介）；复制模式会跳过「内容提要」标签的行，
// 但标成「内容简介」的行会原样进剪贴板，故 内容简介 / 内容提要 / 摘要
// 三种写法都认到 内容提要（冒号、等号两种分隔符都认）。
// 映射表之外的键：恰好等于 16 个已知键之一的直通，其余忽略；
// ISBN号 / URL 在 FolioZ 的 16 键之外，按未知键原样保留（保存时写回）。
std::vector<std::wstring> ParseClipboardBookInfo(const std::wstring& text, BookInfoData& out) {
    static const std::pair<const wchar_t*, const wchar_t*> kKeyMap[] = {
        {L"书名", L"书名"},
        {L"ss号", L"SS号"},
        {L"SS号", L"SS号"},
        {L"作者", L"作者"},
        {L"出版社", L"出版社"},
        {L"出版日期", L"出版日期"},
        {L"页数", L"页数"},
        {L"主题词", L"主题词"},
        {L"中图分类号", L"中图法分类号"},
        {L"dxNumber", L"DX号"},
        {L"DX号", L"DX号"},
        {L"内容简介", L"内容提要"},
        {L"内容提要", L"内容提要"},
        {L"摘要", L"内容提要"},
        {L"ISBN号", L"ISBN号"},
        {L"ISBN", L"ISBN号"},
        {L"URL", L"URL"},
    };
    std::vector<std::wstring> imported;
    for (const auto& rawLine : ClipSplitLines(text)) {
        std::wstring line = ClipTrim(rawLine);
        if (line.empty()) continue;
        if (line.front() == L'[') continue; // [General Information] 等节头行
        size_t sep = std::wstring::npos; // 第一个分隔符：全角冒号 / 半角冒号 / 等号
        for (size_t i = 0; i < line.size(); ++i) {
            wchar_t c = line[i];
            if (c == L'：' || c == L':' || c == L'=') { sep = i; break; }
        }
        if (sep == std::wstring::npos) continue;
        std::wstring key = ClipTrim(line.substr(0, sep));
        std::wstring val = ClipTrim(line.substr(sep + 1));
        if (key.empty() || val.empty()) continue;
        std::wstring target;
        bool found = false;
        for (const auto& m : kKeyMap) {
            if (key == m.first) { target = m.second; found = true; break; }
        }
        if (!found) { // 映射表之外：恰好是 16 个已知键之一的直通
            for (const auto& k : KnownInfoKeys()) {
                if (key == k) { target = k; found = true; break; }
            }
        }
        if (!found) continue;
        InfoSetKey(out, target, val);
        if (std::find(imported.begin(), imported.end(), target) == imported.end())
            imported.push_back(target);
    }
    return imported;
}

// 内容提要多行框的值写回前折成单行（v3.1.6）：\r\n 折成一个空格，
// 单独的 \r 或 \n 各折成一个空格。
std::wstring FlattenBookInfoValue(const std::wstring& v) {
    std::wstring out;
    out.reserve(v.size());
    for (size_t i = 0; i < v.size(); ++i) {
        wchar_t c = v[i];
        if (c == L'\r') {
            if (i + 1 < v.size() && v[i + 1] == L'\n') ++i;
            out.push_back(L' ');
        } else if (c == L'\n') {
            out.push_back(L' ');
        } else {
            out.push_back(c);
        }
    }
    return out;
}
