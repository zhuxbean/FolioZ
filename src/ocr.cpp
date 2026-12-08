// OCR 子系统纯逻辑实现（契约见 ocr.h）。无 GUI 依赖；ProbeOcrPack 用
// Win32 文件 API（uvzcore 既有口径，测试在 Wine 下以真实临时目录验证）。
#include "ocr.h"

#include <windows.h>

#include <algorithm>
#include <cmath>

namespace {

int MedianOf(std::vector<int> v, int fallback) {
    if (v.empty()) return fallback;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// 连续坐标下把点 (x,y) 在 W×H 图内顺时针旋转 deg（0/90/180/270）。
void RotatePointCw(double x, double y, int W, int H, int deg, double& rx, double& ry) {
    switch (((deg % 360) + 360) % 360) {
        case 90: rx = H - y; ry = x; break;
        case 180: rx = W - x; ry = H - y; break;
        case 270: rx = y; ry = W - x; break;
        default: rx = x; ry = y; break;
    }
}

OcrBox MapBoxImpl(const OcrCoordXform& xf, const OcrBox& b, bool toSource) {
    if (b.Empty()) return b;
    // 变换链（源图 -> OCR 输入图）：源点 -[顺时针 rotDeg]-> 旋转帧
    // -[减 off]-> 全分辨率显示页帧 -[× inScale]-> OCR 输入帧。
    // toSource 走逆链：÷ inScale -> 加 off -> 逆旋转（= 顺时针 360-deg）。
    double xs[4] = {static_cast<double>(b.x0), static_cast<double>(b.x1),
                    static_cast<double>(b.x0), static_cast<double>(b.x1)};
    double ys[4] = {static_cast<double>(b.y0), static_cast<double>(b.y0),
                    static_cast<double>(b.y1), static_cast<double>(b.y1)};
    double mnx = 1e18, mny = 1e18, mxx = -1e18, mxy = -1e18;
    const double sc = xf.inScale > 0 ? xf.inScale : 1.0;
    for (int i = 0; i < 4; ++i) {
        double x = xs[i], y = ys[i];
        if (toSource) {
            x = x / sc + xf.offX;
            y = y / sc + xf.offY;
            RotatePointCw(x, y, xf.rotW, xf.rotH, 360 - (((xf.rotDeg % 360) + 360) % 360),
                          x, y);
        } else {
            double tx, ty;
            RotatePointCw(x, y, xf.srcW, xf.srcH, xf.rotDeg, tx, ty);
            x = (tx - xf.offX) * sc;
            y = (ty - xf.offY) * sc;
        }
        mnx = std::min(mnx, x); mxx = std::max(mxx, x);
        mny = std::min(mny, y); mxy = std::max(mxy, y);
    }
    OcrBox r;
    r.x0 = static_cast<int>(std::floor(mnx + 0.5));
    r.y0 = static_cast<int>(std::floor(mny + 0.5));
    r.x1 = static_cast<int>(std::floor(mxx + 0.5));
    r.y1 = static_cast<int>(std::floor(mxy + 0.5));
    const int limW = toSource ? xf.srcW : 0; // 输入图尺寸不在 xform 内，反向不钳
    if (toSource && limW > 0) {
        r.x0 = std::clamp(r.x0, 0, xf.srcW);
        r.x1 = std::clamp(r.x1, 0, xf.srcW);
        r.y0 = std::clamp(r.y0, 0, xf.srcH);
        r.y1 = std::clamp(r.y1, 0, xf.srcH);
    }
    return r;
}

std::wstring TrimW(const std::wstring& s) {
    size_t b = s.find_first_not_of(L" \t\r\n");
    if (b == std::wstring::npos) return L"";
    size_t e = s.find_last_not_of(L" \t\r\n");
    return s.substr(b, e - b + 1);
}

} // namespace

OcrBox MapBoxToSource(const OcrCoordXform& xf, const OcrBox& b) {
    return MapBoxImpl(xf, b, true);
}

OcrBox MapBoxFromSource(const OcrCoordXform& xf, const OcrBox& b) {
    return MapBoxImpl(xf, b, false);
}

OcrBox UnionBoxes(const std::vector<OcrWord>& words) {
    OcrBox r;
    bool first = true;
    for (const auto& w : words) {
        if (w.box.Empty()) continue;
        if (first) {
            r = w.box;
            first = false;
        } else {
            r.x0 = std::min(r.x0, w.box.x0);
            r.y0 = std::min(r.y0, w.box.y0);
            r.x1 = std::max(r.x1, w.box.x1);
            r.y1 = std::max(r.y1, w.box.y1);
        }
    }
    return r;
}

std::wstring ComposeLineText(const std::vector<OcrWord>& words, bool cjk) {
    std::wstring out;
    for (const auto& w : words) {
        std::wstring t = TrimW(w.text);
        if (t.empty()) continue;
        if (!out.empty() && !cjk) out += L' ';
        out += t;
    }
    return out;
}

bool DetectVerticalPage(const std::vector<OcrLine>& lines) {
    if (lines.empty()) return false;
    int vert = 0, total = 0;
    for (const auto& l : lines) {
        if (l.box.Empty()) continue;
        ++total;
        if (l.box.H() > 2 * l.box.W()) ++vert;
    }
    return total > 0 && vert * 5 >= total * 3; // >= 60%
}

void SortReadingOrder(std::vector<OcrLine>& lines, bool vertical) {
    if (lines.empty()) return;
    struct Item {
        OcrLine* line;
        double xc, yc;
    };
    std::vector<int> hs, ws;
    for (const auto& l : lines) {
        if (!l.box.Empty()) {
            hs.push_back(l.box.H());
            ws.push_back(l.box.W());
        }
    }
    const int medH = MedianOf(hs, 20);
    const int medW = MedianOf(ws, 20);
    std::vector<Item> items;
    items.reserve(lines.size());
    for (auto& l : lines) {
        l.vertical = vertical;
        items.push_back({&l, (l.box.x0 + l.box.x1) / 2.0, (l.box.y0 + l.box.y1) / 2.0});
    }
    std::vector<std::vector<Item>> groups;
    if (vertical) {
        const double tol = std::max(medW * 0.5, 10.0);
        std::sort(items.begin(), items.end(),
                  [](const Item& a, const Item& b) { return a.xc > b.xc; });
        for (auto& it : items) {
            if (!groups.empty() && std::fabs(groups.back().front().xc - it.xc) <= tol)
                groups.back().push_back(it);
            else
                groups.push_back({it});
        }
        std::vector<OcrLine> out;
        for (auto& g : groups) {
            std::sort(g.begin(), g.end(), [](const Item& a, const Item& b) {
                return a.line->box.y0 < b.line->box.y0;
            });
            for (auto& it : g) out.push_back(std::move(*it.line));
        }
        lines = std::move(out);
    } else {
        const double tol = std::max(medH * 0.5, 8.0);
        std::sort(items.begin(), items.end(),
                  [](const Item& a, const Item& b) { return a.yc < b.yc; });
        for (auto& it : items) {
            if (!groups.empty() && std::fabs(groups.back().front().yc - it.yc) <= tol)
                groups.back().push_back(it);
            else
                groups.push_back({it});
        }
        std::vector<OcrLine> out;
        for (auto& g : groups) {
            std::sort(g.begin(), g.end(), [](const Item& a, const Item& b) {
                return a.line->box.x0 < b.line->box.x0;
            });
            for (auto& it : g) out.push_back(std::move(*it.line));
        }
        lines = std::move(out);
    }
    for (size_t i = 0; i < lines.size(); ++i) lines[i].order = static_cast<int>(i);
}

void MergeParagraphs(OcrPageResult& r) {
    r.blocks.clear();
    for (auto& l : r.lines) l.blockId = -1;
    if (r.lines.empty()) return;
    std::vector<int> hs, ws;
    for (const auto& l : r.lines) {
        if (!l.box.Empty()) {
            hs.push_back(l.box.H());
            ws.push_back(l.box.W());
        }
    }
    const int medH = MedianOf(hs, 20);
    const int medW = MedianOf(ws, 20);
    auto samePara = [&](const OcrLine& prev, const OcrLine& next) {
        if (!r.vertical) {
            int gap = next.box.y0 - prev.box.y1;
            if (gap > medH * 8 / 5) return false;                    // 净距 > 1.6×行高
            if (next.box.x0 > prev.box.x1) return false;             // 行首越过上行行尾
            if (std::abs(next.box.x0 - prev.box.x0) >= medH * 6 / 5) // 缩进差 >= 1.2×行高
                return false;
            return true;
        }
        int gap = prev.box.x0 - next.box.x1; // 竖排：列自右向左推进
        if (gap > medW * 8 / 5) return false;
        if (next.box.y0 > prev.box.y1) return false;
        if (std::abs(next.box.y0 - prev.box.y0) >= medW * 6 / 5) return false;
        return true;
    };
    OcrBlock cur;
    auto flush = [&]() {
        if (cur.lineIdx.empty()) return;
        cur.paraId = static_cast<int>(r.blocks.size());
        for (int li : cur.lineIdx) r.lines[static_cast<size_t>(li)].blockId = cur.paraId;
        r.blocks.push_back(cur);
        cur = OcrBlock();
    };
    for (size_t i = 0; i < r.lines.size(); ++i) {
        const OcrLine& l = r.lines[i];
        if (!cur.lineIdx.empty() && !samePara(r.lines[i - 1], l)) flush();
        if (cur.lineIdx.empty()) {
            cur.box = l.box;
        } else {
            cur.box.x0 = std::min(cur.box.x0, l.box.x0);
            cur.box.y0 = std::min(cur.box.y0, l.box.y0);
            cur.box.x1 = std::max(cur.box.x1, l.box.x1);
            cur.box.y1 = std::max(cur.box.y1, l.box.y1);
        }
        cur.lineIdx.push_back(static_cast<int>(i));
    }
    flush();
}

std::wstring BuildPlainText(const OcrPageResult& r) {
    // 段内各行是同一逻辑行的视觉折行，直连即原文（CJK 口径）；段间空行。
    // blocks 为空（未跑段落合并）时退化为逐行 CRLF 相接。
    std::wstring out;
    if (!r.blocks.empty()) {
        bool firstBlock = true;
        for (const auto& b : r.blocks) {
            if (!firstBlock) out += L"\r\n\r\n";
            firstBlock = false;
            for (int li : b.lineIdx) {
                if (li < 0 || li >= static_cast<int>(r.lines.size())) continue;
                out += r.lines[static_cast<size_t>(li)].text;
            }
        }
    } else {
        bool first = true;
        for (const auto& l : r.lines) {
            if (!first) out += L"\r\n";
            out += l.text;
            first = false;
        }
    }
    return out;
}

void CalcOcrDownscale(int w, int h, int maxDim, int& outW, int& outH, double& scale) {
    outW = w;
    outH = h;
    scale = 1.0;
    int longest = std::max(w, h);
    if (longest <= maxDim || longest <= 0) return;
    scale = static_cast<double>(maxDim) / longest;
    outW = std::max(1, static_cast<int>(w * scale + 0.5));
    outH = std::max(1, static_cast<int>(h * scale + 0.5));
}

// ---------- 组件包探测 ----------
bool ParsePackVersion(const std::wstring& text, int& major, int& minor) {
    major = 0;
    minor = 0;
    size_t i = text.find_first_not_of(L" \t\r\n");
    if (i == std::wstring::npos || !iswdigit(text[i])) return false;
    long maj = 0;
    while (i < text.size() && iswdigit(text[i])) {
        maj = maj * 10 + (text[i] - L'0');
        ++i;
    }
    long min = 0;
    if (i < text.size() && text[i] == L'.') {
        ++i;
        bool any = false;
        while (i < text.size() && iswdigit(text[i])) {
            min = min * 10 + (text[i] - L'0');
            ++i;
            any = true;
        }
        if (!any) return false;
    }
    major = static_cast<int>(maj);
    minor = static_cast<int>(min);
    return true;
}

OcrPackProbe ProbeOcrPack(const std::wstring& baseDir) {
    OcrPackProbe r;
    std::wstring dir = baseDir;
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
    dir += kOcrPackDirName;
    DWORD attr = GetFileAttributesW(dir.c_str());
    r.dirExists = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!r.dirExists) return r;
    std::wstring vf = dir + L"\\" + kOcrPackVersionFile;
    HANDLE h = CreateFileW(vf.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return r;
    char buf[1024] = {};
    DWORD got = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);
    // 版本串为 ASCII 数字与点，直接逐字节拓宽（非 ASCII 字节截断处理）。
    std::wstring text;
    for (DWORD i = 0; i < got && buf[i] != '\n' && buf[i] != '\r'; ++i)
        text += static_cast<wchar_t>(static_cast<unsigned char>(buf[i]));
    int maj = 0, min = 0;
    if (!ParsePackVersion(text, maj, min)) return r;
    r.version = std::to_wstring(maj) + L"." + std::to_wstring(min);
    r.present = maj == kOcrPackMajor;
    r.v5Present = ProbePackModelSet(dir, 5).complete;
    return r;
}

PackModelSet ProbePackModelSet(const std::wstring& packDir, int variant) {
    // 包内模型布局（与包内 README 一致，文件名保留上游原名以便溯源）：
    // v4: models/ch_PP-OCRv4_det_infer.onnx 等；v5: models-v5/…。
    static const wchar_t* kV4Det = L"models\\ch_PP-OCRv4_det_infer.onnx";
    static const wchar_t* kV4Cls = L"models\\ch_ppocr_mobile_v2.0_cls_infer.onnx";
    static const wchar_t* kV4Rec = L"models\\ch_PP-OCRv4_rec_infer.onnx";
    static const wchar_t* kV5Det = L"models-v5\\ch_PP-OCRv5_det_mobile.onnx";
    static const wchar_t* kV5Cls = L"models-v5\\ch_PP-LCNet_x0_25_textline_ori_cls_mobile.onnx";
    static const wchar_t* kV5Rec = L"models-v5\\ch_PP-OCRv5_rec_mobile.onnx";
    PackModelSet s;
    std::wstring base = packDir;
    if (!base.empty() && base.back() != L'\\' && base.back() != L'/') base += L'\\';
    auto fileOk = [](const std::wstring& p) {
        DWORD a = GetFileAttributesW(p.c_str());
        return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
    };
    if (variant == 5) {
        s.detPath = base + kV5Det;
        s.clsPath = base + kV5Cls;
        s.recPath = base + kV5Rec;
    } else {
        s.detPath = base + kV4Det;
        s.clsPath = base + kV4Cls;
        s.recPath = base + kV4Rec;
    }
    s.complete = fileOk(s.detPath) && fileOk(s.clsPath) && fileOk(s.recPath);
    return s;
}

namespace {
// 组件包活动引擎的显示名/状态行（版本串来自 version.txt 探测）。
std::wstring PackDisplayName(const OcrPackProbe& pack, int variant) {
    std::wstring n = L"PP-OCR 组件包";
    if (!pack.version.empty()) n += L" " + pack.version;
    n += variant == 5 ? L"（v5 mobile）" : L"（v4 mobile）";
    return n;
}
} // namespace

OcrEngineStatus SummarizeOcrEngines(const OcrPackProbe& pack, bool systemAvailable,
                                    const std::wstring& systemName, OcrVariantPref pref) {
    OcrEngineStatus s;
    s.pack = pack;
    s.systemAvailable = systemAvailable;
    s.systemName = systemName;
    auto usePack = [&](int variant, const std::wstring& note) {
        s.active = OcrEngineKind::Pack;
        s.activeVariant = variant;
        s.activeName = PackDisplayName(pack, variant);
        s.statusLine = L"当前引擎：" + s.activeName + note;
    };
    auto useSystem = [&](const std::wstring& note) {
        s.active = OcrEngineKind::System;
        s.activeName = systemName;
        s.statusLine = L"当前引擎：" + systemName + note;
    };
    switch (pref) {
        case OcrVariantPref::System:
            if (systemAvailable) {
                useSystem(L"（设置中指定）");
            } else if (pack.present) {
                usePack(4, L"；系统 OCR 不可用，已回落组件包");
            } else {
                s.statusLine = L"当前引擎：无可用引擎（系统 OCR 不可用，未检测到组件包）";
            }
            break;
        case OcrVariantPref::V5:
            if (pack.present && pack.v5Present) {
                usePack(5, L"");
            } else if (pack.present) {
                usePack(4, L"；未检测到 v5 模型，已回落 v4");
            } else if (systemAvailable) {
                useSystem(L"；未检测到组件包，已回落系统 OCR");
            } else {
                s.statusLine = L"当前引擎：无可用引擎（系统 OCR 不可用，未检测到组件包）";
            }
            break;
        case OcrVariantPref::V4:
            if (pack.present) {
                usePack(4, L"");
            } else if (systemAvailable) {
                useSystem(L"；未检测到组件包，已回落系统 OCR");
            } else {
                s.statusLine = L"当前引擎：无可用引擎（系统 OCR 不可用，未检测到组件包）";
            }
            break;
        case OcrVariantPref::Auto:
        default:
            if (pack.present) {
                usePack(4, L"");
            } else if (systemAvailable) {
                useSystem(L"");
            } else {
                s.statusLine = L"当前引擎：无可用引擎（系统 OCR 不可用，未检测到组件包）";
            }
            break;
    }
    return s;
}
