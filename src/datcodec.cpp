#include "datcodec.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cwchar>

#include "cpconv.h"
#include "miniz.h"

namespace {

// 规格 1.3：助手常量头（Bookmark::writeBookcontents 写死的 40 字节）。
const uint8_t kConstHeader[40] = {
    0x53, 0x53, 0x43, 0x4E, 0x54, 0x53, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xD9, 0xEA, 0xBA, 0x00, 0x01, 0x01, 0x01, 0x0B,
    0x8A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00,
};

// zlib 解压（标准 RFC1950 流）：目标缓冲倍增重试，上限 256 MB。
bool ZlibDecompress(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out) {
    if (srcLen == 0) return false;
    mz_ulong cap = static_cast<mz_ulong>(srcLen * 4 + 65536);
    const mz_ulong kMax = 256ul * 1024 * 1024;
    while (cap <= kMax) {
        out.assign(cap, 0);
        mz_ulong destLen = cap;
        int rc = mz_uncompress(out.data(), &destLen, src, static_cast<mz_ulong>(srcLen));
        if (rc == MZ_OK) {
            out.resize(destLen);
            return true;
        }
        if (rc != MZ_BUF_ERROR) return false;
        cap *= 2;
    }
    return false;
}

// 按 CR 或 LF 任一切行（规格 2.1）：空行吞掉，上限 3000 行。
std::vector<std::wstring> SplitLines(const std::wstring& text, size_t capLines) {
    std::vector<std::wstring> lines;
    std::wstring cur;
    auto flush = [&]() {
        if (!cur.empty()) {
            lines.push_back(cur);
            cur.clear();
        }
    };
    for (wchar_t ch : text) {
        if (ch == L'\r' || ch == L'\n') {
            flush();
            if (lines.size() >= capLines) return lines;
        } else {
            cur.push_back(ch);
        }
    }
    flush();
    return lines;
}

// 按 '|' 切分，保留空段（含行尾收尾 '|' 产生的空段）。
std::vector<std::wstring> SplitFields(const std::wstring& line) {
    std::vector<std::wstring> out;
    size_t start = 0;
    for (;;) {
        size_t pos = line.find(L'|', start);
        if (pos == std::wstring::npos) {
            out.push_back(line.substr(start));
            break;
        }
        out.push_back(line.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

int WAtoi(const std::wstring& s) {
    if (s.empty()) return 0;
    return static_cast<int>(std::wcstol(s.c_str(), nullptr, 10));
}

std::wstring Trim(const std::wstring& s) {
    size_t b = s.find_first_not_of(L" \t");
    if (b == std::wstring::npos) return L"";
    size_t e = s.find_last_not_of(L" \t");
    return s.substr(b, e - b + 1);
}

} // namespace

ContentsDiag DiagnoseBookContents(const uint8_t* data, size_t len, BookContentsResult& res) {
    res = BookContentsResult{};
    // 规格 1.1/1.2：头 40 字节整段跳过（不读不验）；短于 40 字节直接失败降级。
    if (!data || len <= 40) return ContentsDiag::TooShort;
    std::vector<uint8_t> raw;
    if (!ZlibDecompress(data + 40, len - 40, raw)) return ContentsDiag::ZlibFail;
    std::wstring text = DecodeText(raw);
    auto lines = SplitLines(text, 3000);
    for (const auto& line : lines) {
        auto f = SplitFields(line);
        TocEntry e;
        e.title = f.empty() ? L"" : f[0];
        std::wstring pathCode = f.size() > 1 ? f[1] : L"";
        e.depth = static_cast<int>(pathCode.size()) / 2;
        e.page = f.size() > 2 ? WAtoi(f[2]) : 0;
        if (e.page < 0) continue; // 规格 2.2：负页码行跳过
        int raw5 = f.size() > 4 ? WAtoi(f[4]) : 0;
        e.field5 = raw5 - 1;
        res.entries.push_back(std::move(e));
    }
    res.ok = true;
    return res.entries.empty() ? ContentsDiag::Empty : ContentsDiag::Ok;
}

BookContentsResult ParseBookContents(const uint8_t* data, size_t len) {
    BookContentsResult res;
    DiagnoseBookContents(data, len, res);
    return res;
}

std::vector<uint8_t> WriteBookContents(const std::vector<TocEntry>& entries) {
    std::wstring text;
    for (const auto& e : entries) {
        text += e.title;
        text += L'|';
        int d = e.depth < 0 ? 0 : e.depth;
        text.append(static_cast<size_t>(d) * 2, L'0'); // 路径码只需长度对，数字不限
        text += L'|';
        text += std::to_wstring(e.page);
        text += L"|0|";
        text += std::to_wstring(e.field5 + 1); // 存储值 +1 还原原始字段
        text += L"|\r\n";
    }
    std::string gbk = EncodeGbk(text);
    mz_ulong bound = mz_compressBound(static_cast<mz_ulong>(gbk.size()));
    std::vector<uint8_t> comp(bound);
    mz_ulong compLen = bound;
    if (mz_compress(comp.data(), &compLen,
                    reinterpret_cast<const uint8_t*>(gbk.data()),
                    static_cast<mz_ulong>(gbk.size())) != MZ_OK) {
        return {};
    }
    std::vector<uint8_t> out;
    out.reserve(40 + compLen);
    out.insert(out.end(), kConstHeader, kConstHeader + 40);
    out.insert(out.end(), comp.begin(), comp.begin() + compLen);
    return out;
}

void ApplyTocPageOffset(std::vector<TocEntry>& entries, int offset) {
    for (TocEntry& e : entries) e.page = std::max(0, e.page + offset);
}

// ---------- 目录树编辑 ----------
size_t TocSubtreeEnd(const std::vector<TocEntry>& e, size_t i) {
    if (i >= e.size()) return e.size();
    int d = e[i].depth;
    size_t j = i + 1;
    while (j < e.size() && e[j].depth > d) ++j;
    return j;
}

namespace {
// 找上一个同深度兄弟（其间条目深度都 > 本深度才算同级相邻）。
long TocPrevSibling(const std::vector<TocEntry>& e, size_t i) {
    int d = e[i].depth;
    for (long j = static_cast<long>(i) - 1; j >= 0; --j) {
        if (e[static_cast<size_t>(j)].depth == d) return j;
        if (e[static_cast<size_t>(j)].depth < d) return -1;
    }
    return -1;
}
// 找下一个同深度兄弟（跳过自己的子树）。
long TocNextSibling(const std::vector<TocEntry>& e, size_t i) {
    size_t end = TocSubtreeEnd(e, i);
    if (end < e.size() && e[end].depth == e[i].depth) return static_cast<long>(end);
    return -1;
}
} // namespace

bool TocMoveUp(std::vector<TocEntry>& e, size_t i) {
    if (i >= e.size()) return false;
    long prev = TocPrevSibling(e, i);
    if (prev < 0) return false;
    size_t p = static_cast<size_t>(prev);
    size_t mid = TocSubtreeEnd(e, p);   // == i（相邻兄弟）
    size_t end = TocSubtreeEnd(e, i);
    std::vector<TocEntry> a(e.begin() + static_cast<long>(p), e.begin() + static_cast<long>(mid));
    std::vector<TocEntry> b(e.begin() + static_cast<long>(i), e.begin() + static_cast<long>(end));
    e.erase(e.begin() + static_cast<long>(p), e.begin() + static_cast<long>(end));
    auto at = e.begin() + static_cast<long>(p);
    e.insert(at, b.begin(), b.end());
    e.insert(at + static_cast<long>(b.size()), a.begin(), a.end());
    return true;
}

bool TocMoveDown(std::vector<TocEntry>& e, size_t i) {
    if (i >= e.size()) return false;
    long next = TocNextSibling(e, i);
    if (next < 0) return false;
    return TocMoveUp(e, static_cast<size_t>(next));
}

bool TocPromote(std::vector<TocEntry>& e, size_t i) {
    if (i >= e.size() || e[i].depth <= 1) return false;
    size_t end = TocSubtreeEnd(e, i);
    for (size_t j = i; j < end; ++j) e[j].depth -= 1;
    return true;
}

bool TocDemote(std::vector<TocEntry>& e, size_t i) {
    if (i >= e.size() || i == 0) return false;
    // 降级后深度不得比前一条目深 2 级以上（树形合法性，同 BuildTree 的钳制口径）。
    if (e[i].depth + 1 > e[i - 1].depth + 1) return false;
    size_t end = TocSubtreeEnd(e, i);
    for (size_t j = i; j < end; ++j) e[j].depth += 1;
    return true;
}

void TocDeleteSubtree(std::vector<TocEntry>& e, size_t i) {
    if (i >= e.size()) return;
    size_t end = TocSubtreeEnd(e, i);
    e.erase(e.begin() + static_cast<long>(i), e.begin() + static_cast<long>(end));
}

// ---------- BookInfo 表单编辑 ----------
const std::vector<std::wstring>& KnownInfoKeys() {
    static const std::vector<std::wstring> keys = {
        L"书名", L"作者", L"页数", L"SS号", L"出版日期", L"出版社", L"主题词",
        L"中图法分类号", L"原书定价", L"参考文献格式", L"内容提要", L"分类ID",
        L"分类", L"DX号", L"图书详情", L"试读地址",
    };
    return keys;
}

void InfoSetKey(BookInfoData& info, const std::wstring& key, const std::wstring& value) {
    for (auto& p : info.kv) {
        if (p.first == key) {
            p.second = value;
            return;
        }
    }
    // 新键：插到「已知键顺序中排在其后的第一个已有已知键」之前，未知键不动。
    const auto& known = KnownInfoKeys();
    size_t rank = known.size();
    for (size_t i = 0; i < known.size(); ++i)
        if (known[i] == key) { rank = i; break; }
    size_t insertAt = info.kv.size();
    if (rank < known.size()) {
        for (size_t i = 0; i < info.kv.size(); ++i) {
            size_t r2 = known.size();
            for (size_t k = 0; k < known.size(); ++k)
                if (known[k] == info.kv[i].first) { r2 = k; break; }
            if (r2 != known.size() && r2 > rank) { insertAt = i; break; }
        }
    }
    info.kv.insert(info.kv.begin() + static_cast<long>(insertAt), {key, value});
}

BookInfoData ParseBookInfo(const uint8_t* data, size_t len) {
    BookInfoData info;
    std::wstring text = DecodeText(data, len);
    auto lines = SplitLines(text, 100000);
    bool seenSection = false;
    bool inTarget = true; // 未见节头前先收集；见到 [General Information] 之外的节则停
    for (const auto& line : lines) {
        std::wstring t = Trim(line);
        if (!t.empty() && t.front() == L'[') {
            seenSection = true;
            std::wstring name = t;
            if (!name.empty() && name.back() == L']') name.pop_back();
            name = Trim(name.substr(1));
            inTarget = _wcsicmp(name.c_str(), L"General Information") == 0;
            continue;
        }
        if (seenSection && !inTarget) continue;
        size_t eq = t.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring key = Trim(t.substr(0, eq));
        std::wstring val = Trim(t.substr(eq + 1));
        if (!key.empty()) info.kv.emplace_back(std::move(key), std::move(val));
    }
    return info;
}

std::vector<uint8_t> WriteBookInfo(const BookInfoData& info) {
    std::wstring text = L"[General Information]\r\n";
    for (const auto& p : info.kv) {
        text += p.first;
        text += L'=';
        text += p.second;
        text += L"\r\n";
    }
    std::string gbk = EncodeGbk(text);
    return std::vector<uint8_t>(gbk.begin(), gbk.end());
}
