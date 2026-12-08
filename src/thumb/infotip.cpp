// 悬停书目信息实现（见 infotip.h）。
// 字段来自《dat 格式规格》§3.2 的 16 个键，只取悬停提示最有用的 6 个，
// 顺序固定（书名 → 作者 → 出版社 → 出版日期 → SS 号 → 页数）；
// 字段缺失跳过该行，绝不编造。
#include "infotip.h"

#include <vector>

#include "datcodec.h"
#include "zipread.h"

namespace {
// 单个字段值最长 60 字符（Explorer 悬停提示不宜太长），超长截断加 …。
std::wstring ShortValue(const std::wstring& v) {
    std::wstring s = v;
    // 去首尾空白（含 \r\n）。
    size_t b = s.find_first_not_of(L" \t\r\n");
    size_t e = s.find_last_not_of(L" \t\r\n");
    if (b == std::wstring::npos) return std::wstring();
    s = s.substr(b, e - b + 1);
    if (s.size() > 60) s = s.substr(0, 60) + L"\u2026";
    return s;
}
} // namespace

HRESULT BuildUvInfoTip(const std::wstring& filePath, std::wstring& outTip) {
    outTip.clear();
    if (filePath.empty()) return E_INVALIDARG;

    // 首选随机读（只读中央目录 + BookInfo.dat 条目，大包也不整包加载）；
    // 随机读失败时，回退整包读入（512 MB 上限）。
    std::vector<uint8_t> infoBytes;
    bool got = false;
    {
        FileZipSource src(filePath);
        std::vector<ZipMemberInfo> members;
        ZipMemberInfo info;
        std::vector<std::string> passwords = LoadThumbPasswords();
        if (src.Seekable() && OpenZipPackage(&src, members) &&
            FindBookInfoMember(members, info) &&
            ExtractMemberFromSource(&src, info, passwords, infoBytes) &&
            !infoBytes.empty())
            got = true;
    }
    if (!got) {
        std::vector<uint8_t> zipBytes;
        if (!ReadFileFully(filePath, zipBytes)) return E_FAIL;
        std::vector<ZipMemberInfo> members;
        if (!ListZipMembers(zipBytes.data(), zipBytes.size(), members)) return E_FAIL;
        ZipMemberInfo info;
        if (!FindBookInfoMember(members, info)) return E_FAIL;
        std::vector<std::string> passwords = LoadThumbPasswords();
        if (!ExtractMemberBytes(zipBytes.data(), zipBytes.size(), info, passwords,
                                infoBytes) ||
            infoBytes.empty())
            return E_FAIL;
    }

    BookInfoData book = ParseBookInfo(infoBytes.data(), infoBytes.size());
    // 解析不到任何键 → 下面 6 个字段全缺 → tip 为空 → E_FAIL。

    // 字段顺序固定；只取实际存在的字段。
    static const wchar_t* kFields[] = {L"书名", L"作者", L"出版社",
                                       L"出版日期", L"SS号", L"页数"};
    std::wstring tip;
    for (const wchar_t* key : kFields) {
        std::wstring v = ShortValue(book.Get(key));
        if (v.empty()) continue;
        if (!tip.empty()) tip += L"\r\n";
        tip += key;
        tip += L"\uFF1A"; // 全角冒号，与主程序书目显示风格一致
        tip += v;
    }
    if (tip.empty()) return E_FAIL;
    if (tip.size() > 800) tip = tip.substr(0, 800) + L"\u2026";
    outTip = tip;
    return S_OK;
}
