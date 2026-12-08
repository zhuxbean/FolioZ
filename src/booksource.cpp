#include "booksource.h"

#include <windows.h>

#include <algorithm>
#include <functional>

#include "mediasource.h"
#include "miniz.h"
#include "zipcrypto.h"

namespace {

std::wstring ToLower(std::wstring s) {
    for (auto& c : s) c = towlower(c);
    return s;
}

std::wstring BaseName(const std::wstring& name) {
    size_t pos = name.find_last_of(L"/\\");
    return pos == std::wstring::npos ? name : name.substr(pos + 1);
}

bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > (LONGLONG)4 * 1024 * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.assign(static_cast<size_t>(sz.QuadPart), 0);
    size_t done = 0;
    bool ok = true;
    while (done < out.size()) {
        DWORD want = static_cast<DWORD>(std::min<size_t>(out.size() - done, 1u << 26));
        DWORD got = 0;
        if (!ReadFile(h, out.data() + done, want, &got, nullptr) || got == 0) { ok = false; break; }
        done += got;
    }
    CloseHandle(h);
    return ok;
}

bool AllDigits(const std::wstring& s, size_t from, size_t count) {
    if (from + count > s.size()) return false;
    for (size_t i = from; i < from + count; ++i)
        if (s[i] < L'0' || s[i] > L'9') return false;
    return true;
}

// 规格第 5 节：按主名分类。主名（去扩展名）恒为 6 字符：
// cov/bok/leg/fow/att/bac + 3 位序号；'!' + 5 位；或纯 6 位正文号。
bool ClassifyPage(const std::wstring& baseName, SegKind& seg, int& num) {
    size_t dot = baseName.rfind(L'.');
    if (dot == std::wstring::npos || dot == 0 || dot + 1 >= baseName.size()) return false;
    std::wstring stem = baseName.substr(0, dot);
    if (stem.size() != 6) return false;
    std::wstring low = ToLower(stem);
    if (AllDigits(low, 0, 6)) {
        seg = SegKind::Body;
        num = std::stoi(low);
        return true;
    }
    if (low[0] == L'!' && AllDigits(low, 1, 5)) {
        seg = SegKind::Toc;
        num = std::stoi(low.substr(1));
        return true;
    }
    if (AllDigits(low, 3, 3)) {
        num = std::stoi(low.substr(3));
        const std::wstring p = low.substr(0, 3);
        if (p == L"cov") { seg = SegKind::Cov; return true; }
        if (p == L"bok") { seg = SegKind::Bok; return true; }
        if (p == L"leg") { seg = SegKind::Leg; return true; }
        if (p == L"fow") { seg = SegKind::Fow; return true; }
        if (p == L"att") { seg = SegKind::Att; return true; }
        if (p == L"bac") { seg = SegKind::Bac; return true; }
    }
    return false;
}

enum class DatKind { None, Contents, ContentsAlt, Info };

DatKind ClassifyDat(const std::wstring& baseName) {
    std::wstring low = ToLower(baseName);
    if (low == L"bookcontents.dat") return DatKind::Contents;
    if (low == L"_bookcontents.dat") return DatKind::ContentsAlt;
    if (low == L"bookinfo.dat") return DatKind::Info;
    return DatKind::None;
}

// 共享装配：names 为来源内全部成员名（可含路径前缀）；
// readByName 按原始成员名读字节。pageMembers 输出与 pages 等长的原始成员名。
bool AssembleBook(Book& book, const std::vector<std::wstring>& names,
                  const std::function<bool(const std::wstring&, std::vector<uint8_t>&)>& readByName,
                  std::vector<std::wstring>& pageMembers, std::wstring& err) {
    struct SegBucket {
        std::vector<std::pair<int, std::wstring>> items; // (序号, 原始成员名)
    };
    SegBucket buckets[8];
    std::wstring contentsName, contentsAltName, infoName;
    for (const auto& name : names) {
        std::wstring base = BaseName(name);
        SegKind seg;
        int num = 0;
        if (ClassifyPage(base, seg, num)) {
            buckets[static_cast<int>(seg)].items.emplace_back(num, name);
            continue;
        }
        switch (ClassifyDat(base)) {
            case DatKind::Contents: if (contentsName.empty()) contentsName = name; break;
            case DatKind::ContentsAlt: if (contentsAltName.empty()) contentsAltName = name; break;
            case DatKind::Info: if (infoName.empty()) infoName = name; break;
            default: break; // 规则外文件忽略（体检块再报）
        }
    }
    for (int s = 0; s < 8; ++s) {
        auto& items = buckets[s].items;
        std::stable_sort(items.begin(), items.end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& it : items) {
            PageRef pr;
            pr.name = BaseName(it.second);
            pr.seg = static_cast<SegKind>(s);
            pr.number = it.first;
            book.pages.push_back(std::move(pr));
            pageMembers.push_back(it.second);
        }
    }
    // cov002 放最后（原版 PDG 规则，Judy 标定）：封面段第 2 页（多为封面
    // 背面/广告页）不占正文前的位置，整体移到页序列末尾。
    if (book.pages.size() > 1) {
        for (size_t i = 0; i + 1 < book.pages.size(); ++i) {
            if (book.pages[i].seg == SegKind::Cov && book.pages[i].number == 2) {
                PageRef pr = book.pages[i];
                std::wstring pm = pageMembers[i];
                book.pages.erase(book.pages.begin() + static_cast<long>(i));
                pageMembers.erase(pageMembers.begin() + static_cast<long>(i));
                book.pages.push_back(std::move(pr));
                pageMembers.push_back(std::move(pm));
                break;
            }
        }
    }
    if (book.pages.empty()) {
        err = L"没有符合命名规则的页图（cov001 / !00001 / 000001 等）";
        return false;
    }

    // BookInfo.dat
    if (!infoName.empty()) {
        std::vector<uint8_t> bytes;
        if (readByName(infoName, bytes)) {
            book.info = ParseBookInfo(bytes.data(), bytes.size());
            book.hasInfo = true;
        }
    }

    // BookContents.dat（文件夹侧的 _bookcontents.dat 为次选）
    BookContentsResult parsed;
    const std::wstring& datName = !contentsName.empty() ? contentsName : contentsAltName;
    if (!datName.empty()) {
        std::vector<uint8_t> bytes;
        if (readByName(datName, bytes)) parsed = ParseBookContents(bytes.data(), bytes.size());
    }
    if (parsed.ok && !parsed.entries.empty()) {
        book.hasContentsDat = true;
        book.toc = parsed.entries;
        book.tocTarget.assign(book.toc.size(), -1);
        for (size_t i = 0; i < book.toc.size(); ++i)
            book.tocTarget[i] = book.FindBodyPage(book.toc[i].page);
    } else {
        // 无 dat 回退：按页序列生成平铺目录（对齐原版 0x401430 的回退行为）
        book.hasContentsDat = false;
        for (size_t i = 0; i < book.pages.size(); ++i) {
            const auto& p = book.pages[i];
            TocEntry e;
            size_t dot = p.name.rfind(L'.');
            e.title = dot == std::wstring::npos ? p.name : p.name.substr(0, dot);
            e.depth = 1;
            e.page = p.seg == SegKind::Body ? p.number : 0;
            e.field5 = 5;
            book.toc.push_back(std::move(e));
            book.tocTarget.push_back(static_cast<int>(i));
        }
    }
    return true;
}

std::wstring ZipNameToWide(const char* s) {
    // 成员名多为 ASCII；中文名多为 UTF-8 或 GBK 字节，依次尝试。
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, nullptr, 0);
    if (n > 0) {
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w.data(), n);
        if (!w.empty() && w.back() == L'\0') w.pop_back();
        return w;
    }
    n = MultiByteToWideChar(936, 0, s, -1, nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0) {
        MultiByteToWideChar(936, 0, s, -1, w.data(), n);
        if (!w.empty() && w.back() == L'\0') w.pop_back();
    }
    return w;
}

class ZipBook : public Book {
public:
    std::vector<uint8_t> zipBytes; // mz_zip_reader_init_mem 要求源缓冲常驻
    mz_zip_archive zip{};
    std::vector<mz_uint> pageZipIdx;
    std::string password; // ZipCrypto 密码（未加密包为空）

    ~ZipBook() override { mz_zip_reader_end(&zip); }

    bool ExtractEntry(mz_uint idx, std::vector<uint8_t>& out) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&zip, idx, &st)) return false;
        if (st.m_is_encrypted) {
            return ExtractZipEntry(zipBytes.data(), zipBytes.size(), st, password,
                                   out) == ZipExtractError::None;
        }
        out.assign(static_cast<size_t>(st.m_uncomp_size), 0);
        if (out.empty()) return true;
        return mz_zip_reader_extract_to_mem(&zip, idx, out.data(), out.size(), 0) != 0;
    }

    bool ReadPage(size_t seqIndex, std::vector<uint8_t>& out) override {
        if (seqIndex >= pageZipIdx.size()) return false;
        return ExtractEntry(pageZipIdx[seqIndex], out);
    }
};

class FolderBook : public Book {
public:
    std::wstring dir; // 以 '\\' 结尾
    bool ReadPage(size_t seqIndex, std::vector<uint8_t>& out) override {
        if (seqIndex >= pages.size()) return false;
        return ReadWholeFile(dir + pages[seqIndex].name, out);
    }
};

std::wstring FileTitleFallback(const std::wstring& path, bool isDir) {
    std::wstring trimmed = path;
    while (trimmed.size() > 1 && (trimmed.back() == L'\\' || trimmed.back() == L'/'))
        trimmed.pop_back(); // 目录路径常带尾随分隔符，先去掉再取末段
    std::wstring base = BaseName(trimmed);
    if (base.empty()) return path;
    if (!isDir) {
        size_t dot = base.rfind(L'.');
        if (dot != std::wstring::npos && dot > 0) base = base.substr(0, dot);
    }
    return base;
}

} // namespace

bool ClassifyPageName(const std::wstring& baseName, SegKind& seg, int& num) {
    return ClassifyPage(baseName, seg, num);
}

DatNameKind ClassifyDatName(const std::wstring& baseName) {
    switch (ClassifyDat(baseName)) {
        case DatKind::Contents: return DatNameKind::Contents;
        case DatKind::ContentsAlt: return DatNameKind::ContentsAlt;
        case DatKind::Info: return DatNameKind::Info;
        default: return DatNameKind::None;
    }
}

std::wstring MemberBaseName(const std::wstring& name) { return BaseName(name); }

std::wstring LowerExt(const std::wstring& path) {
    size_t dot = path.find_last_of(L'.');
    size_t slash = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) return L"";
    std::wstring ext = path.substr(dot);
    for (auto& c : ext) c = towlower(c);
    return ext;
}

std::unique_ptr<Book> OpenBook(const std::wstring& path, std::wstring& err) {
    return OpenBook(path, err, nullptr);
}

std::unique_ptr<Book> OpenBook(const std::wstring& path, std::wstring& err,
                               OpenBookOptions* opt) {
    DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        err = L"找不到文件或文件夹：" + path;
        return nullptr;
    }

    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        // 媒体文件来源按扩展名分发（其余文件仍按 ZIP/UVZ 试开）。
        std::wstring ext = LowerExt(path);
        if (ext == L".tif" || ext == L".tiff") return OpenTiffBook(path, err);
        if (ext == L".pdf") return OpenPdfBook(path, err);
        if (ext == L".djvu" || ext == L".djv") return OpenDjvuBook(path, err);
    }

    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        auto book = std::make_unique<FolderBook>();
        book->dir = path;
        if (!book->dir.empty() && book->dir.back() != L'\\' && book->dir.back() != L'/')
            book->dir += L'\\';
        std::vector<std::wstring> names;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((book->dir + L"*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) {
            err = L"无法列出文件夹内容：" + path;
            return nullptr;
        }
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            names.emplace_back(fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        auto readByName = [&](const std::wstring& name, std::vector<uint8_t>& out) {
            return ReadWholeFile(book->dir + name, out);
        };
        std::vector<std::wstring> pageMembers;
        if (!AssembleBook(*book, names, readByName, pageMembers, err)) return nullptr;
        book->title = book->hasInfo ? book->info.Get(L"书名") : L"";
        if (book->title.empty()) book->title = FileTitleFallback(path, true);
        return book;
    }

    // UVZ / ZIP 包
    auto book = std::make_unique<ZipBook>();
    if (!ReadWholeFile(path, book->zipBytes)) {
        err = L"无法读取文件：" + path;
        return nullptr;
    }
    if (!mz_zip_reader_init_mem(&book->zip, book->zipBytes.data(), book->zipBytes.size(), 0)) {
        err = L"不是有效的 ZIP/UVZ 包（中央目录损坏或格式不对）";
        return nullptr;
    }
    mz_uint count = mz_zip_reader_get_num_files(&book->zip);
    std::vector<std::wstring> names;
    std::vector<mz_uint> nameIdx;
    bool anyEncrypted = false;
    mz_uint probeIdx = 0;
    int probeRank = 99; // 探针优先序：BookContents.dat > BookInfo.dat > 页图
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&book->zip, i, &st)) continue;
        if (st.m_is_directory) continue;
        std::wstring wname = ZipNameToWide(st.m_filename);
        std::wstring base = BaseName(wname);
        SegKind seg;
        int num = 0;
        bool isPage = ClassifyPage(base, seg, num);
        DatKind dk = ClassifyDat(base);
        bool relevant = isPage || dk != DatKind::None;
        if (relevant && st.m_is_encrypted) {
            anyEncrypted = true;
            int rank = dk == DatKind::Contents    ? 0
                       : dk == DatKind::ContentsAlt ? 1
                       : dk == DatKind::Info        ? 2
                                                    : 3;
            if (rank < probeRank) {
                probeRank = rank;
                probeIdx = i;
            }
        }
        names.push_back(wname);
        nameIdx.push_back(i);
    }
    if (anyEncrypted) {
        // ZipCrypto：依次用候选密码试解探针条目，CRC 定案；全落空明确报错。
        // 探针若是 AES 加密条目（与 ZipCrypto 两套算法）直接判不支持，不问密码。
        bool hit = false;
        if (opt) {
            mz_zip_archive_file_stat pst;
            if (mz_zip_reader_file_stat(&book->zip, probeIdx, &pst)) {
                for (const auto& cand : opt->passwords) {
                    if (cand.empty()) continue;
                    std::vector<uint8_t> probe;
                    ZipExtractError ze = ExtractZipEntry(book->zipBytes.data(),
                                                         book->zipBytes.size(), pst, cand,
                                                         probe);
                    if (ze == ZipExtractError::None) {
                        book->password = cand;
                        opt->usedPassword = cand;
                        hit = true;
                        break;
                    }
                    if (ze == ZipExtractError::Unsupported) {
                        err = L"此包使用 AES 加密（WinZip AES），本版本暂不支持，"
                              L"仅支持 ZipCrypto 加密包";
                        return nullptr;
                    }
                }
            }
            opt->passwordFailed = !opt->passwords.empty();
        }
        if (!hit) {
            if (opt) opt->passwordRequired = true;
            err = L"此包已加密（ZipCrypto），需要正确密码才能打开";
            return nullptr;
        }
    }
    auto readByName = [&](const std::wstring& name, std::vector<uint8_t>& out) {
        for (size_t k = 0; k < names.size(); ++k) {
            if (names[k] == name) return book->ExtractEntry(nameIdx[k], out);
        }
        return false;
    };
    std::vector<std::wstring> pageMembers;
    if (!AssembleBook(*book, names, readByName, pageMembers, err)) return nullptr;
    // 页序列 -> zip 条目号
    book->pageZipIdx.reserve(pageMembers.size());
    for (const auto& pm : pageMembers) {
        mz_uint found = 0;
        for (size_t k = 0; k < names.size(); ++k)
            if (names[k] == pm) { found = nameIdx[k]; break; }
        book->pageZipIdx.push_back(found);
    }
    book->title = book->hasInfo ? book->info.Get(L"书名") : L"";
    if (book->title.empty()) book->title = FileTitleFallback(path, false);
    return book;
}
