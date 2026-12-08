#include "ocrbatch.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>

#include "viewlogic.h" // NormalizePathKey
#include "ziputil.h"   // WriteWholeFile

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                nullptr, nullptr);
    std::string s(static_cast<size_t>(std::max(n, 0)), '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n,
                            nullptr, nullptr);
    return s;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0)
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

bool ReadWholeFileUtf8(const std::wstring& path, std::string& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    out.assign(static_cast<size_t>(sz.QuadPart), '\0');
    size_t done = 0;
    bool ok = true;
    while (done < out.size()) {
        DWORD got = 0;
        if (!ReadFile(h, out.data() + done, static_cast<DWORD>(out.size() - done), &got,
                      nullptr) ||
            got == 0) {
            ok = false;
            break;
        }
        done += got;
    }
    CloseHandle(h);
    return ok;
}

bool WriteWholeFileUtf8(const std::wstring& path, const std::string& data) {
    std::vector<uint8_t> bytes(data.begin(), data.end());
    return WriteWholeFile(path, bytes);
}

// ---------- JSON 写 ----------
std::wstring JsonEscape(const std::wstring& s) {
    std::wstring out;
    for (wchar_t c : s) {
        switch (c) {
            case L'"': out += L"\\\""; break;
            case L'\\': out += L"\\\\"; break;
            case L'\n': out += L"\\n"; break;
            case L'\r': out += L"\\r"; break;
            case L'\t': out += L"\\t"; break;
            default:
                if (c < 0x20) {
                    wchar_t buf[8];
                    swprintf_s(buf, L"\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    return out;
}

std::wstring NumStr(double v) {
    wchar_t buf[32];
    if (v == std::floor(v) && std::fabs(v) < 1e15)
        swprintf_s(buf, L"%lld", static_cast<long long>(v));
    else
        swprintf_s(buf, L"%.4f", v);
    return buf;
}

// ---------- JSON 读（只覆盖本 schema 用到的子集，但实现完整递归） ----------
struct JsonParser {
    const wchar_t* p = nullptr;
    const wchar_t* end = nullptr;
    bool fail = false;

    void SkipWs() {
        while (p < end && (*p == L' ' || *p == L'\t' || *p == L'\n' || *p == L'\r')) ++p;
    }
    bool Eat(wchar_t c) {
        SkipWs();
        if (p < end && *p == c) {
            ++p;
            return true;
        }
        fail = true;
        return false;
    }
    bool ParseString(std::wstring& out) {
        SkipWs();
        if (p >= end || *p != L'"') {
            fail = true;
            return false;
        }
        ++p;
        out.clear();
        while (p < end && *p != L'"') {
            wchar_t c = *p++;
            if (c != L'\\') {
                out += c;
                continue;
            }
            if (p >= end) {
                fail = true;
                return false;
            }
            wchar_t e = *p++;
            switch (e) {
                case L'"': out += L'"'; break;
                case L'\\': out += L'\\'; break;
                case L'/': out += L'/'; break;
                case L'b': out += L'\b'; break;
                case L'f': out += L'\f'; break;
                case L'n': out += L'\n'; break;
                case L'r': out += L'\r'; break;
                case L't': out += L'\t'; break;
                case L'u': {
                    auto hex4 = [&]() -> unsigned {
                        unsigned v = 0;
                        for (int i = 0; i < 4 && p < end; ++i, ++p) {
                            v <<= 4;
                            if (*p >= L'0' && *p <= L'9') v |= static_cast<unsigned>(*p - L'0');
                            else if (*p >= L'a' && *p <= L'f') v |= static_cast<unsigned>(*p - L'a' + 10);
                            else if (*p >= L'A' && *p <= L'F') v |= static_cast<unsigned>(*p - L'A' + 10);
                            else fail = true;
                        }
                        return v;
                    };
                    unsigned u = hex4();
                    if (u >= 0xD800 && u <= 0xDBFF && end - p >= 6 && p[0] == L'\\' && p[1] == L'u') {
                        p += 2;
                        unsigned lo = hex4();
                        out += static_cast<wchar_t>(u);
                        out += static_cast<wchar_t>(lo);
                    } else {
                        out += static_cast<wchar_t>(u);
                    }
                    break;
                }
                default: fail = true; return false;
            }
        }
        if (p >= end) {
            fail = true;
            return false;
        }
        ++p; // 收尾引号
        return !fail;
    }
    bool ParseNumber(double& out) {
        SkipWs();
        const wchar_t* s = p;
        if (p < end && (*p == L'-' || *p == L'+')) ++p;
        bool any = false;
        while (p < end && (iswdigit(*p) || *p == L'.' || *p == L'e' || *p == L'E' ||
                           *p == L'-' || *p == L'+')) {
            ++p;
            any = true;
        }
        if (!any) {
            fail = true;
            return false;
        }
        out = wcstod(std::wstring(s, p).c_str(), nullptr);
        return true;
    }
    bool ParseBool(bool& out) {
        SkipWs();
        if (end - p >= 4 && std::wstring(p, p + 4) == L"true") {
            p += 4;
            out = true;
            return true;
        }
        if (end - p >= 5 && std::wstring(p, p + 5) == L"false") {
            p += 5;
            out = false;
            return true;
        }
        fail = true;
        return false;
    }
    // 跳过任意值（嵌套对象/数组/串/数/字面量）。
    bool SkipValue() {
        SkipWs();
        if (p >= end) {
            fail = true;
            return false;
        }
        if (*p == L'"') {
            std::wstring tmp;
            return ParseString(tmp);
        }
        if (*p == L'{') {
            ++p;
            SkipWs();
            if (p < end && *p == L'}') {
                ++p;
                return true;
            }
            while (true) {
                std::wstring key;
                if (!ParseString(key)) return false;
                if (!Eat(L':')) return false;
                if (!SkipValue()) return false;
                SkipWs();
                if (p < end && *p == L',') {
                    ++p;
                    continue;
                }
                if (p < end && *p == L'}') {
                    ++p;
                    return true;
                }
                fail = true;
                return false;
            }
        }
        if (*p == L'[') {
            ++p;
            SkipWs();
            if (p < end && *p == L']') {
                ++p;
                return true;
            }
            while (true) {
                if (!SkipValue()) return false;
                SkipWs();
                if (p < end && *p == L',') {
                    ++p;
                    continue;
                }
                if (p < end && *p == L']') {
                    ++p;
                    return true;
                }
                fail = true;
                return false;
            }
        }
        if (*p == L't' || *p == L'f') {
            bool b;
            return ParseBool(b);
        }
        if (*p == L'n') {
            if (end - p >= 4 && std::wstring(p, p + 4) == L"null") {
                p += 4;
                return true;
            }
            fail = true;
            return false;
        }
        double d;
        return ParseNumber(d);
    }
};

} // namespace

void EnsureDir(const std::wstring& path) {
    // 逐级建目录（已存在则该级失败，无碍）。定义在匿名命名空间之外：
    // main.cpp 的整本 OCR 开始校验也要用（ocrbatch.h 有声明）。
    std::wstring cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur += path[i];
        if (path[i] == L'\\' || path[i] == L'/') CreateDirectoryW(cur.c_str(), nullptr);
    }
    CreateDirectoryW(path.c_str(), nullptr);
}

std::string SerializeBatchPageJson(const OcrBatchPage& p) {
    const OcrPageResult& r = p.res;
    std::wstring j = L"{";
    j += L"\"page\":" + std::to_wstring(r.dispPage);
    j += L",\"src\":" + std::to_wstring(r.srcPage);
    j += L",\"imgW\":" + std::to_wstring(r.imgW);
    j += L",\"imgH\":" + std::to_wstring(r.imgH);
    j += L",\"pageImgW\":" + std::to_wstring(p.pageImgW);
    j += L",\"pageImgH\":" + std::to_wstring(p.pageImgH);
    j += L",\"dpiX\":" + NumStr(p.dpiX);
    j += L",\"dpiY\":" + NumStr(p.dpiY);
    j += L",\"engine\":\"" + JsonEscape(r.engineName) + L"\"";
    j += L",\"variant\":" + std::to_wstring(p.variant);
    j += r.vertical ? L",\"vertical\":true" : L",\"vertical\":false";
    j += L",\"lines\":[";
    bool first = true;
    for (const OcrLine& ln : r.lines) {
        if (!first) j += L",";
        first = false;
        j += L"{\"box\":[" + std::to_wstring(ln.box.x0) + L"," + std::to_wstring(ln.box.y0) +
             L"," + std::to_wstring(ln.box.x1) + L"," + std::to_wstring(ln.box.y1) +
             L"],\"text\":\"" + JsonEscape(ln.text) + L"\",\"conf\":" + NumStr(ln.conf) +
             L",\"b\":" + std::to_wstring(ln.blockId) +
             (ln.vertical ? L",\"v\":true}" : L",\"v\":false}");
    }
    j += L"]}";
    return WideToUtf8(j);
}

bool ParseBatchPageJson(const std::string& utf8, OcrBatchPage& out) {
    std::wstring w = Utf8ToWide(utf8);
    JsonParser ps;
    ps.p = w.data();
    ps.end = w.data() + w.size();
    out = OcrBatchPage{};
    if (!ps.Eat(L'{')) return false;
    ps.SkipWs();
    if (ps.p < ps.end && *ps.p == L'}') {
        ++ps.p;
        return true;
    }
    while (true) {
        std::wstring key;
        if (!ps.ParseString(key)) return false;
        if (!ps.Eat(L':')) return false;
        if (key == L"lines") {
            if (!ps.Eat(L'[')) return false;
            ps.SkipWs();
            if (ps.p < ps.end && *ps.p == L']') {
                ++ps.p;
            } else {
                while (true) {
                    OcrLine ln;
                    ln.conf = -1.0f;
                    if (!ps.Eat(L'{')) return false;
                    ps.SkipWs();
                    if (ps.p < ps.end && *ps.p == L'}') {
                        ++ps.p;
                    } else {
                        while (true) {
                            std::wstring k2;
                            if (!ps.ParseString(k2)) return false;
                            if (!ps.Eat(L':')) return false;
                            if (k2 == L"box") {
                                double v[4] = {0, 0, 0, 0};
                                if (!ps.Eat(L'[')) return false;
                                for (int i = 0; i < 4; ++i) {
                                    if (!ps.ParseNumber(v[i])) return false;
                                    if (i < 3 && !ps.Eat(L',')) return false;
                                }
                                if (!ps.Eat(L']')) return false;
                                ln.box = OcrBox{static_cast<int>(v[0]), static_cast<int>(v[1]),
                                                static_cast<int>(v[2]), static_cast<int>(v[3])};
                            } else if (k2 == L"text") {
                                if (!ps.ParseString(ln.text)) return false;
                            } else if (k2 == L"conf") {
                                double d;
                                if (!ps.ParseNumber(d)) return false;
                                ln.conf = static_cast<float>(d);
                            } else if (k2 == L"v") {
                                bool b;
                                if (!ps.ParseBool(b)) return false;
                                ln.vertical = b;
                            } else if (k2 == L"b") {
                                double d;
                                if (!ps.ParseNumber(d)) return false;
                                ln.blockId = static_cast<int>(d);
                            } else {
                                if (!ps.SkipValue()) return false;
                            }
                            ps.SkipWs();
                            if (ps.p < ps.end && *ps.p == L',') {
                                ++ps.p;
                                continue;
                            }
                            if (ps.p < ps.end && *ps.p == L'}') {
                                ++ps.p;
                                break;
                            }
                            return false;
                        }
                    }
                    out.res.lines.push_back(std::move(ln));
                    ps.SkipWs();
                    if (ps.p < ps.end && *ps.p == L',') {
                        ++ps.p;
                        continue;
                    }
                    if (ps.p < ps.end && *ps.p == L']') {
                        ++ps.p;
                        break;
                    }
                    return false;
                }
            }
        } else if (key == L"engine") {
            if (!ps.ParseString(out.res.engineName)) return false;
        } else if (key == L"vertical") {
            if (!ps.ParseBool(out.res.vertical)) return false;
        } else {
            double d;
            if (!ps.ParseNumber(d)) return false;
            if (key == L"page") out.res.dispPage = static_cast<int>(d);
            else if (key == L"src") out.res.srcPage = static_cast<int>(d);
            else if (key == L"imgW") out.res.imgW = static_cast<int>(d);
            else if (key == L"imgH") out.res.imgH = static_cast<int>(d);
            else if (key == L"pageImgW") out.pageImgW = static_cast<int>(d);
            else if (key == L"pageImgH") out.pageImgH = static_cast<int>(d);
            else if (key == L"dpiX") out.dpiX = d;
            else if (key == L"dpiY") out.dpiY = d;
            else if (key == L"variant") out.variant = static_cast<int>(d);
        }
        ps.SkipWs();
        if (ps.p < ps.end && *ps.p == L',') {
            ++ps.p;
            continue;
        }
        if (ps.p < ps.end && *ps.p == L'}') {
            ++ps.p;
            break;
        }
        return false;
    }
    // blocks 按行上记录的 blockId 分组重建（序列化时逐行带 b 字段，
    // 段落信息无损往返）；无 b 信息时 blocks 留空（BuildPlainText 退化
    // 为逐行相接）。
    out.res.blocks.clear();
    for (size_t i = 0; i < out.res.lines.size(); ++i) {
        OcrLine& ln = out.res.lines[i];
        ln.order = static_cast<int>(i);
        if (ln.blockId < 0) continue;
        if (out.res.blocks.empty() ||
            out.res.blocks.back().paraId != ln.blockId) {
            OcrBlock b;
            b.paraId = ln.blockId;
            b.box = ln.box;
            out.res.blocks.push_back(std::move(b));
        }
        OcrBlock& blk = out.res.blocks.back();
        blk.lineIdx.push_back(static_cast<int>(i));
        blk.box.x0 = std::min(blk.box.x0, ln.box.x0);
        blk.box.y0 = std::min(blk.box.y0, ln.box.y0);
        blk.box.x1 = std::max(blk.box.x1, ln.box.x1);
        blk.box.y1 = std::max(blk.box.y1, ln.box.y1);
    }
    for (size_t i = 0; i < out.res.blocks.size(); ++i) {
        // paraId 归一为 block 下标（MergeParagraphs 的口径）。
        int old = out.res.blocks[i].paraId;
        out.res.blocks[i].paraId = static_cast<int>(i);
        for (int li : out.res.blocks[i].lineIdx)
            out.res.lines[static_cast<size_t>(li)].blockId = static_cast<int>(i);
        (void)old;
    }
    return true;
}

std::string BuildJsonl(const std::vector<OcrBatchPage>& pages) {
    std::string out;
    for (const OcrBatchPage& p : pages) {
        out += SerializeBatchPageJson(p);
        out += "\n";
    }
    return out;
}

// ---------- 缓存 ----------
std::wstring OcrBookKey(const std::wstring& bookPath) {
    std::wstring key = NormalizePathKey(bookPath);
    uint64_t h = 1469598103934665603ull;
    for (wchar_t c : key) {
        h ^= static_cast<uint64_t>(static_cast<uint16_t>(c));
        h *= 1099511628211ull;
    }
    wchar_t buf[17];
    swprintf_s(buf, L"%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::wstring OcrCacheDir(const std::wstring& baseDir, const std::wstring& bookPath) {
    std::wstring dir = baseDir;
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
    return dir + L"ocrdata\\" + OcrBookKey(bookPath);
}

namespace {
std::wstring CachePagePath(const std::wstring& dir, int dispPage) {
    wchar_t buf[32];
    swprintf_s(buf, L"\\p%04d.json", dispPage);
    return dir + buf;
}
} // namespace

bool SaveOcrCacheMeta(const std::wstring& dir, const OcrCacheMeta& meta) {
    std::wstring parent = dir.substr(0, dir.find_last_of(L"\\"));
    EnsureDir(parent);
    EnsureDir(dir);
    std::string s = "book=" + WideToUtf8(meta.bookPath) + "\n";
    s += "variant=" + std::to_string(meta.variant) + "\n";
    s += "version=" + WideToUtf8(meta.packVersion) + "\n";
    s += "pages=" + std::to_string(meta.pageCount) + "\n";
    s += "meta=" + std::to_string(kOcrCacheMetaVersion) + "\n";
    s += "fingerprint=" + WideToUtf8(meta.fingerprint) + "\n";
    return WriteWholeFileUtf8(dir + L"\\meta.txt", s);
}

bool LoadOcrCacheMeta(const std::wstring& dir, OcrCacheMeta& meta) {
    std::string s;
    if (!ReadWholeFileUtf8(dir + L"\\meta.txt", s)) return false;
    meta = OcrCacheMeta{};
    size_t pos = 0;
    while (pos < s.size()) {
        size_t nl = s.find('\n', pos);
        std::string line = s.substr(pos, nl == std::string::npos ? nl : nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq != std::string::npos) {
            std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            if (k == "book") meta.bookPath = Utf8ToWide(v);
            else if (k == "variant") meta.variant = std::atoi(v.c_str());
            else if (k == "version") meta.packVersion = Utf8ToWide(v);
            else if (k == "pages") meta.pageCount = std::atoi(v.c_str());
            else if (k == "meta") meta.metaVersion = std::atoi(v.c_str());
            else if (k == "fingerprint") meta.fingerprint = Utf8ToWide(v);
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return true;
}

bool SaveOcrCachedPage(const std::wstring& dir, const OcrBatchPage& p) {
    std::wstring parent = dir.substr(0, dir.find_last_of(L"\\"));
    EnsureDir(parent);
    EnsureDir(dir);
    return WriteWholeFileUtf8(CachePagePath(dir, p.res.dispPage), SerializeBatchPageJson(p));
}

bool LoadOcrCachedPage(const std::wstring& dir, int dispPage, OcrBatchPage& out) {
    std::string s;
    if (!ReadWholeFileUtf8(CachePagePath(dir, dispPage), s)) return false;
    return ParseBatchPageJson(s, out);
}

// ---------- 内容指纹与断点认账（v1.6.4 C3） ----------
namespace {
struct FnvMix {
    uint64_t h = 1469598103934665603ull;
    void Bytes(const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 1099511628211ull;
        }
    }
    void U64(uint64_t v) { Bytes(&v, sizeof(v)); }
    void Str(const std::string& s) {
        U64(s.size());
        Bytes(s.data(), s.size());
    }
    void FileStamp(const WIN32_FILE_ATTRIBUTE_DATA& fi) {
        U64((static_cast<uint64_t>(fi.nFileSizeHigh) << 32) | fi.nFileSizeLow);
        U64((static_cast<uint64_t>(fi.ftLastWriteTime.dwHighDateTime) << 32) |
            fi.ftLastWriteTime.dwLowDateTime);
    }
};
} // namespace

std::wstring ComputeOcrFingerprint(const std::wstring& bookPath, const std::string& pipeSig,
                                   int rot, const std::wstring& ignoreStr) {
    FnvMix mix;
    DWORD attr = GetFileAttributesW(bookPath.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        mix.U64(0xD12Eull); // 文件夹源标记
        WIN32_FILE_ATTRIBUTE_DATA di{};
        if (GetFileAttributesExW(bookPath.c_str(), GetFileExInfoStandard, &di))
            mix.FileStamp(di);
        std::wstring pat = bookPath;
        while (pat.size() > 1 && (pat.back() == L'\\' || pat.back() == L'/')) pat.pop_back();
        // 逐条目（按名排序保证确定性）：名 + 大小 + 修改时间。
        std::map<std::wstring, WIN32_FILE_ATTRIBUTE_DATA> entries;
        WIN32_FIND_DATAW fd{};
        HANDLE hf = FindFirstFileW((pat + L"\\*").c_str(), &fd);
        if (hf != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                WIN32_FILE_ATTRIBUTE_DATA fi{};
                fi.nFileSizeHigh = fd.nFileSizeHigh;
                fi.nFileSizeLow = fd.nFileSizeLow;
                fi.ftLastWriteTime = fd.ftLastWriteTime;
                entries[fd.cFileName] = fi;
            } while (FindNextFileW(hf, &fd));
            FindClose(hf);
        }
        for (const auto& kv : entries) {
            mix.Str(WideToUtf8(kv.first));
            mix.FileStamp(kv.second);
        }
    } else if (attr != INVALID_FILE_ATTRIBUTES) {
        mix.U64(0xF11Eull); // 单文件源标记
        WIN32_FILE_ATTRIBUTE_DATA fi{};
        if (GetFileAttributesExW(bookPath.c_str(), GetFileExInfoStandard, &fi))
            mix.FileStamp(fi);
    } else {
        mix.Str(WideToUtf8(bookPath)); // 本体不可达：退化为路径本身，仍确定性
    }
    mix.Str(pipeSig);
    mix.U64(static_cast<uint64_t>(rot));
    mix.Str(WideToUtf8(ignoreStr));
    wchar_t buf[17];
    swprintf_s(buf, L"%016llx", static_cast<unsigned long long>(mix.h));
    return buf;
}

bool OcrCacheMetaMatches(const OcrCacheMeta& stored, const OcrCacheMeta& want) {
    return stored.metaVersion >= kOcrCacheMetaVersion && !stored.fingerprint.empty() &&
           stored.variant == want.variant && stored.packVersion == want.packVersion &&
           stored.pageCount == want.pageCount && stored.fingerprint == want.fingerprint;
}

// ---------- 整本 OCR 汇总行文案（v1.6.4 A2：失败如实呈现） ----------
std::wstring BuildOcrRunSummary(bool cancel, int doneCount, int fresh, int skipped,
                                int failedPages, const std::wstring& lastErr,
                                const std::vector<std::wstring>& made,
                                const std::vector<std::wstring>& failedOutputs,
                                bool outputsAllFailed, const std::wstring& baseName,
                                int cacheSaveFails) {
    std::wstring s;
    if (cancel) {
        s = L"已取消：完成 " + std::to_wstring(doneCount) + L" 页，进度已存（下次打开本书可续跑）";
    } else if (outputsAllFailed) {
        s = L"识别完成，但所选输出全部生成失败：共 " + std::to_wstring(doneCount) +
            L" 页（新识别 " + std::to_wstring(fresh) + L" 页，断点跳过 " +
            std::to_wstring(skipped) + L" 页";
        if (failedPages > 0) s += L"，识别失败 " + std::to_wstring(failedPages) + L" 页";
        s += L"）";
    } else {
        s = L"完成：共 " + std::to_wstring(doneCount) + L" 页（新识别 " +
            std::to_wstring(fresh) + L" 页，断点跳过 " + std::to_wstring(skipped) + L" 页";
        if (failedPages > 0) s += L"，失败 " + std::to_wstring(failedPages) + L" 页";
        s += L"）";
    }
    if (!made.empty()) {
        s += L"；已生成 ";
        for (size_t i = 0; i < made.size(); ++i) {
            if (i) s += L"、";
            s += made[i];
        }
        s += L"（" + baseName + L".*）";
    }
    if (!failedOutputs.empty()) {
        s += L"；未生成：";
        for (size_t i = 0; i < failedOutputs.size(); ++i) {
            if (i) s += L"、";
            s += failedOutputs[i];
        }
    }
    if (cacheSaveFails > 0)
        s += L"；断点进度保存失败 " + std::to_wstring(cacheSaveFails) +
             L" 次（下次打开本书可能无法续跑）";
    if (!lastErr.empty()) s += L"；最近错误：" + lastErr;
    return s;
}

// ---------- 忽略区域 ----------
std::wstring FormatIgnoreRects(const std::vector<IgnoreRect>& rects) {
    std::wstring s;
    for (const IgnoreRect& r : rects) {
        if (!s.empty()) s += L';';
        s += std::to_wstring(r.x0) + L"," + std::to_wstring(r.y0) + L"," +
             std::to_wstring(r.x1) + L"," + std::to_wstring(r.y1);
    }
    return s;
}

bool ParseIgnoreRects(const std::wstring& s, std::vector<IgnoreRect>& out) {
    out.clear();
    if (s.empty()) return true;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t sc = s.find(L';', pos);
        std::wstring part = s.substr(pos, sc == std::wstring::npos ? sc : sc - pos);
        if (!part.empty()) {
            int v[4] = {0, 0, 0, 0};
            size_t p2 = 0;
            bool ok = true;
            for (int i = 0; i < 4; ++i) {
                size_t cm = part.find(L',', p2);
                std::wstring num =
                    part.substr(p2, cm == std::wstring::npos ? cm : cm - p2);
                if (num.empty()) {
                    ok = false;
                    break;
                }
                v[i] = _wtoi(num.c_str());
                if (cm == std::wstring::npos && i < 3) {
                    ok = false;
                    break;
                }
                p2 = cm + 1;
            }
            if (!ok) return false;
            IgnoreRect r;
            r.x0 = std::clamp(std::min(v[0], v[2]), 0, 1000);
            r.x1 = std::clamp(std::max(v[0], v[2]), 0, 1000);
            r.y0 = std::clamp(std::min(v[1], v[3]), 0, 1000);
            r.y1 = std::clamp(std::max(v[1], v[3]), 0, 1000);
            out.push_back(r);
        }
        if (sc == std::wstring::npos) break;
        pos = sc + 1;
    }
    return true;
}

int FilterIgnoredLines(OcrPageResult& res, const std::vector<IgnoreRect>& regions) {
    if (regions.empty() || res.xform.srcW <= 0 || res.xform.srcH <= 0) return 0;
    std::vector<OcrLine> kept;
    kept.reserve(res.lines.size());
    int dropped = 0;
    for (const OcrLine& ln : res.lines) {
        OcrBox sb = MapBoxToSource(res.xform, ln.box);
        double rx0 = sb.x0 * 1000.0 / res.xform.srcW;
        double ry0 = sb.y0 * 1000.0 / res.xform.srcH;
        double rx1 = sb.x1 * 1000.0 / res.xform.srcW;
        double ry1 = sb.y1 * 1000.0 / res.xform.srcH;
        double area = (rx1 - rx0) * (ry1 - ry0);
        bool drop = false;
        if (area > 0) {
            for (const IgnoreRect& r : regions) {
                double ix = std::min(rx1, static_cast<double>(r.x1)) -
                            std::max(rx0, static_cast<double>(r.x0));
                double iy = std::min(ry1, static_cast<double>(r.y1)) -
                            std::max(ry0, static_cast<double>(r.y0));
                if (ix > 0 && iy > 0 && ix * iy >= 0.5 * area) {
                    drop = true;
                    break;
                }
            }
        }
        if (drop) ++dropped;
        else kept.push_back(ln);
    }
    res.lines = std::move(kept);
    return dropped;
}

// ---------- 目录页解析 ----------
namespace {

std::wstring NormalizeDigits(std::wstring s) {
    for (wchar_t& c : s) {
        if (c >= L'０' && c <= L'９') c = static_cast<wchar_t>(L'0' + (c - L'０'));
    }
    return s;
}

bool IsLeaderChar(wchar_t c) {
    return c == L'.' || c == L'．' || c == L'·' || c == L'…' || c == L'─' ||
           c == L'-' || c == L'—' || c == L' ' || c == L'\t' || c == L'•';
}

std::wstring TrimRight(const std::wstring& s, bool leaders) {
    size_t n = s.size();
    while (n > 0) {
        wchar_t c = s[n - 1];
        if (c == L' ' || c == L'\t' || (leaders && IsLeaderChar(c))) --n;
        else break;
    }
    return s.substr(0, n);
}

std::wstring TrimLeft(const std::wstring& s) {
    size_t i = s.find_first_not_of(L" \t");
    return i == std::wstring::npos ? L"" : s.substr(i);
}

// 行尾页码拆分：成功时 title 为剥除引导符后的标题，page 为页码。
bool SplitTrailingPage(const std::wstring& raw, std::wstring& title, int& page) {
    std::wstring s = TrimRight(NormalizeDigits(raw), false);
    size_t n = s.size();
    size_t i = n;
    while (i > 0 && iswdigit(s[i - 1])) --i;
    if (i == n) return false; // 尾部无数字
    page = _wtoi(s.substr(i).c_str());
    title = TrimRight(s.substr(0, i), true);
    return true;
}

// 编号前缀的层级（0 = 无编号）。规则见 ocrbatch.h 第 4 条。
int NumberingDepth(const std::wstring& t) {
    if (t.size() >= 3 && t[0] == L'第') {
        size_t j = 1;
        while (j < t.size() &&
               (iswdigit(t[j]) || t[j] == L'一' || t[j] == L'二' || t[j] == L'三' ||
                t[j] == L'四' || t[j] == L'五' || t[j] == L'六' || t[j] == L'七' ||
                t[j] == L'八' || t[j] == L'九' || t[j] == L'十' || t[j] == L'百' ||
                t[j] == L'零'))
            ++j;
        if (j > 1 && j < t.size()) {
            wchar_t c = t[j];
            if (c == L'章' || c == L'篇' || c == L'部' || c == L'卷' || c == L'回') return 1;
            if (c == L'节' || c == L'讲') return 2;
        }
    }
    if (!t.empty() && (t[0] == L'（' || t[0] == L'(')) {
        size_t close = t.find_first_of(L"）)");
        if (close != std::wstring::npos && close > 1) {
            bool allDigit = true;
            for (size_t k = 1; k < close; ++k)
                if (!iswdigit(t[k])) allDigit = false;
            if (allDigit) return 2;
        }
    }
    if (!t.empty() && iswdigit(t[0])) {
        int comps = 0;
        size_t i = 0;
        while (i < t.size()) {
            size_t b = i;
            while (i < t.size() && iswdigit(t[i])) ++i;
            if (i == b) break;
            ++comps;
            if (i < t.size() && t[i] == L'.' && i + 1 < t.size() && iswdigit(t[i + 1])) {
                ++i;
                continue;
            }
            break;
        }
        if (comps >= 1) {
            // 编号后须有分隔（、 . ． 空格）或直接接标题文字，才算编号。
            if (i >= t.size() || t[i] == L'、' || t[i] == L'.' || t[i] == L'．' ||
                t[i] == L' ' || t[i] == L'\t' || t[i] >= 0x2E80)
                return std::min(comps, 4);
        }
    }
    return 0;
}

} // namespace

TocParseOut ParseTocFromOcr(const OcrPageResult& res) {
    TocParseOut out;
    struct RawEntry {
        std::wstring title;
        int page = -1;
        int x0 = 0;
        int h = 0;
        int numDepth = 0;
        int lastY1 = 0; // 最后一段标题文字行的底边（续行相邻判定）
    };
    std::vector<RawEntry> raw;
    std::vector<int> heights;
    for (const OcrLine& ln : res.lines)
        if (!TrimLeft(ln.text).empty()) heights.push_back(ln.box.H());
    int medH = 0;
    if (!heights.empty()) {
        std::vector<int> sorted = heights;
        std::sort(sorted.begin(), sorted.end());
        medH = sorted[sorted.size() / 2];
    }
    for (const OcrLine& ln : res.lines) {
        std::wstring text = TrimLeft(ln.text);
        if (text.empty()) continue;
        std::wstring title;
        int page = -1;
        bool hasPage = SplitTrailingPage(text, title, page);
        if (hasPage && title.empty()) {
            // 只有引导符+页码：补给上一条待定条目。
            if (!raw.empty() && raw.back().page < 0) raw.back().page = page;
            continue;
        }
        if (!hasPage) {
            title = TrimRight(text, true);
            if (title.empty()) continue;
            int nd = NumberingDepth(title);
            if (!raw.empty() && raw.back().page < 0 && nd == 0) {
                raw.back().title += title; // 标题续行
                raw.back().lastY1 = ln.box.y1;
                continue;
            }
            RawEntry e;
            e.title = title;
            e.page = -1;
            e.x0 = ln.box.x0;
            e.h = ln.box.H();
            e.numDepth = nd;
            e.lastY1 = ln.box.y1;
            raw.push_back(std::move(e));
            continue;
        }
        // 带页码行：若上一条目页码待定、本行无编号前缀且与上一行紧邻，
        // 这是长标题折行后的后半行（页码惯例落在末行尾）——并入上一条。
        if (!raw.empty() && raw.back().page < 0 && NumberingDepth(title) == 0 &&
            (medH <= 0 || ln.box.y0 - raw.back().lastY1 <= medH * 6 / 5)) {
            raw.back().title += title;
            raw.back().page = page;
            raw.back().lastY1 = ln.box.y1;
            continue;
        }
        RawEntry e;
        e.title = title;
        e.page = page;
        e.x0 = ln.box.x0;
        e.h = ln.box.H();
        e.numDepth = NumberingDepth(title);
        e.lastY1 = ln.box.y1;
        raw.push_back(std::move(e));
    }
    // 待定页码回填：下一条 -> 上一条 -> 1。
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i].page >= 0) continue;
        int p = -1;
        for (size_t j = i + 1; j < raw.size(); ++j)
            if (raw[j].page >= 0) { p = raw[j].page; break; }
        if (p < 0)
            for (size_t j = i; j-- > 0;)
                if (raw[j].page >= 0) { p = raw[j].page; break; }
        raw[i].page = p >= 0 ? p : 1;
    }
    // 层级：编号优先，其次缩进/大标题；防跳级钳制。
    int minX = 0;
    bool haveX = false;
    for (const RawEntry& e : raw) {
        if (!haveX || e.x0 < minX) minX = e.x0;
        haveX = true;
    }
    double unit = medH > 0 ? medH * 1.2 : 20.0;
    int prevDepth = 0;
    int pagedCount = 0, leftCount = 0, rightCount = 0;
    for (const RawEntry& e : raw) {
        int depth;
        if (e.numDepth > 0) {
            depth = e.numDepth;
        } else if (medH > 0 && e.h >= 1.35 * medH) {
            depth = 1;
        } else {
            depth = 1 + static_cast<int>(std::lround((e.x0 - minX) / unit));
            depth = std::clamp(depth, 1, 4);
        }
        if (depth > prevDepth + 1) depth = prevDepth + 1;
        if (depth < 1) depth = 1;
        prevDepth = depth;
        TocEntry te;
        te.title = e.title;
        te.depth = depth;
        te.page = e.page;
        te.field5 = 5; // PageType 存储值：真实书恒 6 -> 存值 5，与页码无关（v1.6.4 修 A1）
        out.entries.push_back(std::move(te));
        ++pagedCount;
        if (res.imgW > 0) {
            if (e.x0 < res.imgW * 0.45) ++leftCount;
            else if (e.x0 > res.imgW * 0.55) ++rightCount;
        }
    }
    if (pagedCount >= 6 && leftCount >= 3 && rightCount >= 3 &&
        leftCount + rightCount >= 0.6 * pagedCount)
        out.multiColumnSuspected = true;
    return out;
}

// ---------- txt / md ----------
std::wstring BuildTxtExport(const std::vector<OcrBatchPage>& pages) {
    std::wstring out;
    for (const OcrBatchPage& p : pages) {
        if (!out.empty()) out += L"\r\n\r\n";
        out += BuildPlainText(p.res);
    }
    return out;
}

std::wstring BuildMdExport(const std::vector<OcrBatchPage>& pages) {
    std::wstring out;
    for (const OcrBatchPage& p : pages) {
        if (!out.empty()) out += L"\r\n\r\n";
        out += L"## 第 " + std::to_wstring(p.res.dispPage + 1) + L" 页\r\n\r\n";
        out += BuildPlainText(p.res);
    }
    return out;
}
