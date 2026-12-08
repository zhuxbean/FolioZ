#include "ocrpdf.h"

#include <windows.h>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include "ziputil.h" // WriteWholeFile

namespace {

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

// PDF 文本串：UTF-16BE 十六进制（带 BOM），与 pdfexport 同口径。
std::string PdfTextHex(const std::wstring& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out = "<FEFF";
    for (wchar_t wc : s) {
        uint32_t cp = static_cast<uint32_t>(wc);
        for (int shift = 12; shift >= 0; shift -= 4) out += kHex[(cp >> shift) & 0xF];
    }
    out += ">";
    return out;
}

std::string HexN(uint32_t v, int digits) {
    static const char* kHex = "0123456789ABCDEF";
    std::string s;
    for (int shift = (digits - 1) * 4; shift >= 0; shift -= 4)
        s += kHex[(v >> shift) & 0xF];
    return s;
}

// UTF-16 串解码为码点序列（代理对合并）。
std::vector<uint32_t> DecodeCodePoints(const std::wstring& s) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t u = static_cast<uint32_t>(s[i]);
        if (u >= 0xD800 && u <= 0xDBFF && i + 1 < s.size()) {
            uint32_t lo = static_cast<uint32_t>(s[i + 1]);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                out.push_back(0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00));
                ++i;
                continue;
            }
        }
        out.push_back(u);
    }
    return out;
}

// 码点 -> UTF-16BE 十六进制（ToUnicode bfchar 的值）。
std::string CodePointUtf16BeHex(uint32_t cp) {
    if (cp < 0x10000) return HexN(cp, 4);
    uint32_t v = cp - 0x10000;
    return HexN(0xD800 + (v >> 10), 4) + HexN(0xDC00 + (v & 0x3FF), 4);
}

} // namespace

bool WriteSearchablePdf(const std::wstring& outPath, const std::wstring& title,
                        const std::wstring& author,
                        const std::vector<SearchPdfPage>& pages, std::wstring& err) {
    if (pages.empty()) {
        err = L"没有可导出的页面";
        return false;
    }
    for (size_t i = 0; i < pages.size(); ++i) {
        if (pages[i].jpeg.empty() || pages[i].info.width <= 0 || pages[i].info.height <= 0) {
            err = L"第 " + std::to_wstring(i + 1) + L" 页图像无效";
            return false;
        }
    }

    // ---- 码点 -> CID 分配（全书统一，CID 从 1 起） ----
    std::map<uint32_t, int> cidOf;
    std::vector<uint32_t> cpByCid; // 下标 = CID-1
    auto cidFor = [&](uint32_t cp) {
        auto it = cidOf.find(cp);
        if (it != cidOf.end()) return it->second;
        int cid = static_cast<int>(cpByCid.size()) + 1;
        cidOf[cp] = cid;
        cpByCid.push_back(cp);
        return cid;
    };
    struct LineOut {
        std::vector<int> cids;
        double x = 0, y = 0, fontSize = 0, tz = 100;
    };
    struct PageCalc {
        double wPt = 0, hPt = 0;
        std::vector<LineOut> lines;
    };
    std::vector<PageCalc> calc(pages.size());
    for (size_t i = 0; i < pages.size(); ++i) {
        const SearchPdfPage& sp = pages[i];
        double dpiX = sp.info.dpiX > 0 ? sp.info.dpiX : 300.0;
        double dpiY = sp.info.dpiY > 0 ? sp.info.dpiY : 300.0;
        PageCalc& pc = calc[i];
        pc.wPt = sp.info.width * 72.0 / dpiX;
        pc.hPt = sp.info.height * 72.0 / dpiY;
        if (!sp.res || sp.res->imgW <= 0 || sp.res->imgH <= 0) continue;
        double sx = pc.wPt / sp.res->imgW;
        double sy = pc.hPt / sp.res->imgH;
        for (const OcrLine& ln : sp.res->lines) {
            if (ln.text.empty() || ln.box.Empty()) continue;
            LineOut lo;
            for (uint32_t cp : DecodeCodePoints(ln.text)) lo.cids.push_back(cidFor(cp));
            if (lo.cids.empty()) continue;
            lo.x = ln.box.x0 * sx;
            lo.y = pc.hPt - ln.box.y1 * sy; // 基线取行框底边（PDF 原点在左下）
            lo.fontSize = std::max(1.0, ln.box.H() * sy);
            double natural = static_cast<double>(lo.cids.size()) * lo.fontSize;
            double boxW = ln.box.W() * sx;
            lo.tz = natural > 0 ? std::clamp(100.0 * boxW / natural, 1.0, 1000.0) : 100.0;
            pc.lines.push_back(std::move(lo));
        }
    }

    // ---- 对象编号 ----
    const int kCatalog = 1, kPages = 2, kInfo = 3;
    const int kFont = 4, kCidFont = 5, kFontDesc = 6, kToUni = 7;
    auto pageObj = [&](size_t i) { return 8 + static_cast<int>(i) * 3; };
    auto contentObj = [&](size_t i) { return 9 + static_cast<int>(i) * 3; };
    auto imageObj = [&](size_t i) { return 10 + static_cast<int>(i) * 3; };
    const int objCount = 7 + static_cast<int>(pages.size()) * 3;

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
    add("<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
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
    add("<< /Title " + PdfTextHex(title) + " /Author " + PdfTextHex(author) +
        " /Creator (FolioZ OCR) /Producer (FolioZ) >>\nendobj\n");
    beginObj(kFont);
    add("<< /Type /Font /Subtype /Type0 /BaseFont /FolioZText /Encoding /Identity-H "
        "/DescendantFonts [" +
        std::to_string(kCidFont) + " 0 R] /ToUnicode " + std::to_string(kToUni) +
        " 0 R >>\nendobj\n");
    beginObj(kCidFont);
    add("<< /Type /Font /Subtype /CIDFontType2 /BaseFont /FolioZText "
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> "
        "/FontDescriptor " +
        std::to_string(kFontDesc) + " 0 R /DW 1000 >>\nendobj\n");
    beginObj(kFontDesc);
    add("<< /Type /FontDescriptor /FontName /FolioZText /Flags 4 "
        "/FontBBox [0 -200 1000 900] /ItalicAngle 0 /Ascent 900 /Descent -200 "
        "/CapHeight 700 /StemV 80 >>\nendobj\n");
    beginObj(kToUni);
    {
        std::string cmap =
            "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
            "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
            "/CMapName /Adobe-Identity-UCS def\n/CMapType 2 def\n"
            "1 begincodespace\n<0000> <FFFF>\nendcodespace\n";
        for (size_t base = 0; base < cpByCid.size(); base += 100) {
            size_t cnt = std::min<size_t>(100, cpByCid.size() - base);
            cmap += std::to_string(cnt) + " beginbfchar\n";
            for (size_t k = 0; k < cnt; ++k) {
                int cid = static_cast<int>(base + k) + 1;
                cmap += "<" + HexN(static_cast<uint32_t>(cid), 4) + "> <" +
                        CodePointUtf16BeHex(cpByCid[base + k]) + ">\n";
            }
            cmap += "endbfchar\n";
        }
        cmap += "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";
        add("<< /Length " + std::to_string(cmap.size()) + " >>\nstream\n");
        add(cmap);
        add("endstream\nendobj\n");
    }

    for (size_t i = 0; i < pages.size(); ++i) {
        const SearchPdfPage& sp = pages[i];
        const PageCalc& pc = calc[i];
        std::string box = "[0 0 " + FmtNum(pc.wPt) + " " + FmtNum(pc.hPt) + "]";
        beginObj(pageObj(i));
        add("<< /Type /Page /Parent 2 0 R /MediaBox " + box +
            " /Resources << /XObject << /Im0 " + std::to_string(imageObj(i)) +
            " 0 R >> /Font << /F1 " + std::to_string(kFont) +
            " 0 R >> >> /Contents " + std::to_string(contentObj(i)) + " 0 R >>\nendobj\n");
        std::string content = "q\n" + FmtNum(pc.wPt) + " 0 0 " + FmtNum(pc.hPt) +
                              " 0 0 cm\n/Im0 Do\nQ\n";
        for (const LineOut& lo : pc.lines) {
            content += "BT /F1 " + FmtNum(lo.fontSize) + " Tf 3 Tr " + FmtNum(lo.tz) +
                       " Tz 1 0 0 1 " + FmtNum(lo.x) + " " + FmtNum(lo.y) + " Tm <";
            for (int cid : lo.cids) content += HexN(static_cast<uint32_t>(cid), 4);
            content += "> Tj ET\n";
        }
        beginObj(contentObj(i));
        add("<< /Length " + std::to_string(content.size()) + " >>\nstream\n");
        add(content);
        add("endstream\nendobj\n");
        beginObj(imageObj(i));
        {
            std::string dict = "<< /Type /XObject /Subtype /Image /Width " +
                               std::to_string(sp.info.width) + " /Height " +
                               std::to_string(sp.info.height) + " /ColorSpace ";
            if (sp.info.components == 1) dict += "/DeviceGray";
            else if (sp.info.components == 4) dict += "/DeviceCMYK";
            else dict += "/DeviceRGB";
            dict += " /BitsPerComponent 8 /Filter /DCTDecode";
            if (sp.info.components == 4) dict += " /Decode [1 0 1 0 1 0 1 0]";
            dict += " /Length " + std::to_string(sp.jpeg.size()) + " >>\nstream\n";
            add(dict);
        }
        addBytes(sp.jpeg.data(), sp.jpeg.size());
        add("\nendstream\nendobj\n");
    }

    size_t xrefPos = pdf.size();
    {
        std::string s = "xref\n0 " + std::to_string(objCount + 1) + "\n";
        s += "0000000000 65535 f \n";
        char line[32];
        for (int i = 1; i <= objCount; ++i) {
            std::snprintf(line, sizeof(line), "%010zu 00000 n \n",
                          offsets[static_cast<size_t>(i)]);
            s += line;
        }
        s += "trailer\n<< /Size " + std::to_string(objCount + 1) +
             " /Root 1 0 R /Info 3 0 R >>\n";
        s += "startxref\n" + std::to_string(xrefPos) + "\n%%EOF\n";
        add(s);
    }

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
