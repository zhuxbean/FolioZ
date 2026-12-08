#include "ziputil.h"

#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "booksource.h"
#include "miniz.h"
#include "zipcrypto.h"

namespace {

std::wstring ZipNameToWide(const char* s) {
    // 与 booksource 同口径：UTF-8 优先，失败退 GBK。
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

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n,
                        nullptr, nullptr);
    return s;
}

std::wstring NormalizeName(std::wstring s) {
    for (auto& c : s)
        if (c == L'\\') c = L'/';
    while (!s.empty() && s.front() == L'/') s.erase(s.begin());
    return s;
}

class ZipMemberSource : public MemberSource {
public:
    std::vector<uint8_t> buf;
    mz_zip_archive zip{};
    mz_uint idx = 0;
    bool inited = false;
    std::string password; // ZipCrypto 密码（空 = 无）

    ~ZipMemberSource() override {
        if (inited) mz_zip_reader_end(&zip);
    }

    bool Init(const std::wstring& path, std::wstring& err) {
        if (!ReadWholeFileBytes(path, buf)) {
            err = L"无法读取文件：" + path;
            return false;
        }
        if (!mz_zip_reader_init_mem(&zip, buf.data(), buf.size(), 0)) {
            err = L"不是有效的 ZIP/UVZ 包（中央目录损坏或格式不对）";
            return false;
        }
        inited = true;
        return true;
    }

    bool Next(MemberItem& item) override {
        while (idx < mz_zip_reader_get_num_files(&zip)) {
            mz_uint i = idx++;
            mz_zip_archive_file_stat st;
            if (!mz_zip_reader_file_stat(&zip, i, &st)) continue;
            if (st.m_is_directory) continue;
            item.originalName = ZipNameToWide(st.m_filename);
            item.name = NormalizeName(item.originalName);
            if (st.m_is_encrypted) {
                if (password.empty()) {
                    error = L"成员已加密（ZipCrypto），需要密码：" + item.name;
                    return false;
                }
                ZipExtractError ze = ExtractZipEntry(buf.data(), buf.size(), st, password,
                                                     item.bytes);
                if (ze != ZipExtractError::None) {
                    error = (ze == ZipExtractError::BadPassword
                                 ? L"密码不正确，无法解出成员："
                                 : ze == ZipExtractError::Unsupported
                                     ? L"成员为 AES 加密，本版本不支持："
                                     : L"解压成员失败：") +
                            item.name;
                    return false;
                }
                return true;
            }
            item.bytes.assign(static_cast<size_t>(st.m_uncomp_size), 0);
            if (!item.bytes.empty() &&
                !mz_zip_reader_extract_to_mem(&zip, i, item.bytes.data(),
                                              item.bytes.size(), 0)) {
                error = L"解压成员失败：" + item.name;
                return false;
            }
            return true;
        }
        return false;
    }
};

class FolderMemberSource : public MemberSource {
public:
    std::wstring dir; // 以 '\\' 结尾
    HANDLE hFind = INVALID_HANDLE_VALUE;
    bool started = false;
    bool done = false;
    WIN32_FIND_DATAW fd{};

    ~FolderMemberSource() override {
        if (hFind != INVALID_HANDLE_VALUE) FindClose(hFind);
    }

    bool Init(const std::wstring& path) {
        dir = path;
        if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
        return true;
    }

    bool Next(MemberItem& item) override {
        if (done) return false;
        for (;;) {
            if (!started) {
                hFind = FindFirstFileW((dir + L"*").c_str(), &fd);
                if (hFind == INVALID_HANDLE_VALUE) {
                    error = L"无法列出文件夹内容：" + dir;
                    done = true;
                    return false;
                }
                started = true;
            } else {
                if (!FindNextFileW(hFind, &fd)) {
                    done = true;
                    return false;
                }
            }
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            item.originalName = fd.cFileName;
            item.name = fd.cFileName;
            if (!ReadWholeFileBytes(dir + fd.cFileName, item.bytes)) {
                error = L"无法读取文件：" + dir + fd.cFileName;
                return false;
            }
            return true;
        }
    }
};

} // namespace

bool ReadWholeFileBytes(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 ||
        sz.QuadPart > (LONGLONG)8 * 1024 * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.assign(static_cast<size_t>(sz.QuadPart), 0);
    size_t done = 0;
    bool ok = true;
    while (done < out.size()) {
        DWORD want = static_cast<DWORD>(std::min<size_t>(out.size() - done, 1u << 26));
        DWORD got = 0;
        if (!ReadFile(h, out.data() + done, want, &got, nullptr) || got == 0) {
            ok = false;
            break;
        }
        done += got;
    }
    CloseHandle(h);
    return ok;
}

bool WriteWholeFile(const std::wstring& path, const std::vector<uint8_t>& bytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t done = 0;
    bool ok = true;
    while (done < bytes.size()) {
        DWORD want = static_cast<DWORD>(std::min<size_t>(bytes.size() - done, 1u << 26));
        DWORD written = 0;
        if (!WriteFile(h, bytes.data() + done, want, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        done += written;
    }
    CloseHandle(h);
    return ok;
}

bool WriteFileWithOptionalBak(const std::wstring& path, const std::vector<uint8_t>& bytes,
                              bool makeBackup) {
    if (makeBackup && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES &&
        !CopyFileW(path.c_str(), (path + L".bak").c_str(), FALSE))
        return false;
    return WriteWholeFile(path, bytes);
}

std::unique_ptr<MemberSource> OpenMemberSource(const std::wstring& path, bool& isZip,
                                               std::wstring& err) {
    return OpenMemberSourceEx(path, isZip, err, "");
}

std::unique_ptr<MemberSource> OpenMemberSourceEx(const std::wstring& path, bool& isZip,
                                                 std::wstring& err,
                                                 const std::string& password) {
    DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        err = L"找不到文件或文件夹：" + path;
        return nullptr;
    }
    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        isZip = false;
        auto src = std::make_unique<FolderMemberSource>();
        src->Init(path);
        return src;
    }
    isZip = true;
    auto src = std::make_unique<ZipMemberSource>();
    src->password = password;
    if (!src->Init(path, err)) return nullptr;
    return src;
}

bool ReadAllMembers(MemberSource& src, std::vector<MemberItem>& out) {
    MemberItem item;
    while (src.Next(item)) {
        out.push_back(std::move(item));
        item = MemberItem{};
    }
    return src.error.empty();
}

bool WritePackageFile(const std::vector<MemberItem>& members,
                      const PackageTransform& transform,
                      const std::wstring& outPath, std::wstring& err) {
    mz_zip_archive zip{};
    if (!mz_zip_writer_init_heap(&zip, 0, 1u << 20)) {
        err = L"初始化 ZIP 写出失败";
        return false;
    }
    bool ok = true;
    auto addOne = [&](const MemberItem& m) {
        std::string name = WideToUtf8(m.name);
        if (name.empty()) return false;
        return mz_zip_writer_add_mem(&zip, name.c_str(), m.bytes.data(), m.bytes.size(),
                                     MZ_DEFAULT_COMPRESSION) != 0;
    };
    for (const auto& orig : members) {
        MemberItem m = orig;
        if (transform.apply && !transform.apply(m)) continue;
        if (!addOne(m)) { ok = false; break; }
    }
    if (ok) {
        for (const auto& a : transform.appends) {
            if (!addOne(a)) { ok = false; break; }
        }
    }
    void* buf = nullptr;
    size_t bufSize = 0;
    if (ok && !mz_zip_writer_finalize_heap_archive(&zip, &buf, &bufSize)) ok = false;
    mz_zip_writer_end(&zip);
    if (!ok) {
        if (buf) std::free(buf);
        err = L"写出新包失败（ZIP 写入错误）";
        return false;
    }
    std::vector<uint8_t> bytes(static_cast<const uint8_t*>(buf),
                               static_cast<const uint8_t*>(buf) + bufSize);
    std::free(buf);
    if (!WriteWholeFile(outPath, bytes)) {
        err = L"无法写入文件：" + outPath;
        return false;
    }
    return true;
}

bool RotateIntoPlace(const std::wstring& tmpPath, const std::wstring& targetPath,
                     std::wstring& err, bool makeBackup) {
    if (!makeBackup) {
        // 不备份：新包以替换方式直接换上原路径；失败时原包保持不动。
        if (!MoveFileExW(tmpPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            err = L"无法把新包换上原路径：" + targetPath;
            return false;
        }
        return true;
    }
    std::wstring bak = targetPath + L".bak";
    DeleteFileW(bak.c_str()); // 已有 .bak 直接覆盖
    bool hadTarget = GetFileAttributesW(targetPath.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (hadTarget && !MoveFileW(targetPath.c_str(), bak.c_str())) {
        err = L"无法备份原包为 .bak：" + targetPath;
        return false;
    }
    if (!MoveFileW(tmpPath.c_str(), targetPath.c_str())) {
        err = L"无法把新包换上原路径：" + targetPath;
        if (hadTarget) MoveFileW(bak.c_str(), targetPath.c_str()); // 尽量回滚
        return false;
    }
    return true;
}

bool ReplaceMemberInPackage(const std::wstring& pkgPath, const std::wstring& memberName,
                            const std::vector<uint8_t>& bytes, std::wstring& err,
                            bool makeBackup) {
    return ReplaceMemberInPackageEx(pkgPath, memberName, bytes, err, "", makeBackup);
}

bool ReplaceMemberInPackageEx(const std::wstring& pkgPath, const std::wstring& memberName,
                              const std::vector<uint8_t>& bytes, std::wstring& err,
                              const std::string& password, bool makeBackup) {
    bool isZip = false;
    auto src = OpenMemberSourceEx(pkgPath, isZip, err, password);
    if (!src || !isZip) {
        if (err.empty()) err = L"不是 ZIP/UVZ 包：" + pkgPath;
        return false;
    }
    std::vector<MemberItem> members;
    if (!ReadAllMembers(*src, members)) {
        err = src->error;
        return false;
    }
    std::wstring wantBase = MemberBaseName(memberName);
    bool exists = false;
    for (const auto& m : members)
        if (_wcsicmp(MemberBaseName(m.name).c_str(), wantBase.c_str()) == 0) {
            exists = true;
            break;
        }
    bool done = false;
    PackageTransform t;
    t.apply = [&](MemberItem& m) {
        if (!done && _wcsicmp(MemberBaseName(m.name).c_str(), wantBase.c_str()) == 0) {
            m.bytes = bytes;
            done = true;
        }
        return true;
    };
    if (!exists) {
        MemberItem add;
        add.name = memberName;
        add.originalName = memberName;
        add.bytes = bytes;
        t.appends.push_back(std::move(add));
    }
    std::wstring tmp = pkgPath + L".tmp";
    if (!WritePackageFile(members, t, tmp, err)) return false;
    if (!RotateIntoPlace(tmp, pkgPath, err, makeBackup)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}
