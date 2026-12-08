// thumb 共享的包读取层实现（见 zipread.h）。
// 封面段规则是 BookSource::AssembleBook / ClassifyPage 的同口径复刻，
// 但不链主程序逻辑——DLL 只依赖 miniz + zipcrypto + datcodec。
#include "zipread.h"

#include <algorithm>
#include <cctype>

#include "miniz.h"
#include "zipcrypto.h"

// ---------- miniz reader 的 RAII 包装 ----------
namespace {
struct MemZip {
    mz_zip_archive zip{};
    bool inited = false;
    bool Init(const uint8_t* bytes, size_t len) {
        return (inited = mz_zip_reader_init_mem(&zip, bytes, len, 0) != 0);
    }
    ~MemZip() {
        if (inited) mz_zip_reader_end(&zip);
    }
    MemZip() = default;
    MemZip(const MemZip&) = delete;
    MemZip& operator=(const MemZip&) = delete;
};

HINSTANCE g_hThumbModule = nullptr;

// 成员名基名（'/' 后一段）；无 '/' 则整体。
std::string BaseNameOf(const std::string& name) {
    size_t p = name.find_last_of('/');
    return p == std::string::npos ? name : name.substr(p + 1);
}

bool AllDigits(const std::string& s, size_t pos, size_t len) {
    if (pos + len > s.size()) return false;
    for (size_t i = 0; i < len; ++i)
        if (!std::isdigit(static_cast<unsigned char>(s[pos + i]))) return false;
    return true;
}

bool ParseDigits(const std::string& s, size_t pos, size_t len, int& num) {
    if (!AllDigits(s, pos, len)) return false;
    int v = 0;
    for (size_t i = 0; i < len; ++i) v = v * 10 + (s[pos + i] - '0');
    num = v;
    return true;
}

// 与 LoadPasswords（viewlogic.cpp）同口径：宽串 → 本地代码页窄串。
std::string WideToLocalNarrow(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_ACP, 0, w.data(), static_cast<int>(w.size()),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_ACP, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), n, nullptr, nullptr);
    return out;
}

// zip 结构一律小端。
uint16_t Rd16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
uint32_t Rd32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
uint64_t Rd64(const uint8_t* p) {
    return static_cast<uint64_t>(Rd32(p)) |
           (static_cast<uint64_t>(Rd32(p + 4)) << 32);
}
} // namespace

void SetThumbModuleInstance(HINSTANCE hInst) { g_hThumbModule = hInst; }

std::wstring ThumbDataDir() {
    wchar_t path[MAX_PATH] = {};
    HMODULE mod = g_hThumbModule ? static_cast<HMODULE>(g_hThumbModule) : nullptr;
    DWORD n = GetModuleFileNameW(mod, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L".";
    std::wstring dir(path, n);
    size_t p = dir.find_last_of(L"\\/");
    return p == std::wstring::npos ? dir : dir.substr(0, p);
}

bool ReadStreamFully(IStream* stream, std::vector<uint8_t>& out) {
    out.clear();
    if (!stream) return false;
    uint8_t chunk[65536];
    for (;;) {
        ULONG got = 0;
        HRESULT hr = stream->Read(chunk, sizeof(chunk), &got);
        if (FAILED(hr)) return false;
        if (got == 0) break;
        if (out.size() + got > kThumbMaxPackageBytes) return false;
        out.insert(out.end(), chunk, chunk + got);
    }
    return !out.empty();
}

bool ReadFileFully(const std::wstring& path, std::vector<uint8_t>& out) {
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    uint8_t chunk[65536];
    bool ok = true;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(h, chunk, sizeof(chunk), &got, nullptr)) {
            ok = false;
            break;
        }
        if (got == 0) break; // 读完
        if (out.size() + got > kThumbMaxPackageBytes) {
            ok = false;
            break;
        }
        out.insert(out.end(), chunk, chunk + got);
    }
    CloseHandle(h);
    return ok && !out.empty();
}

// ---------- 随机读字节源 ----------
FileZipSource::FileZipSource(const std::wstring& path) {
    handle_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz{};
        if (GetFileSizeEx(handle_, &sz) && sz.QuadPart > 0)
            size_ = static_cast<uint64_t>(sz.QuadPart);
    }
}

FileZipSource::~FileZipSource() {
    if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
}

bool FileZipSource::ReadAt(uint64_t ofs, void* buf, size_t len) {
    if (handle_ == INVALID_HANDLE_VALUE) return false;
    if (len == 0) return true;
    if (ofs + len > size_) return false; // 越界读一律失败（损坏包）
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(ofs);
    if (!SetFilePointerEx(handle_, pos, nullptr, FILE_BEGIN)) return false;
    uint8_t* p = static_cast<uint8_t*>(buf);
    size_t left = len;
    while (left > 0) {
        DWORD chunk = left > 0x40000000u ? 0x40000000u : static_cast<DWORD>(left);
        DWORD got = 0;
        if (!ReadFile(handle_, p, chunk, &got, nullptr) || got == 0) return false;
        p += got;
        left -= got;
    }
    return true;
}

StreamZipSource::StreamZipSource(IStream* stream) : stream_(stream) {
    if (!stream_) return;
    // 探 Seek 能力并取长度：Seek(END) 位置即长度，再回开头。
    ULARGE_INTEGER end{};
    LARGE_INTEGER zero{};
    if (SUCCEEDED(stream_->Seek(zero, STREAM_SEEK_END, &end)) &&
        SUCCEEDED(stream_->Seek(zero, STREAM_SEEK_SET, nullptr))) {
        size_ = end.QuadPart;
        seekable_ = true;
    }
}

bool StreamZipSource::ReadAt(uint64_t ofs, void* buf, size_t len) {
    if (!seekable_ || !stream_) return false;
    if (len == 0) return true;
    if (ofs + len > size_) return false;
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(ofs);
    if (FAILED(stream_->Seek(pos, STREAM_SEEK_SET, nullptr))) return false;
    uint8_t* p = static_cast<uint8_t*>(buf);
    size_t left = len;
    while (left > 0) {
        ULONG chunk = left > 0x40000000u ? 0x40000000u : static_cast<ULONG>(left);
        ULONG got = 0;
        if (FAILED(stream_->Read(p, chunk, &got)) || got == 0) return false;
        p += got;
        left -= got;
    }
    return true;
}

// ---------- 随机读打开：EOCD（含 Zip64）+ 中央目录 ----------
bool OpenZipPackage(ZipByteSource* src, std::vector<ZipMemberInfo>& members) {
    members.clear();
    if (!src || !src->Seekable()) return false;
    uint64_t size = src->Size();
    if (size < 22) return false; // 连一个 EOCD 都装不下
    // EOCD 在文件尾：注释最长 65535 字节，尾区最多 65535+22。
    uint64_t tailLen = size < 65535u + 22u ? size : 65535u + 22u;
    std::vector<uint8_t> tail(static_cast<size_t>(tailLen));
    if (!src->ReadAt(size - tailLen, tail.data(), static_cast<size_t>(tailLen)))
        return false;
    // 从后往前找 EOCD 签名；注释里也可能出现签名，须用注释长度校验：
    // EOCD 末尾必须正好是文件尾。
    uint64_t eocdPos = UINT64_MAX;
    for (uint64_t i = tailLen - 22;; --i) {
        if (tail[static_cast<size_t>(i)] == 0x50 &&
            tail[static_cast<size_t>(i) + 1] == 0x4B &&
            tail[static_cast<size_t>(i) + 2] == 0x05 &&
            tail[static_cast<size_t>(i) + 3] == 0x06) {
            uint16_t commentLen = Rd16(&tail[static_cast<size_t>(i) + 20]);
            if (i + 22 + commentLen == tailLen) {
                eocdPos = i;
                break;
            }
        }
        if (i == 0) break;
    }
    if (eocdPos == UINT64_MAX) return false;
    const uint8_t* e = tail.data() + static_cast<size_t>(eocdPos);
    uint16_t diskNo = Rd16(e + 4), cdDisk = Rd16(e + 6);
    uint32_t entriesDisk = Rd16(e + 8), entriesTotal = Rd16(e + 10);
    uint32_t cdSize32 = Rd32(e + 12), cdOfs32 = Rd32(e + 16);
    if (diskNo != 0 || cdDisk != 0 || entriesDisk != entriesTotal)
        return false; // 多盘包不支持
    uint64_t cdSize = cdSize32, cdOfs = cdOfs32, total = entriesTotal;
    if (entriesTotal == 0xFFFF || cdSize32 == 0xFFFFFFFF ||
        cdOfs32 == 0xFFFFFFFF) {
        // Zip64：EOCD 前 20 字节是定位器，指向 Zip64 EOCD 记录。
        uint64_t eocdAbs = size - tailLen + eocdPos;
        if (eocdAbs < 20) return false;
        uint8_t loc[20];
        if (!src->ReadAt(eocdAbs - 20, loc, 20)) return false;
        if (!(loc[0] == 0x50 && loc[1] == 0x4B && loc[2] == 0x06 &&
              loc[3] == 0x07))
            return false;
        uint64_t z64Ofs = Rd64(loc + 8);
        uint8_t z64[56];
        if (!src->ReadAt(z64Ofs, z64, 56)) return false;
        if (!(z64[0] == 0x50 && z64[1] == 0x4B && z64[2] == 0x06 &&
              z64[3] == 0x06))
            return false;
        if (Rd32(z64 + 16) != 0 || Rd32(z64 + 20) != 0) return false; // 多盘
        if (Rd64(z64 + 24) != Rd64(z64 + 32)) return false;
        total = Rd64(z64 + 32);
        cdSize = Rd64(z64 + 40);
        cdOfs = Rd64(z64 + 48);
    }
    if (total == 0 || total > 1000000) return false; // 空包 / 成员数失控
    if (cdOfs + cdSize > size || cdSize < total * 46) return false;
    if (cdSize > 256u * 1024u * 1024u) return false; // 目录区本身失控
    std::vector<uint8_t> cd(static_cast<size_t>(cdSize));
    if (!src->ReadAt(cdOfs, cd.data(), static_cast<size_t>(cdSize))) return false;
    size_t p = 0;
    for (uint64_t i = 0; i < total; ++i) {
        if (p + 46 > cd.size()) return false;
        const uint8_t* h = cd.data() + p;
        if (!(h[0] == 0x50 && h[1] == 0x4B && h[2] == 0x01 && h[3] == 0x02))
            return false;
        uint16_t flags = Rd16(h + 8);
        uint16_t method = Rd16(h + 10);
        uint32_t crc = Rd32(h + 16);
        uint64_t comp = Rd32(h + 20), uncomp = Rd32(h + 24);
        uint16_t nameLen = Rd16(h + 28), extraLen = Rd16(h + 30),
                 commentLen = Rd16(h + 32);
        uint16_t diskStart = Rd16(h + 34);
        uint64_t localOfs = Rd32(h + 42);
        if (diskStart != 0) return false; // 多盘包不支持
        if (p + 46 + nameLen + extraLen + commentLen > cd.size()) return false;
        // Zip64 扩展字段 0x0001：按 uncomp/comp/localOfs/disk 顺序，只补
        // 32 位字段为 0xFFFFFFFF（0xFFFF）的那几项。
        if (comp == 0xFFFFFFFF || uncomp == 0xFFFFFFFF ||
            localOfs == 0xFFFFFFFF || diskStart == 0xFFFF) {
            const uint8_t* extra = h + 46 + nameLen;
            bool found = false;
            for (size_t ep = 0; ep + 4 <= extraLen;) {
                uint16_t tag = Rd16(extra + ep);
                uint16_t sz = Rd16(extra + ep + 2);
                if (ep + 4 + sz > extraLen) return false;
                if (tag == 0x0001) {
                    const uint8_t* v = extra + ep + 4;
                    size_t left = sz;
                    auto take64 = [&](uint64_t& dst) {
                        if (left < 8) return false;
                        dst = Rd64(v);
                        v += 8;
                        left -= 8;
                        return true;
                    };
                    if (uncomp == 0xFFFFFFFF && !take64(uncomp)) return false;
                    if (comp == 0xFFFFFFFF && !take64(comp)) return false;
                    if (localOfs == 0xFFFFFFFF && !take64(localOfs)) return false;
                    if (diskStart == 0xFFFF) {
                        if (left < 4) return false;
                        diskStart = Rd16(v);
                        if (diskStart != 0) return false;
                    }
                    found = true;
                    break;
                }
                ep += 4 + sz;
            }
            if (!found) return false;
        }
        std::string name(reinterpret_cast<const char*>(h + 46), nameLen);
        p += 46 + nameLen + extraLen + commentLen;
        if (name.empty()) continue; // 空名成员跳过（与旧 ListZipMembers 同口径）
        ZipMemberInfo m;
        m.name = std::move(name);
        m.index = static_cast<uint32_t>(i);
        m.encrypted = (flags & 0x1) != 0;
        m.compSize = comp;
        m.uncompSize = uncomp;
        m.localHeaderOfs = localOfs;
        m.method = method;
        m.crc = crc;
        members.push_back(std::move(m));
    }
    return !members.empty();
}

// ---------- 随机读抽取：只读该条目局部头 + 压缩数据 ----------
// 切一片（局部头 + 压缩数据）复用既有 ExtractZipEntry：局部头偏移归零，
// 解密/inflate/CRC 校验全部走老代码，不另写一份。
bool ExtractMemberFromSource(ZipByteSource* src, const ZipMemberInfo& member,
                             const std::vector<std::string>& passwords,
                             std::vector<uint8_t>& out) {
    out.clear();
    if (!src || !src->Seekable()) return false;
    if (member.uncompSize > kThumbMaxEntryBytes) return false;
    // 压缩数据不应超过解压后 + 1MB（stored 与 deflate 的开销都很小，
    // 另含 12 字节 ZipCrypto 头）；超限视为损坏，防恶意中央目录撑爆内存。
    if (member.compSize > member.uncompSize + 1024u * 1024u) return false;
    uint64_t size = src->Size();
    if (member.localHeaderOfs + 30 > size) return false;
    uint8_t lh[30];
    if (!src->ReadAt(member.localHeaderOfs, lh, 30)) return false;
    if (!(lh[0] == 0x50 && lh[1] == 0x4B && lh[2] == 0x03 && lh[3] == 0x04))
        return false;
    uint64_t headerLen = 30ull + Rd16(lh + 26) + Rd16(lh + 28);
    if (member.localHeaderOfs + headerLen + member.compSize > size) return false;
    std::vector<uint8_t> slice(
        static_cast<size_t>(headerLen + member.compSize));
    if (!src->ReadAt(member.localHeaderOfs, slice.data(), slice.size()))
        return false;
    mz_zip_archive_file_stat st{};
    st.m_local_header_ofs = 0; // 切片内局部头就在开头
    st.m_comp_size = member.compSize;
    st.m_uncomp_size = member.uncompSize;
    st.m_method = member.method;
    st.m_crc32 = member.crc;
    st.m_is_encrypted = member.encrypted ? 1 : 0;
    if (!member.encrypted) {
        return ExtractZipEntry(slice.data(), slice.size(), st, std::string(),
                               out) == ZipExtractError::None;
    }
    // 加密条目：密码表依次试解，CRC 定案；空密码也试一次（无密码表时）。
    if (passwords.empty()) {
        return ExtractZipEntry(slice.data(), slice.size(), st, std::string(),
                               out) == ZipExtractError::None;
    }
    for (const std::string& pw : passwords) {
        if (ExtractZipEntry(slice.data(), slice.size(), st, pw, out) ==
            ZipExtractError::None)
            return true;
        out.clear();
    }
    return false;
}

bool ListZipMembers(const uint8_t* zipBytes, size_t zipLen,
                    std::vector<ZipMemberInfo>& out) {
    out.clear();
    if (!zipBytes || zipLen == 0) return false;
    MemZip z;
    if (!z.Init(zipBytes, zipLen)) return false;
    mz_uint count = mz_zip_reader_get_num_files(&z.zip);
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat st{};
        if (!mz_zip_reader_file_stat(&z.zip, i, &st)) continue;
        if (st.m_is_directory) continue;
        ZipMemberInfo m;
        m.name = st.m_filename; // char 数组，一定有内容（空名已被上层过滤）
        if (m.name.empty()) continue;
        m.index = i;
        m.encrypted = (st.m_bit_flag & 0x1) != 0;
        m.compSize = st.m_comp_size;
        m.uncompSize = st.m_uncomp_size;
        m.localHeaderOfs = st.m_local_header_ofs;
        m.method = st.m_method;
        m.crc = st.m_crc32;
        out.push_back(std::move(m));
    }
    return !out.empty();
}

bool ExtractMemberBytes(const uint8_t* zipBytes, size_t zipLen,
                        const ZipMemberInfo& member,
                        const std::vector<std::string>& passwords,
                        std::vector<uint8_t>& out) {
    out.clear();
    if (!zipBytes || zipLen == 0) return false;
    if (member.uncompSize > kThumbMaxEntryBytes) return false;
    MemZip z;
    if (!z.Init(zipBytes, zipLen)) return false;
    mz_zip_archive_file_stat st{};
    if (!mz_zip_reader_file_stat(&z.zip, member.index, &st)) return false;
    if (!member.encrypted) {
        out.resize(static_cast<size_t>(st.m_uncomp_size));
        if (st.m_uncomp_size == 0) return true;
        return mz_zip_reader_extract_to_mem(&z.zip, member.index, out.data(),
                                            out.size(), 0) != 0;
    }
    // 加密条目：密码表依次试解，CRC 定案；空密码也试一次（无密码表时）。
    if (passwords.empty()) {
        return ExtractZipEntry(zipBytes, zipLen, st, std::string(), out) ==
               ZipExtractError::None;
    }
    for (const std::string& pw : passwords) {
        if (ExtractZipEntry(zipBytes, zipLen, st, pw, out) == ZipExtractError::None)
            return true;
        out.clear();
    }
    return false;
}

std::vector<std::string> LoadThumbPasswords() {
    std::vector<std::string> out;
    std::wstring ini = ThumbDataDir() + L"\\uvzreader.ini";
    int count = GetPrivateProfileIntW(L"Passwords", L"Count", 0, ini.c_str());
    if (count <= 0 || count > 64) return out;
    wchar_t buf[512];
    for (int i = 0; i < count; ++i) {
        wchar_t key[16];
        swprintf_s(key, L"P%d", i);
        DWORD n = GetPrivateProfileStringW(L"Passwords", key, L"", buf,
                                           static_cast<DWORD>(std::size(buf)),
                                           ini.c_str());
        if (n > 0) out.push_back(WideToLocalNarrow(std::wstring(buf, n)));
    }
    return out;
}

// ---------- 页名分类（与 BookSource::ClassifyPage 同口径） ----------
// seg: 0 cov / 1 bok / 2 leg / 3 fow / 4 !目录 / 5 正文 / 6 att / 7 bac。
// 须带扩展名（无 '.' 或 '.' 后无内容非法）；词干大小写不敏感。
bool ClassifyThumbPageName(const std::string& baseName, int& seg, int& num) {
    size_t dot = baseName.find_last_of('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= baseName.size())
        return false;
    std::string stem = baseName.substr(0, dot);
    if (stem.size() != 6) return false;
    for (char& c : stem)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (AllDigits(stem, 0, 6)) {
        seg = 5;
        return ParseDigits(stem, 0, 6, num);
    }
    if (stem[0] == '!') {
        seg = 4;
        return ParseDigits(stem, 1, 5, num);
    }
    static const char* kSegPrefix[8] = {"cov", "bok", "leg", "fow",
                                        nullptr, nullptr, "att", "bac"};
    for (int s : {0, 1, 2, 3, 6, 7}) {
        if (stem.compare(0, 3, kSegPrefix[s]) == 0) {
            seg = s;
            return ParseDigits(stem, 3, 3, num);
        }
    }
    return false;
}

bool PickCoverMember(const std::vector<ZipMemberInfo>& members, ZipMemberInfo& out) {
    struct Cand {
        int seg;
        int num;
        ZipMemberInfo m;
    };
    std::vector<Cand> cands;
    for (const ZipMemberInfo& m : members) {
        int seg = -1, num = 0;
        if (ClassifyThumbPageName(BaseNameOf(m.name), seg, num))
            cands.push_back({seg, num, m});
    }
    if (cands.empty()) return false;
    // 与 AssembleBook 同口径：段序优先，段内序号升序；cov002（多为封面背面/
    // 广告页）移到整个页序列的末尾——不是段内最后，而是所有页之后。
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
        auto key = [](const Cand& c) {
            int effSeg = (c.seg == 0 && c.num == 2) ? 8 : c.seg;
            return effSeg * 1000000 + c.num;
        };
        return key(a) < key(b);
    });
    out = cands.front().m;
    return true;
}

bool FindBookInfoMember(const std::vector<ZipMemberInfo>& members, ZipMemberInfo& out) {
    for (const ZipMemberInfo& m : members) {
        std::string base = BaseNameOf(m.name);
        if (base.size() != 12) continue; // "BookInfo.dat" 恰 12 字符
        bool same = true;
        static const char* want = "bookinfo.dat";
        for (size_t i = 0; i < 12; ++i) {
            if (std::tolower(static_cast<unsigned char>(base[i])) != want[i]) {
                same = false;
                break;
            }
        }
        if (same) {
            out = m;
            return true;
        }
    }
    return false;
}
