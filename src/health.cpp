#include "health.h"

#include <windows.h>

#include <algorithm>
#include <map>
#include <set>

#include "booksource.h"
#include "datcodec.h"
#include "ziputil.h"

namespace {

std::wstring ToLower(std::wstring s) {
    for (auto& c : s) c = towlower(c);
    return s;
}

std::wstring Trim(const std::wstring& s) {
    size_t b = s.find_first_not_of(L" \t\r\n");
    if (b == std::wstring::npos) return L"";
    size_t e = s.find_last_not_of(L" \t\r\n");
    return s.substr(b, e - b + 1);
}

// 基名拆主名/扩展名（扩展名含 '.'，小写）。
void SplitExt(const std::wstring& base, std::wstring& stem, std::wstring& extLower) {
    size_t dot = base.rfind(L'.');
    if (dot == std::wstring::npos || dot == 0) {
        stem = base;
        extLower.clear();
        return;
    }
    stem = base.substr(0, dot);
    extLower = ToLower(base.substr(dot));
}

bool IsImageExt(const std::wstring& extLower) {
    static const wchar_t* kExts[] = {L".pdg", L".jpg", L".jpeg", L".png", L".tif",
                                     L".tiff", L".bmp", L".gif", L".webp"};
    for (const wchar_t* e : kExts)
        if (extLower == e) return true;
    return false;
}

const wchar_t* SegLabel(SegKind s) {
    switch (s) {
        case SegKind::Cov: return L"封面";
        case SegKind::Bok: return L"书名页";
        case SegKind::Leg: return L"版权页";
        case SegKind::Fow: return L"前言";
        case SegKind::Toc: return L"目录页";
        case SegKind::Body: return L"正文";
        case SegKind::Att: return L"附属页";
        case SegKind::Bac: return L"封底页";
    }
    return L"";
}

const wchar_t* SegPrefix(SegKind s) {
    switch (s) {
        case SegKind::Cov: return L"cov";
        case SegKind::Bok: return L"bok";
        case SegKind::Leg: return L"leg";
        case SegKind::Fow: return L"fow";
        case SegKind::Att: return L"att";
        case SegKind::Bac: return L"bac";
        default: return L"";
    }
}

// 按规则拼一个段内页名（不含扩展名）。
std::wstring FormatStem(SegKind seg, int num) {
    wchar_t buf[32];
    if (seg == SegKind::Body) {
        swprintf_s(buf, L"%06d", num);
    } else if (seg == SegKind::Toc) {
        swprintf_s(buf, L"!%05d", num);
    } else {
        swprintf_s(buf, L"%s%03d", SegPrefix(seg), num);
    }
    return buf;
}

struct SeqItem {
    SegKind seg;
    int num;
    std::wstring base; // 基名
};

// 与 BookSource 装配相同的分桶排序（段序 + 段内号）。
std::vector<SeqItem> BuildSequence(const std::vector<std::wstring>& baseNames) {
    std::vector<SeqItem> buckets[8];
    for (const auto& base : baseNames) {
        SegKind seg;
        int num = 0;
        if (ClassifyPageName(base, seg, num))
            buckets[static_cast<int>(seg)].push_back({seg, num, base});
    }
    std::vector<SeqItem> out;
    for (int s = 0; s < 8; ++s) {
        auto& b = buckets[s];
        std::stable_sort(b.begin(), b.end(),
                         [](const SeqItem& a, const SeqItem& c) { return a.num < c.num; });
        out.insert(out.end(), b.begin(), b.end());
    }
    return out;
}

// 平铺目录：与 BookSource 无 dat 回退同口径（标题 = 主名，正文页码直指正文号）。
std::vector<TocEntry> FlatToc(const std::vector<SeqItem>& seq) {
    std::vector<TocEntry> toc;
    for (const auto& it : seq) {
        TocEntry e;
        size_t dot = it.base.rfind(L'.');
        e.title = dot == std::wstring::npos ? it.base : it.base.substr(0, dot);
        e.depth = 1;
        e.page = it.seg == SegKind::Body ? it.num : 0;
        e.field5 = 5;
        toc.push_back(std::move(e));
    }
    return toc;
}

// 从主名里抽出连续数字段的值（无数字返回 -1）。
int TrailingOrAnyNumber(const std::wstring& stem, bool trailingOnly) {
    std::wstring digits;
    if (trailingOnly) {
        size_t i = stem.size();
        while (i > 0 && stem[i - 1] >= L'0' && stem[i - 1] <= L'9') --i;
        digits = stem.substr(i);
    } else {
        for (wchar_t c : stem)
            if (c >= L'0' && c <= L'9') digits += c;
    }
    if (digits.empty() || digits.size() > 9) return -1;
    return std::stoi(digits);
}

// 重命名推断：给定不合规主名，推断目标 (段, 号)；号为 -1 表示「该段顺延」。
// 无法推断返回 false。
bool InferRename(const std::wstring& stemRaw, SegKind& seg, int& num) {
    std::wstring stem = ToLower(stemRaw);
    if (!stem.empty() && stem[0] == L'!') {
        int v = TrailingOrAnyNumber(stem, false);
        if (v < 0) return false;
        seg = SegKind::Toc;
        num = v;
        return true;
    }
    static const struct {
        const wchar_t* p;
        SegKind s;
    } kSegs[] = {{L"cov", SegKind::Cov}, {L"bok", SegKind::Bok}, {L"leg", SegKind::Leg},
                 {L"fow", SegKind::Fow}, {L"att", SegKind::Att}, {L"bac", SegKind::Bac}};
    for (const auto& ks : kSegs) {
        size_t plen = wcslen(ks.p);
        if (stem.compare(0, plen, ks.p) == 0) {
            seg = ks.s;
            num = TrailingOrAnyNumber(stem.substr(plen), false); // 可为 -1（顺延）
            return true;
        }
    }
    bool allDigits = !stem.empty();
    for (wchar_t c : stem)
        if (c < L'0' || c > L'9') allDigits = false;
    if (allDigits) {
        if (stem.size() > 6) return false; // 超长纯数字，号义不明
        seg = SegKind::Body;
        num = std::stoi(stem);
        return true;
    }
    int v = TrailingOrAnyNumber(stem, true);
    if (v < 0) return false;
    seg = SegKind::Body; // page3 / scan0012 一类：按正文处理，预览里明示
    num = v;
    return true;
}

std::wstring JoinNames(const std::vector<std::wstring>& names, const wchar_t* sep) {
    std::wstring out;
    for (size_t i = 0; i < names.size(); ++i) {
        if (i) out += sep;
        out += names[i];
    }
    return out;
}

} // namespace

std::wstring FallbackTitle(const std::wstring& path) {
    std::wstring trimmed = path;
    while (trimmed.size() > 1 && (trimmed.back() == L'\\' || trimmed.back() == L'/'))
        trimmed.pop_back();
    std::wstring base = MemberBaseName(trimmed);
    if (base.empty()) return path;
    DWORD attr = GetFileAttributesW(path.c_str());
    bool isDir = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
    if (!isDir) {
        size_t dot = base.rfind(L'.');
        if (dot != std::wstring::npos && dot > 0) base = base.substr(0, dot);
    }
    return base;
}

HealthReport RunHealthCheck(const std::wstring& path) {
    return RunHealthCheck(path, "");
}

HealthReport RunHealthCheck(const std::wstring& path, const std::string& password) {
    HealthReport rep;
    bool isZip = false;
    std::wstring err;
    auto src = OpenMemberSourceEx(path, isZip, err, password);
    rep.isZip = isZip;
    if (!src) {
        rep.issues.push_back({IssueKind::StructureError, L"包结构异常：" + err, false, false});
        return rep;
    }
    std::vector<MemberItem> members;
    if (!ReadAllMembers(*src, members)) {
        rep.issues.push_back({IssueKind::StructureError,
                              L"包结构异常：读取成员失败：" + src->error, false, false});
        return rep;
    }
    rep.sourceOk = true;

    const MemberItem* contents = nullptr;
    const MemberItem* contentsAlt = nullptr;
    const MemberItem* info = nullptr;
    std::map<std::pair<int, int>, std::vector<std::wstring>> bySegNum; // (段,号) -> 基名列表
    std::vector<std::wstring> conformingBases;
    struct BadName {
        const MemberItem* item;
        std::wstring stem, extOrig, extLower;
    };
    std::vector<BadName> badNames;

    for (const auto& m : members) {
        std::wstring base = MemberBaseName(m.name);
        SegKind seg;
        int num = 0;
        if (ClassifyPageName(base, seg, num)) {
            bySegNum[{static_cast<int>(seg), num}].push_back(base);
            conformingBases.push_back(base);
            continue;
        }
        switch (ClassifyDatName(base)) {
            case DatNameKind::Contents: if (!contents) contents = &m; continue;
            case DatNameKind::ContentsAlt: if (!contentsAlt) contentsAlt = &m; continue;
            case DatNameKind::Info: if (!info) info = &m; continue;
            default: break;
        }
        std::wstring stem, extLower;
        SplitExt(base, stem, extLower);
        if (IsImageExt(extLower)) {
            std::wstring extOrig;
            size_t dot = base.rfind(L'.');
            extOrig = dot == std::wstring::npos ? L"" : base.substr(dot);
            badNames.push_back({&m, stem, extOrig, extLower});
        } else {
            rep.issues.push_back({IssueKind::IgnoredFile,
                                  L"规则外文件（打开时忽略）：" + base, false, true});
        }
    }
    rep.pageCount = static_cast<int>(conformingBases.size());

    // ---------- BookContents.dat ----------
    auto checkContentsBytes = [&](const MemberItem* item, const wchar_t* label) {
        BookContentsResult r;
        ContentsDiag d = DiagnoseBookContents(item->bytes.data(), item->bytes.size(), r);
        if (d == ContentsDiag::TooShort)
            rep.issues.push_back({IssueKind::ContentsInvalid,
                                  std::wstring(label) + L" 过短（" +
                                      std::to_wstring(item->bytes.size()) +
                                      L" 字节，不足 40 字节头＋zlib 流）",
                                  true, false});
        else if (d == ContentsDiag::ZlibFail)
            rep.issues.push_back({IssueKind::ContentsInvalid,
                                  std::wstring(label) + L" 的 zlib 流解压失败（数据损坏）",
                                  true, false});
        else if (d == ContentsDiag::Empty)
            rep.issues.push_back({IssueKind::ContentsInvalid,
                                  std::wstring(label) + L" 解压成功但没有任何目录条目",
                                  true, false});
    };
    if (contents) {
        checkContentsBytes(contents, L"BookContents.dat");
    } else if (contentsAlt && !isZip) {
        checkContentsBytes(contentsAlt, L"_bookcontents.dat"); // 文件夹侧命名合法
    } else if (contentsAlt && isZip) {
        rep.issues.push_back({IssueKind::ContentsMissing,
                              L"包内只有 _bookcontents.dat（文件夹侧命名），阅读器在包内只认 "
                              L"BookContents.dat",
                              true, false});
    } else {
        rep.issues.push_back({IssueKind::ContentsMissing,
                              L"包内无 BookContents.dat，目录只能按页序平铺生成", true, false});
    }

    // ---------- BookInfo.dat ----------
    if (!info) {
        rep.issues.push_back({IssueKind::InfoMissing, L"包内无 BookInfo.dat", true, false});
    } else {
        BookInfoData data = ParseBookInfo(info->bytes.data(), info->bytes.size());
        if (Trim(data.Get(L"书名")).empty())
            rep.issues.push_back({IssueKind::InfoTitleEmpty,
                                  L"BookInfo.dat 存在但「书名」为空", true, false});
    }

    // ---------- 命名不合规 + 重命名推断 ----------
    std::set<std::pair<int, int>> used;
    for (const auto& kv : bySegNum) used.insert(kv.first);
    std::map<int, int> segMax;
    for (const auto& kv : bySegNum)
        segMax[kv.first.first] = std::max(segMax[kv.first.first], kv.first.second);
    std::set<std::wstring> usedBaseLower;
    for (const auto& b : conformingBases) usedBaseLower.insert(ToLower(b));

    for (const auto& bad : badNames) {
        std::wstring base = MemberBaseName(bad.item->name);
        SegKind seg;
        int num = -1;
        if (!InferRename(bad.stem, seg, num)) {
            rep.issues.push_back({IssueKind::BadPageName,
                                  L"页图命名不合规：" + base + L"（无法推断目标名，仅报告）",
                                  false, false});
            continue;
        }
        if (num < 0) num = segMax[static_cast<int>(seg)] + 1; // 顺延
        std::wstring target = FormatStem(seg, num) + bad.extOrig;
        bool conflict = used.count({static_cast<int>(seg), num}) > 0 ||
                        usedBaseLower.count(ToLower(target)) > 0;
        rep.renames.push_back({base, target, conflict});
        used.insert({static_cast<int>(seg), num});
        usedBaseLower.insert(ToLower(target));
        segMax[static_cast<int>(seg)] = std::max(segMax[static_cast<int>(seg)], num);
        HealthIssue issue{IssueKind::BadPageName,
                          L"页图命名不合规：" + base + L" → 建议改名为 " + target +
                              (conflict ? L"（目标名已被占用，修复时跳过）" : L""),
                          !conflict, false};
        rep.issues.push_back(std::move(issue));
    }

    // ---------- 重号 ----------
    for (const auto& kv : bySegNum) {
        if (kv.second.size() > 1) {
            SegKind seg = static_cast<SegKind>(kv.first.first);
            rep.issues.push_back({IssueKind::DuplicatePages,
                                  std::wstring(SegLabel(seg)) + L"重号 " +
                                      FormatStem(seg, kv.first.second) + L"：共 " +
                                      std::to_wstring(kv.second.size()) + L" 份（" +
                                      JoinNames(kv.second, L"、") + L"）",
                                  false, false});
        }
    }

    // ---------- 缺页 ----------
    {
        std::map<int, std::vector<int>> numsBySeg;
        for (const auto& kv : bySegNum) numsBySeg[kv.first.first].push_back(kv.first.second);
        for (auto& kv : numsBySeg) {
            SegKind seg = static_cast<SegKind>(kv.first);
            auto& nums = kv.second;
            std::sort(nums.begin(), nums.end());
            int lo = seg == SegKind::Body ? nums.front() : 1;
            int hi = nums.back();
            std::vector<std::wstring> missing;
            size_t idx = 0;
            for (int n = lo; n <= hi; ++n) {
                while (idx < nums.size() && nums[idx] < n) ++idx;
                if (idx >= nums.size() || nums[idx] != n)
                    missing.push_back(FormatStem(seg, n));
            }
            if (!missing.empty())
                rep.issues.push_back({IssueKind::MissingPages,
                                      std::wstring(SegLabel(seg)) + L"缺页：" +
                                          JoinNames(missing, L"、"),
                                      false, false});
        }
    }

    return rep;
}

bool RepairSource(const std::wstring& path, const HealthReport& report,
                  const RepairOptions& opt, std::wstring& outResultPath,
                  std::wstring& err) {
    return RepairSource(path, report, opt, outResultPath, err, "");
}

bool RepairSource(const std::wstring& path, const HealthReport& report,
                  const RepairOptions& opt, std::wstring& outResultPath,
                  std::wstring& err, const std::string& password) {
    bool isZip = false;
    auto src = OpenMemberSourceEx(path, isZip, err, password);
    if (!src) return false;
    std::vector<MemberItem> members;
    if (!ReadAllMembers(*src, members)) {
        err = src->error;
        return false;
    }

    // 定位 dat 成员
    const MemberItem* contents = nullptr;
    const MemberItem* contentsAlt = nullptr;
    const MemberItem* info = nullptr;
    for (const auto& m : members) {
        switch (ClassifyDatName(MemberBaseName(m.name))) {
            case DatNameKind::Contents: if (!contents) contents = &m; break;
            case DatNameKind::ContentsAlt: if (!contentsAlt) contentsAlt = &m; break;
            case DatNameKind::Info: if (!info) info = &m; break;
            default: break;
        }
    }

    // 重命名映射：原成员名 -> 新成员名（保留目录前缀，只换基名）
    std::map<std::wstring, std::wstring> renameByName;
    if (opt.fixRenames) {
        for (const auto& rp : report.renames) {
            if (rp.conflict) continue;
            for (const auto& m : members) {
                if (MemberBaseName(m.name) == rp.from) {
                    std::wstring dirPart;
                    size_t slash = m.name.find_last_of(L'/');
                    if (slash != std::wstring::npos) dirPart = m.name.substr(0, slash + 1);
                    renameByName[m.name] = dirPart + rp.to;
                }
            }
        }
    }

    // 修复后的页序列（改名生效后的基名集合）
    std::vector<std::wstring> finalBases;
    for (const auto& m : members) {
        auto it = renameByName.find(m.name);
        finalBases.push_back(MemberBaseName(it == renameByName.end() ? m.name : it->second));
    }
    std::vector<SeqItem> seq = BuildSequence(finalBases);

    // ---- 目录修复内容 ----
    bool needContents = false;
    if (opt.fixContents) {
        if (!contents && !(contentsAlt && !isZip)) needContents = true;
        // 文件夹来源修复产物是包：只有 _bookcontents.dat 时也要转成包内名 BookContents.dat
        if (!isZip && !contents && contentsAlt) needContents = true;
        if (contents) {
            BookContentsResult r;
            if (DiagnoseBookContents(contents->bytes.data(), contents->bytes.size(), r) !=
                ContentsDiag::Ok)
                needContents = true;
        }
    }
    std::vector<uint8_t> newContentsBytes;
    if (needContents) {
        std::vector<TocEntry> entries;
        // 优先保留可解析的既有条目（_bookcontents.dat 转换 / 原 dat 尚有条目时）
        const MemberItem* salvage = nullptr;
        if (contentsAlt) salvage = contentsAlt;
        else if (contents) salvage = contents;
        if (salvage) {
            BookContentsResult r;
            if (DiagnoseBookContents(salvage->bytes.data(), salvage->bytes.size(), r) ==
                    ContentsDiag::Ok &&
                !r.entries.empty())
                entries = r.entries;
        }
        if (entries.empty()) entries = FlatToc(seq);
        newContentsBytes = WriteBookContents(entries);
        if (newContentsBytes.empty()) {
            err = L"生成 BookContents.dat 失败";
            return false;
        }
    }

    // ---- 书目修复内容 ----
    bool needInfo = false;
    if (opt.fixInfo) {
        if (!info) {
            needInfo = true;
        } else {
            BookInfoData d = ParseBookInfo(info->bytes.data(), info->bytes.size());
            if (Trim(d.Get(L"书名")).empty()) needInfo = true;
        }
    }
    std::vector<uint8_t> newInfoBytes;
    if (needInfo) {
        BookInfoData data;
        if (info) data = ParseBookInfo(info->bytes.data(), info->bytes.size());
        std::wstring title = FallbackTitle(path);
        bool hasTitleKey = false;
        for (auto& p : data.kv) {
            if (p.first == L"书名") {
                if (Trim(p.second).empty()) p.second = title;
                hasTitleKey = true;
            }
        }
        if (!hasTitleKey)
            data.kv.insert(data.kv.begin(), {L"书名", title});
        if (!info) data.kv.push_back({L"页数", std::to_wstring(seq.size())});
        newInfoBytes = WriteBookInfo(data);
    }

    // ---- 组装变换 ----
    const std::wstring contentsOrigName = contents ? contents->name : L"";
    const std::wstring infoOrigName = info ? info->name : L"";
    PackageTransform t;
    t.apply = [&](MemberItem& m) {
        auto it = renameByName.find(m.name);
        if (it != renameByName.end()) m.name = it->second;
        if (needContents && !contentsOrigName.empty() && m.originalName == contentsOrigName)
            m.bytes = newContentsBytes;
        if (needInfo && !infoOrigName.empty() && m.originalName == infoOrigName)
            m.bytes = newInfoBytes;
        return true;
    };
    if (needContents && contentsOrigName.empty()) {
        MemberItem add;
        add.name = add.originalName = L"BookContents.dat";
        add.bytes = newContentsBytes;
        t.appends.push_back(std::move(add));
    }
    if (needInfo && infoOrigName.empty()) {
        MemberItem add;
        add.name = add.originalName = L"BookInfo.dat";
        add.bytes = newInfoBytes;
        t.appends.push_back(std::move(add));
    }

    if (isZip) {
        std::wstring tmp = path + L".tmp";
        if (!WritePackageFile(members, t, tmp, err)) return false;
        if (!RotateIntoPlace(tmp, path, err)) {
            DeleteFileW(tmp.c_str());
            return false;
        }
        outResultPath = path;
        return true;
    }
    // 文件夹来源：生成新包，文件夹本身不动
    std::wstring out = outResultPath;
    if (out.empty()) {
        std::wstring trimmed = path;
        while (trimmed.size() > 1 && (trimmed.back() == L'\\' || trimmed.back() == L'/'))
            trimmed.pop_back();
        out = trimmed + L".uvz";
    }
    if (!WritePackageFile(members, t, out, err)) return false;
    outResultPath = out;
    return true;
}
