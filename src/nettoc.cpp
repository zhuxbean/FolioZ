// NetToc 实现：MD5 / kid / a / URL 构造、treeview XML 解析、WinHTTP 获取。
// 协议定案见 nettoc.h 文件头（2026-12-05 活体实证）。
#include "nettoc.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cstring>

// ================= MD5 (RFC 1321) =================
namespace {

const uint32_t kMd5K[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613,
    0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193,
    0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d,
    0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
    0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122,
    0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
    0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244,
    0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb,
    0xeb86d391};
const uint8_t kMd5S[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                           5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                           4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                           6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

uint32_t RotL(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

void Md5Block(uint32_t st[4], const uint8_t* p) {
    uint32_t m[16];
    for (int i = 0; i < 16; ++i)
        m[i] = static_cast<uint32_t>(p[i * 4]) | (static_cast<uint32_t>(p[i * 4 + 1]) << 8) |
               (static_cast<uint32_t>(p[i * 4 + 2]) << 16) |
               (static_cast<uint32_t>(p[i * 4 + 3]) << 24);
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    for (int i = 0; i < 64; ++i) {
        uint32_t f;
        int g;
        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5 * i + 1) & 15;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3 * i + 5) & 15;
        } else {
            f = c ^ (b | ~d);
            g = (7 * i) & 15;
        }
        uint32_t tmp = d;
        d = c;
        c = b;
        b = b + RotL(a + f + kMd5K[i] + m[g], kMd5S[i]);
        a = tmp;
    }
    st[0] += a;
    st[1] += b;
    st[2] += c;
    st[3] += d;
}

} // namespace

std::string Md5Hex(const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t st[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    size_t i = 0;
    for (; i + 64 <= len; i += 64) Md5Block(st, p + i);
    uint8_t tail[128];
    size_t rem = len - i;
    memcpy(tail, p + i, rem);
    tail[rem++] = 0x80;
    size_t total = rem <= 56 ? 64 : 128;
    memset(tail + rem, 0, total - rem);
    uint64_t bits = static_cast<uint64_t>(len) * 8;
    for (int j = 0; j < 8; ++j) tail[total - 8 + j] = static_cast<uint8_t>(bits >> (8 * j));
    Md5Block(st, tail);
    if (total == 128) Md5Block(st, tail + 64);
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (int w = 0; w < 4; ++w)
        for (int j = 0; j < 4; ++j) {
            uint8_t byte = static_cast<uint8_t>(st[w] >> (8 * j));
            out += kHex[byte >> 4];
            out += kHex[byte & 15];
        }
    return out;
}

// ================= kid / a / URL =================

bool NetTocValidSs(const std::string& ss) {
    if (ss.empty() || ss.size() > 16) return false;
    for (char ch : ss)
        if (ch < '0' || ch > '9') return false;
    return true;
}

std::string NetTocKid(const std::string& ss, uint8_t k, const uint8_t filler[7]) {
    // 明文项：SS 逐字，第 3/7 位（0 起下标）各插一个 '\'。
    std::string items = ss;
    if (items.size() > 3) items.insert(3, 1, '\\');
    if (items.size() > 7) items.insert(7, 1, '\\');
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(36);
    auto putByte = [&](uint8_t v) {
        out += kHex[v >> 4];
        out += kHex[v & 15];
    };
    for (char ch : items) putByte(static_cast<uint8_t>(static_cast<uint8_t>(ch) + k));
    for (int i = 0; i < 7; ++i) putByte(filler[i]);
    putByte(k);
    return out;
}

std::string NetTocKidRandom(const std::string& ss) {
    // splitmix64：种子取时刻/进程/计数混合，仅用于 K 与填充（无安全需求）。
    static volatile LONG counter = 0;
    uint64_t z = static_cast<uint64_t>(GetTickCount64()) * 0x9E3779B97F4A7C15ull ^
                 (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
                 static_cast<uint64_t>(InterlockedIncrement(&counter)) * 0xBF58476D1CE4E5B9ull;
    auto next = [&]() {
        z += 0x9E3779B97F4A7C15ull;
        uint64_t x = z;
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
        return x ^ (x >> 31);
    };
    // K 取值域 [0x10, 0x60]：保证任一项字符码（最大 '\'=0x5C）+K 不溢出
    // 字节——抓包样本 K 为 0x18/0x37、原版固定 0x36 均在此域内；溢出后
    // 服务端按何种算术解码未经实证，不拿真机请求冒险。
    uint8_t k = static_cast<uint8_t>(0x10 + (next() % 0x51));
    uint8_t filler[7];
    uint64_t r = next();
    for (int i = 0; i < 7; ++i) filler[i] = static_cast<uint8_t>(r >> (8 * i));
    return NetTocKid(ss, k, filler);
}

std::string NetTocA(const std::string& ss) {
    std::string hex = Md5Hex(ss + "f0^u94*#cD1k");
    for (auto& ch : hex) ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));
    return hex;
}

std::string NetTocUrl(const std::string& ss, const std::string& kid) {
    return "http://path.ssreader.com/cat/cat2xml.dll?kid=" + kid + "&a=" + NetTocA(ss);
}

// ================= treeview XML 解析 =================
namespace {

std::wstring UnescapeXml(const std::wstring& s) {
    if (s.find(L'&') == std::wstring::npos) return s;
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] != L'&') {
            out += s[i++];
            continue;
        }
        size_t semi = s.find(L';', i + 1);
        if (semi == std::wstring::npos || semi - i > 10) {
            out += s[i++];
            continue;
        }
        std::wstring ent = s.substr(i + 1, semi - i - 1);
        if (ent == L"amp") out += L'&';
        else if (ent == L"lt") out += L'<';
        else if (ent == L"gt") out += L'>';
        else if (ent == L"quot") out += L'"';
        else if (ent == L"apos") out += L'\'';
        else if (ent.size() > 1 && ent[0] == L'#') {
            wchar_t* endp = nullptr;
            long v = (ent[1] == L'x' || ent[1] == L'X')
                         ? wcstol(ent.c_str() + 2, &endp, 16)
                         : wcstol(ent.c_str() + 1, &endp, 10);
            if (endp && *endp == L'\0' && v > 0 && v <= 0x10FFFF && !(v >= 0xD800 && v <= 0xDFFF))
                out += static_cast<wchar_t>(v);
            else
                out += s.substr(i, semi - i + 1);
        } else {
            out += s.substr(i, semi - i + 1);
        }
        i = semi + 1;
    }
    return out;
}

struct XmlCur {
    const wchar_t* p;
    const wchar_t* e;
    bool Eof() const { return p >= e; }
    wchar_t Peek() const { return p < e ? *p : L'\0'; }
    bool StartsWith(const wchar_t* s) const {
        size_t n = wcslen(s);
        return static_cast<size_t>(e - p) >= n && wmemcmp(p, s, n) == 0;
    }
    void Adv(size_t n) {
        p += n;
        if (p > e) p = e;
    }
    bool SkipPast(const wchar_t* mark) {
        size_t n = wcslen(mark);
        for (const wchar_t* q = p; q + static_cast<ptrdiff_t>(n) <= e; ++q) {
            if (wmemcmp(q, mark, n) == 0) {
                p = q + n;
                return true;
            }
        }
        return false;
    }
};

// 跳过字符数据与 <?...?> / <!--...--> / <!...>，停在下一个开标签或
// 闭标签的 '<' 处；到 EOF 返回 false。
bool SkipToMarkup(XmlCur& c) {
    while (!c.Eof()) {
        if (c.Peek() != L'<') {
            c.Adv(1);
            continue;
        }
        if (c.StartsWith(L"<?")) {
            if (!c.SkipPast(L"?>")) return false;
            continue;
        }
        if (c.StartsWith(L"<!--")) {
            if (!c.SkipPast(L"-->")) return false;
            continue;
        }
        if (c.StartsWith(L"<!")) {
            if (!c.SkipPast(L">")) return false;
            continue;
        }
        return true;
    }
    return false;
}

std::wstring ReadXmlName(XmlCur& c) {
    std::wstring name;
    while (!c.Eof()) {
        wchar_t ch = c.Peek();
        if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
            (ch >= L'0' && ch <= L'9') || ch == L'_' || ch == L'-' || ch == L'.' || ch == L':')
            name += ch;
        else
            break;
        c.Adv(1);
    }
    return name;
}

void SkipWs(XmlCur& c) {
    while (!c.Eof() && (c.Peek() == L' ' || c.Peek() == L'\t' || c.Peek() == L'\r' ||
                        c.Peek() == L'\n'))
        c.Adv(1);
}

using AttrList = std::vector<std::pair<std::wstring, std::wstring>>;

bool ReadOpenTag(XmlCur& c, std::wstring& name, AttrList& attrs, bool& selfClosing) {
    c.Adv(1); // '<'
    name = ReadXmlName(c);
    if (name.empty()) return false;
    for (;;) {
        SkipWs(c);
        if (c.Eof()) return false;
        if (c.StartsWith(L"/>")) {
            c.Adv(2);
            selfClosing = true;
            return true;
        }
        if (c.Peek() == L'>') {
            c.Adv(1);
            selfClosing = false;
            return true;
        }
        std::wstring an = ReadXmlName(c);
        if (an.empty()) return false;
        SkipWs(c);
        if (c.Peek() != L'=') return false;
        c.Adv(1);
        SkipWs(c);
        wchar_t q = c.Peek();
        if (q != L'"' && q != L'\'') return false;
        c.Adv(1);
        std::wstring raw;
        while (!c.Eof() && c.Peek() != q) {
            raw += c.Peek();
            c.Adv(1);
        }
        if (c.Eof()) return false;
        c.Adv(1);
        attrs.emplace_back(std::move(an), UnescapeXml(raw));
    }
}

const std::wstring* FindAttr(const AttrList& attrs, const wchar_t* key) {
    for (const auto& kv : attrs)
        if (_wcsicmp(kv.first.c_str(), key) == 0) return &kv.second;
    return nullptr;
}

const int kMaxTocDepth = 40;      // 远超真实数据（≤3），防病态嵌套爆栈
const size_t kMaxTocEntries = 3000; // 与 BookContents 解析上限同口径

void WalkContent(XmlCur& c, int depth, std::vector<TocEntry>& out, bool& ok, bool& sawTreeview) {
    while (ok) {
        if (!SkipToMarkup(c)) return; // EOF：内容结束
        if (c.StartsWith(L"</")) {     // 本层元素的闭标签：消费并返回
            c.Adv(2);
            ReadXmlName(c);
            if (!c.SkipPast(L">")) ok = false;
            return;
        }
        std::wstring name;
        AttrList attrs;
        bool selfClosing = false;
        if (!ReadOpenTag(c, name, attrs, selfClosing)) {
            ok = false;
            return;
        }
        if (_wcsicmp(name.c_str(), L"treeview") == 0) sawTreeview = true;
        if (_wcsicmp(name.c_str(), L"tree") == 0 || _wcsicmp(name.c_str(), L"node") == 0) {
            if (depth > kMaxTocDepth || out.size() >= kMaxTocEntries) {
                ok = false;
                return;
            }
            TocEntry e;
            if (const std::wstring* cap = FindAttr(attrs, L"Caption")) e.title = *cap;
            if (const std::wstring* pg = FindAttr(attrs, L"PageNumber"))
                e.page = std::max(0, _wtoi(pg->c_str()));
            int pageType = 6;
            if (const std::wstring* pt = FindAttr(attrs, L"PageType")) {
                int v = _wtoi(pt->c_str());
                if (v > 0) pageType = v;
            }
            e.depth = depth;
            e.field5 = pageType - 1; // DatCodec 存储口径：存值 = 原始值 - 1
            out.push_back(std::move(e));
            if (!selfClosing) WalkContent(c, depth + 1, out, ok, sawTreeview);
        } else {
            // 未知元素（含根 <treeview>）：透明穿透，子级同深度。
            if (!selfClosing) WalkContent(c, depth, out, ok, sawTreeview);
        }
    }
}

// 响应字节 -> UTF-16：实测样本声明与字节均为 UTF-8；声明若写 GBK 家族
// 则按 CP936 解，其余一律 UTF-8 严格解码（失败即坏响应）。
bool DecodeXmlBytes(const std::vector<uint8_t>& body, std::wstring& out) {
    const uint8_t* d = body.data();
    size_t n = body.size();
    if (n >= 3 && d[0] == 0xEF && d[1] == 0xBB && d[2] == 0xBF) {
        d += 3;
        n -= 3;
    }
    bool gbk = false;
    {
        size_t probe = std::min<size_t>(n, 200);
        std::string head(reinterpret_cast<const char*>(d), probe);
        for (auto& ch : head) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
        if (head.find("encoding") != std::string::npos &&
            (head.find("gbk") != std::string::npos || head.find("gb2312") != std::string::npos ||
             head.find("gb18030") != std::string::npos))
            gbk = true;
    }
    UINT cp = gbk ? 936 : CP_UTF8;
    DWORD flags = gbk ? 0 : MB_ERR_INVALID_CHARS;
    int wlen = MultiByteToWideChar(cp, flags, reinterpret_cast<const char*>(d),
                                   static_cast<int>(n), nullptr, 0);
    if (wlen <= 0) return false;
    out.assign(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(cp, flags, reinterpret_cast<const char*>(d), static_cast<int>(n),
                        out.data(), wlen);
    if (!out.empty() && out.front() == L'\xFEFF') out.erase(out.begin());
    return true;
}

} // namespace

bool NetTocParseXml(const std::vector<uint8_t>& body, std::vector<TocEntry>& entries) {
    entries.clear();
    std::wstring text;
    if (!DecodeXmlBytes(body, text)) return false;
    XmlCur cur{text.data(), text.data() + text.size()};
    bool ok = true;
    bool sawTreeview = false;
    WalkContent(cur, 1, entries, ok, sawTreeview);
    // 文档里连 <treeview> 根都没有（如错误页/垃圾响应）按坏响应论，
    // 与「空 treeview = 该书无目录」严格区分。
    return ok && sawTreeview;
}

NetTocStatus NetTocParseResponse(long httpStatus, const std::vector<uint8_t>& body,
                                   std::vector<TocEntry>& entries) {
    entries.clear();
    if (httpStatus != 200) return NetTocStatus::HttpError;
    if (body.empty()) return NetTocStatus::AuthFail; // 200 + 0 字节 = 校验未过
    if (!NetTocParseXml(body, entries)) return NetTocStatus::BadResponse;
    if (entries.empty()) return NetTocStatus::EmptyToc;
    return NetTocStatus::Ok;
}

void NetTocApplyOffset(std::vector<TocEntry>& entries, int offset) {
    if (offset == 0) return;
    for (TocEntry& e : entries) e.page = std::max(0, e.page + offset);
}

// ================= WinHTTP 获取 =================
namespace {

// 环境变量 FOLIOZ_PROXY（可选，显式覆盖）：[http://][user[:pass]@]host[:port]
// 存在时走该命名代理（并带凭据）；不存在则用系统缺省代理口径。
struct ProxyParts {
    bool set = false;
    std::wstring hostPort;
    std::wstring user, pass;
};

std::wstring UrlDecodePct(const std::wstring& s) {
    std::wstring out;
    auto hexv = [](wchar_t ch) -> int {
        if (ch >= L'0' && ch <= L'9') return ch - L'0';
        if (ch >= L'a' && ch <= L'f') return ch - L'a' + 10;
        if (ch >= L'A' && ch <= L'F') return ch - L'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'%' && i + 2 < s.size() && hexv(s[i + 1]) >= 0 && hexv(s[i + 2]) >= 0) {
            out += static_cast<wchar_t>(hexv(s[i + 1]) * 16 + hexv(s[i + 2]));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

ProxyParts ReadEnvProxy() {
    ProxyParts pp;
    wchar_t buf[1024];
    DWORD n = GetEnvironmentVariableW(L"FOLIOZ_PROXY", buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0 || n >= std::size(buf)) return pp;
    std::wstring v(buf, n);
    size_t scheme = v.find(L"://");
    if (scheme != std::wstring::npos) v = v.substr(scheme + 3);
    size_t slash = v.find(L'/');
    if (slash != std::wstring::npos) v = v.substr(0, slash);
    std::wstring hostport = v;
    size_t at = v.rfind(L'@');
    if (at != std::wstring::npos) {
        std::wstring ui = v.substr(0, at);
        hostport = v.substr(at + 1);
        size_t colon = ui.find(L':');
        pp.user = UrlDecodePct(colon == std::wstring::npos ? ui : ui.substr(0, colon));
        pp.pass = colon == std::wstring::npos ? L"" : UrlDecodePct(ui.substr(colon + 1));
    }
    if (hostport.empty()) return pp;
    pp.hostPort = hostport;
    pp.set = true;
    return pp;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

} // namespace

bool NetTocRunFetch(NetTocFetchJob& job) {
    job.result = NetTocFetchResult{};
    job.entries.clear();
    auto finish = [&](NetTocStatus st) {
        job.result.status = st;
        return st == NetTocStatus::Ok;
    };
    if (!NetTocValidSs(job.ss)) return finish(NetTocStatus::AuthFail);

    job.result.url = NetTocUrl(job.ss, NetTocKidRandom(job.ss));
    std::wstring urlW = Utf8ToWide(job.result.url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = L"";
    wchar_t path[4096] = L"";
    uc.lpszHostName = host;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host));
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    uc.lpszExtraInfo = nullptr;
    // ExtraInfo（?kid=...）需要单独缓冲：拼回 path 一并发送。
    wchar_t extra[4096] = L"";
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = static_cast<DWORD>(std::size(extra));
    if (!WinHttpCrackUrl(urlW.c_str(), 0, 0, &uc)) {
        job.result.sysError = GetLastError();
        return finish(NetTocStatus::NetworkError);
    }
    std::wstring reqPath = std::wstring(path, uc.dwUrlPathLength) +
                           std::wstring(extra, uc.dwExtraInfoLength);

    ProxyParts proxy = ReadEnvProxy();
    HINTERNET hSes = nullptr, hCon = nullptr, hReq = nullptr;
    auto cleanup = [&]() {
        if (hReq) WinHttpCloseHandle(hReq);
        if (hCon) WinHttpCloseHandle(hCon);
        void* s = InterlockedExchangePointer(&job.session, nullptr);
        if (s) WinHttpCloseHandle(static_cast<HINTERNET>(s));
    };

    if (proxy.set) {
        hSes = WinHttpOpen(L"Mozilla/5.0 (Windows NT 10.0; Win64; x64)",
                           WINHTTP_ACCESS_TYPE_NAMED_PROXY, proxy.hostPort.c_str(),
                           WINHTTP_NO_PROXY_BYPASS, 0);
    } else {
        hSes = WinHttpOpen(L"Mozilla/5.0 (Windows NT 10.0; Win64; x64)",
                           WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                           WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!hSes) {
        job.result.sysError = GetLastError();
        return finish(NetTocStatus::NetworkError);
    }
    InterlockedExchangePointer(&job.session, hSes);
    WinHttpSetTimeouts(hSes, 8000, 8000, 10000, 20000);

    if (InterlockedCompareExchange(&job.cancel, 0, 0) != 0) {
        cleanup();
        job.result.sysError = ERROR_CANCELLED;
        return finish(NetTocStatus::NetworkError);
    }

    hCon = WinHttpConnect(hSes, host, uc.nPort, 0);
    if (hCon)
        hReq = WinHttpOpenRequest(hCon, L"GET", reqPath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                  WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!hReq) {
        job.result.sysError = GetLastError();
        cleanup();
        return finish(NetTocStatus::NetworkError);
    }
    if (proxy.set && !proxy.user.empty()) {
        WinHttpSetOption(hReq, WINHTTP_OPTION_PROXY_USERNAME, const_cast<wchar_t*>(proxy.user.c_str()),
                         static_cast<DWORD>((proxy.user.size() + 1) * sizeof(wchar_t)));
        WinHttpSetOption(hReq, WINHTTP_OPTION_PROXY_PASSWORD, const_cast<wchar_t*>(proxy.pass.c_str()),
                         static_cast<DWORD>((proxy.pass.size() + 1) * sizeof(wchar_t)));
    }

    std::vector<uint8_t> body;
    DWORD statusCode = 0;
    bool sent = WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                   WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hReq, nullptr);
    if (sent) {
        DWORD len = sizeof(statusCode);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &len,
                            WINHTTP_NO_HEADER_INDEX);
        bool tooLarge = false;
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hReq, &avail)) {
                job.result.sysError = GetLastError();
                sent = false;
                break;
            }
            if (avail == 0) break;
            if (body.size() + avail > (8u << 20)) {
                tooLarge = true;
                break;
            }
            std::vector<uint8_t> chunk(avail);
            DWORD got = 0;
            if (!WinHttpReadData(hReq, chunk.data(), avail, &got)) {
                job.result.sysError = GetLastError();
                sent = false;
                break;
            }
            if (got == 0) break;
            chunk.resize(got);
            body.insert(body.end(), chunk.begin(), chunk.end());
        }
        if (tooLarge) {
            cleanup();
            return finish(NetTocStatus::BadResponse);
        }
    } else {
        job.result.sysError = GetLastError();
    }
    cleanup();
    if (!sent) return finish(NetTocStatus::NetworkError);
    job.result.httpStatus = static_cast<long>(statusCode);
    job.result.bodyBytes = body.size();
    return finish(NetTocParseResponse(static_cast<long>(statusCode), body, job.entries));
}

void NetTocCancelFetch(NetTocFetchJob& job) {
    InterlockedExchange(&job.cancel, 1);
    void* s = InterlockedExchangePointer(&job.session, nullptr);
    if (s) WinHttpCloseHandle(static_cast<HINTERNET>(s));
}
