#include "pdfexport.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>

#include "viewlogic.h" // PlanFrontTocItems / SegmentFirstPages（前置段大纲）
#include "ziputil.h"

namespace {

// ---------------- 图像信息解析 ----------------

bool ProbeJpeg(const uint8_t* p, size_t n, PdfImageInfo& info) {
    if (n < 4 || p[0] != 0xFF || p[1] != 0xD8) return false;
    info.isJpeg = true;
    info.dpiX = info.dpiY = 300.0;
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
            if (units == 1) {
                if (xd > 0) info.dpiX = xd;
                if (yd > 0) info.dpiY = yd;
            } else if (units == 2) {
                if (xd > 0) info.dpiX = xd * 2.54;
                if (yd > 0) info.dpiY = yd * 2.54;
            }
        }
        if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2) {
            if (segLen >= 8) {
                info.height = (p[i + 5] << 8) | p[i + 6];
                info.width = (p[i + 7] << 8) | p[i + 8];
                info.components = p[i + 9];
                return info.width > 0 && info.height > 0;
            }
            return false;
        }
        i += 2 + segLen;
    }
    return false;
}

uint32_t Be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

bool ProbePng(const uint8_t* p, size_t n, PdfImageInfo& info) {
    static const uint8_t kSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    if (n < 8 || std::memcmp(p, kSig, 8) != 0) return false;
    info.isJpeg = false;
    info.dpiX = info.dpiY = 300.0;
    size_t pos = 8;
    bool haveDims = false;
    while (pos + 8 <= n) {
        uint32_t len = Be32(p + pos);
        if (pos + 12 + len > n) break;
        const uint8_t* type = p + pos + 4;
        const uint8_t* data = p + pos + 8;
        if (std::memcmp(type, "IHDR", 4) == 0 && len >= 8) {
            info.width = static_cast<int>(Be32(data));
            info.height = static_cast<int>(Be32(data + 4));
            haveDims = info.width > 0 && info.height > 0;
        } else if (std::memcmp(type, "pHYs", 4) == 0 && len >= 9) {
            uint32_t px = Be32(data), py = Be32(data + 4);
            uint8_t unit = data[8];
            if (unit == 1) {
                if (px > 0) info.dpiX = px * 0.0254;
                if (py > 0) info.dpiY = py * 0.0254;
            }
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + len;
    }
    return haveDims;
}

// ---------------- PDF 组装 ----------------

std::string FmtNum(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", v);
    std::string s = buf;
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    return s;
}

// PDF 文本串：UTF-16BE 十六进制（带 BOM），中文标题/作者用。
std::string PdfTextHex(const std::wstring& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out = "<FEFF";
    for (wchar_t wc : s) {
        uint32_t cp = static_cast<uint32_t>(wc);
        auto put16 = [&](uint32_t v) {
            for (int shift = 12; shift >= 0; shift -= 4) out += kHex[(v >> shift) & 0xF];
        };
        if (cp >= 0x10000) { // 代理对原样输出（wchar_t 在 Windows 即 UTF-16 码元）
            put16(cp);
        } else {
            put16(cp);
        }
    }
    out += ">";
    return out;
}

struct OutNode {
    int tocIndex = -1;
    std::wstring title;
    int depth = 1;
    int pdfPage = 0; // 导出范围内 0 起页序
    int obj = 0;
    int parent = -1; // OutNode 下标
    std::vector<int> children;
    int count = 0; // 后代总数（PDF /Count）
};

struct PageOut {
    std::vector<uint8_t> jpeg;
    PdfImageInfo info;
    double wPt = 0, hPt = 0;
};

int CountDescendants(std::vector<OutNode>& nodes, int idx) {
    int total = 0;
    for (int c : nodes[idx].children) total += 1 + CountDescendants(nodes, c);
    nodes[idx].count = total;
    return total;
}

} // namespace

bool ProbeImageInfo(const std::vector<uint8_t>& bytes, PdfImageInfo& info) {
    info = PdfImageInfo{};
    if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xD8)
        return ProbeJpeg(bytes.data(), bytes.size(), info);
    return ProbePng(bytes.data(), bytes.size(), info);
}

// 组装并落盘（ExportPdf 与 ExportPdfFromImages 共用）：pages/nodes 均已备好。
bool WritePdfFile(const std::wstring& outPath, const std::wstring& title,
                  const std::wstring& author, const std::vector<PageOut>& pages,
                  std::vector<OutNode>& nodes, std::wstring& err) {
    // ---- 对象编号 ----
    const int kCatalog = 1, kPages = 2, kInfo = 3;
    auto pageObj = [&](size_t i) { return 4 + static_cast<int>(i) * 3; };
    auto contentObj = [&](size_t i) { return 5 + static_cast<int>(i) * 3; };
    auto imageObj = [&](size_t i) { return 6 + static_cast<int>(i) * 3; };
    int outlineRootObj = 0;
    int outlineFirstObj = 0;
    if (!nodes.empty()) {
        outlineRootObj = 4 + static_cast<int>(pages.size()) * 3;
        outlineFirstObj = outlineRootObj + 1;
        for (size_t i = 0; i < nodes.size(); ++i)
            nodes[i].obj = outlineFirstObj + static_cast<int>(i);
    }
    int objCount = (outlineRootObj ? outlineFirstObj + static_cast<int>(nodes.size())
                                    : 4 + static_cast<int>(pages.size()) * 3);

    // ---- 逐对象拼装 ----
    std::vector<uint8_t> pdf;
    auto add = [&](const std::string& s) { pdf.insert(pdf.end(), s.begin(), s.end()); };
    auto addBytes = [&](const uint8_t* p, size_t n) { pdf.insert(pdf.end(), p, p + n); };
    std::vector<size_t> offsets(static_cast<size_t>(objCount) + 1, 0);
    auto beginObj = [&](int num) {
        offsets[static_cast<size_t>(num)] = pdf.size();
        add(std::to_string(num) + " 0 obj\n");
    };

    add("%PDF-1.4\n%\xE2\xE3\xCF\xD3\n");

    beginObj(kCatalog);
    {
        std::string s = "<< /Type /Catalog /Pages 2 0 R";
        if (outlineRootObj)
            s += " /Outlines " + std::to_string(outlineRootObj) + " 0 R /PageMode /UseOutlines";
        s += " >>\nendobj\n";
        add(s);
    }
    beginObj(kPages);
    {
        std::string s = "<< /Type /Pages /Kids [";
        for (size_t i = 0; i < pages.size(); ++i) {
            if (i) s += " ";
            s += std::to_string(pageObj(i)) + " 0 R";
        }
        s += "] /Count " + std::to_string(pages.size()) + " >>\nendobj\n";
        add(s);
    }
    beginObj(kInfo);
    {
        std::string s = "<< /Title " + PdfTextHex(title) + " /Author " +
                        PdfTextHex(author) +
                        " /Creator (uvzreader) /Producer (uvzreader) >>\nendobj\n";
        add(s);
    }
    for (size_t i = 0; i < pages.size(); ++i) {
        const PageOut& po = pages[i];
        std::string box = "[0 0 " + FmtNum(po.wPt) + " " + FmtNum(po.hPt) + "]";
        beginObj(pageObj(i));
        add("<< /Type /Page /Parent 2 0 R /MediaBox " + box + " /Resources << /XObject << /Im0 " +
            std::to_string(imageObj(i)) + " 0 R >> >> /Contents " +
            std::to_string(contentObj(i)) + " 0 R >>\nendobj\n");
        std::string content = "q\n" + FmtNum(po.wPt) + " 0 0 " + FmtNum(po.hPt) +
                              " 0 0 cm\n/Im0 Do\nQ\n";
        beginObj(contentObj(i));
        add("<< /Length " + std::to_string(content.size()) + " >>\nstream\n");
        add(content);
        add("endstream\nendobj\n");
        beginObj(imageObj(i));
        {
            std::string dict = "<< /Type /XObject /Subtype /Image /Width " +
                               std::to_string(po.info.width) + " /Height " +
                               std::to_string(po.info.height) + " /ColorSpace ";
            if (po.info.components == 1) dict += "/DeviceGray";
            else if (po.info.components == 4) dict += "/DeviceCMYK";
            else dict += "/DeviceRGB";
            dict += " /BitsPerComponent 8 /Filter /DCTDecode";
            if (po.info.components == 4)
                dict += " /Decode [1 0 1 0 1 0 1 0]"; // Adobe CMYK JPEG 反相
            dict += " /Length " + std::to_string(po.jpeg.size()) + " >>\nstream\n";
            add(dict);
        }
        addBytes(po.jpeg.data(), po.jpeg.size());
        add("\nendstream\nendobj\n");
    }
    if (outlineRootObj) {
        // 兄弟链（按 parent 分组，-1 为根组）
        std::map<int, std::vector<int>> byParent;
        for (size_t i = 0; i < nodes.size(); ++i) byParent[nodes[i].parent].push_back(static_cast<int>(i));
        beginObj(outlineRootObj);
        {
            int first = byParent[-1].front();
            int last = byParent[-1].back();
            add("<< /Type /Outlines /First " + std::to_string(nodes[first].obj) +
                " 0 R /Last " + std::to_string(nodes[last].obj) + " 0 R /Count " +
                std::to_string(nodes.size()) + " >>\nendobj\n");
        }
        for (size_t i = 0; i < nodes.size(); ++i) {
            const OutNode& nd = nodes[i];
            const auto& sibs = byParent[nd.parent];
            size_t posInSibs = 0;
            for (size_t k = 0; k < sibs.size(); ++k)
                if (sibs[k] == static_cast<int>(i)) posInSibs = k;
            std::string s = "<< /Title " + PdfTextHex(nd.title);
            s += " /Parent " +
                 std::to_string(nd.parent < 0 ? outlineRootObj : nodes[nd.parent].obj) + " 0 R";
            if (posInSibs > 0) s += " /Prev " + std::to_string(nodes[sibs[posInSibs - 1]].obj) + " 0 R";
            if (posInSibs + 1 < sibs.size())
                s += " /Next " + std::to_string(nodes[sibs[posInSibs + 1]].obj) + " 0 R";
            if (!nd.children.empty()) {
                s += " /First " + std::to_string(nodes[nd.children.front()].obj) + " 0 R";
                s += " /Last " + std::to_string(nodes[nd.children.back()].obj) + " 0 R";
                s += " /Count " + std::to_string(nd.count);
            }
            const PageOut& tp = pages[static_cast<size_t>(nd.pdfPage)];
            s += " /Dest [" + std::to_string(pageObj(static_cast<size_t>(nd.pdfPage))) +
                 " 0 R /XYZ 0 " + FmtNum(tp.hPt) + " 0] >>\nendobj\n";
            beginObj(nd.obj);
            add(s);
        }
    }

    // ---- xref ----
    size_t xrefPos = pdf.size();
    {
        std::string s = "xref\n0 " + std::to_string(objCount + 1) + "\n";
        s += "0000000000 65535 f \n";
        char line[32];
        for (int i = 1; i <= objCount; ++i) {
            std::snprintf(line, sizeof(line), "%010zu 00000 n \n", offsets[static_cast<size_t>(i)]);
            s += line;
        }
        s += "trailer\n<< /Size " + std::to_string(objCount + 1) + " /Root 1 0 R /Info 3 0 R >>\n";
        s += "startxref\n" + std::to_string(xrefPos) + "\n%%EOF\n";
        add(s);
    }

    // ---- 落盘：先 .tmp，成功才换上 ----
    std::wstring tmp = outPath + L".tmp";
    if (!WriteWholeFile(tmp, pdf)) {
        err = L"无法写入文件：" + tmp;
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), outPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        err = L"无法生成文件：" + outPath;
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

bool ExportPdf(Book& book, const std::wstring& outPath, const PdfExportOptions& opt,
               std::wstring& err) {
    if (book.pages.empty() || opt.from > opt.to || opt.to >= book.pages.size()) {
        err = L"页码范围无效";
        return false;
    }
    std::vector<PageOut> pages;
    size_t total = opt.to - opt.from + 1;
    pages.reserve(total);
    for (size_t k = 0; k < total; ++k) {
        size_t seq = opt.from + k;
        std::vector<uint8_t> bytes;
        if (!book.ReadPage(seq, bytes)) {
            err = L"读取第 " + std::to_wstring(seq + 1) + L" 页失败";
            return false;
        }
        PageOut po;
        PdfImageInfo info;
        if (ProbeImageInfo(bytes, info) && info.isJpeg) {
            po.jpeg = std::move(bytes);
            po.info = info;
        } else {
            if (!opt.transcode) {
                err = L"第 " + std::to_wstring(seq + 1) + L" 页不是 JPEG 且无转码支持";
                return false;
            }
            PdfImageInfo tinfo;
            if (!opt.transcode(bytes, po.jpeg, tinfo)) {
                err = L"第 " + std::to_wstring(seq + 1) + L" 页转码失败";
                return false;
            }
            PdfImageInfo jinfo;
            if (ProbeImageInfo(po.jpeg, jinfo) && jinfo.isJpeg) {
                po.info = jinfo;
                // 转码器给出的 DPI 优先（源图 DPI 可能不在 JPEG 里）
                if (tinfo.dpiX > 0) po.info.dpiX = tinfo.dpiX;
                if (tinfo.dpiY > 0) po.info.dpiY = tinfo.dpiY;
            } else {
                po.info = tinfo;
                po.info.isJpeg = true;
            }
        }
        if (po.info.width <= 0 || po.info.height <= 0) {
            err = L"第 " + std::to_wstring(seq + 1) + L" 页尺寸未知";
            return false;
        }
        if (po.info.dpiX <= 0) po.info.dpiX = 300.0;
        if (po.info.dpiY <= 0) po.info.dpiY = 300.0;
        po.wPt = po.info.width * 72.0 / po.info.dpiX;
        po.hPt = po.info.height * 72.0 / po.info.dpiY;
        pages.push_back(std::move(po));
        if (opt.progress && !opt.progress(k + 1, total)) {
            err = L"导出已取消";
            return false;
        }
    }

    // ---- 书签：筛出目标落在导出范围内的节点，深度防跳级 ----
    std::vector<OutNode> nodes;
    {
        int prevDepth = 0;
        std::vector<int> stack; // stack[d-1] = 深度 d 最近节点下标
        // 前置段大纲（v1.6.6 目录树前置条目的 PDF 书签版）：有 dat 时按
        // PlanFrontTocItems 合成封面/书名/版权/前言/目录，排在 dat 节点之前，
        // 目标页为该段第一页，落在导出范围外时跳过。去重复用 PlanFrontTocItems，
        // 但 topTitles 只计入有有效目标（会进大纲）的 dat 顶层条目——dat 里
        // page=0 的前置条目目标为 -1、本身不进大纲，若计入会压住合成，导致
        // “dat 已有五条”的包导出的大纲里五条一条都没有。
        if (book.hasContentsDat) {
            std::set<std::wstring> topTitles;
            for (size_t i = 0; i < book.toc.size(); ++i)
                if (book.toc[i].depth <= 1 && i < book.tocTarget.size() &&
                    book.tocTarget[i] >= 0)
                    topTitles.insert(book.toc[i].title);
            auto first = SegmentFirstPages(book.pages);
            for (const auto& fi : PlanFrontTocItems(first, topTitles)) {
                int target = first[static_cast<size_t>(fi.seg)];
                if (target < 0 || static_cast<size_t>(target) < opt.from ||
                    static_cast<size_t>(target) > opt.to)
                    continue;
                OutNode nd;
                nd.title = fi.label;
                nd.depth = 1;
                nd.pdfPage = target - static_cast<int>(opt.from);
                nd.parent = -1;
                nodes.push_back(std::move(nd));
            }
        }
        for (size_t i = 0; i < book.toc.size(); ++i) {
            int target = i < book.tocTarget.size() ? book.tocTarget[i] : -1;
            if (target < 0 || static_cast<size_t>(target) < opt.from ||
                static_cast<size_t>(target) > opt.to)
                continue;
            OutNode nd;
            nd.tocIndex = static_cast<int>(i);
            nd.title = book.toc[i].title;
            nd.pdfPage = target - static_cast<int>(opt.from);
            int d = book.toc[i].depth < 1 ? 1 : book.toc[i].depth;
            if (d > prevDepth + 1) d = prevDepth + 1;
            nd.depth = d;
            int self = static_cast<int>(nodes.size());
            if (d == 1) {
                nd.parent = -1;
            } else {
                nd.parent = stack[static_cast<size_t>(d) - 2];
                nodes[nd.parent].children.push_back(self);
            }
            nodes.push_back(std::move(nd));
            if (static_cast<int>(stack.size()) < d) stack.resize(static_cast<size_t>(d));
            stack[static_cast<size_t>(d) - 1] = self;
            stack.resize(static_cast<size_t>(d));
            prevDepth = d;
        }
        for (size_t i = 0; i < nodes.size(); ++i)
            if (nodes[i].parent < 0) CountDescendants(nodes, static_cast<int>(i));
    }

    return WritePdfFile(outPath, book.title, book.info.Get(L"作者"), pages, nodes, err);
}


bool ExportPdfFromImages(const std::wstring& outPath, const std::wstring& title,
                         const std::wstring& author, const std::vector<PdfPageImage>& inPages,
                         const std::vector<PdfOutlineItem>& outline,
                         const std::function<bool(size_t, size_t)>& progress, std::wstring& err) {
    if (inPages.empty()) {
        err = L"没有可导出的页面";
        return false;
    }
    std::vector<PageOut> pages;
    pages.reserve(inPages.size());
    for (size_t i = 0; i < inPages.size(); ++i) {
        const PdfPageImage& ip = inPages[i];
        PdfImageInfo probed;
        if (!ProbeImageInfo(ip.jpeg, probed) || !probed.isJpeg) {
            err = L"第 " + std::to_wstring(i + 1) + L" 页不是有效的 JPEG 图像";
            return false;
        }
        PageOut po;
        po.jpeg = ip.jpeg;
        po.info = probed;
        if (ip.info.dpiX > 0) po.info.dpiX = ip.info.dpiX;
        if (ip.info.dpiY > 0) po.info.dpiY = ip.info.dpiY;
        if (po.info.dpiX <= 0) po.info.dpiX = 300.0;
        if (po.info.dpiY <= 0) po.info.dpiY = 300.0;
        po.wPt = po.info.width * 72.0 / po.info.dpiX;
        po.hPt = po.info.height * 72.0 / po.info.dpiY;
        pages.push_back(std::move(po));
        if (progress && !progress(i + 1, inPages.size())) {
            err = L"导出已取消";
            return false;
        }
    }
    // 大纲：与 ExportPdf 同一套深度防跳级/父子构建，仅目标页由调用方直接给。
    std::vector<OutNode> nodes;
    {
        int prevDepth = 0;
        std::vector<int> stack;
        for (const PdfOutlineItem& it : outline) {
            if (it.page < 0 || static_cast<size_t>(it.page) >= pages.size()) continue;
            OutNode nd;
            nd.title = it.title;
            nd.pdfPage = it.page;
            int d = it.depth < 1 ? 1 : it.depth;
            if (d > prevDepth + 1) d = prevDepth + 1;
            nd.depth = d;
            int self = static_cast<int>(nodes.size());
            if (d == 1) {
                nd.parent = -1;
            } else {
                nd.parent = stack[static_cast<size_t>(d) - 2];
                nodes[nd.parent].children.push_back(self);
            }
            nodes.push_back(std::move(nd));
            if (static_cast<int>(stack.size()) < d) stack.resize(static_cast<size_t>(d));
            stack[static_cast<size_t>(d) - 1] = self;
            stack.resize(static_cast<size_t>(d));
            prevDepth = d;
        }
        for (size_t i = 0; i < nodes.size(); ++i)
            if (nodes[i].parent < 0) CountDescendants(nodes, static_cast<int>(i));
    }
    return WritePdfFile(outPath, title, author, pages, nodes, err);
}
