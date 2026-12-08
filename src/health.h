#pragma once
// Health：包体检与修复；缺页/重号/结构异常只报告。
// 修复一律生成新包，原包改名 .bak，绝不原地改。
#include <string>
#include <vector>

enum class IssueKind {
    ContentsMissing,  // 无 BookContents.dat（文件夹来源有 _bookcontents.dat 不算缺失）
    ContentsInvalid,  // 有 dat 但过短/解压失败/无条目
    InfoMissing,      // 无 BookInfo.dat
    InfoTitleEmpty,   // 有 BookInfo.dat 但书名为空
    BadPageName,      // 图像文件不合 8 段命名规则
    MissingPages,     // 段内序号不连续（只报告）
    DuplicatePages,   // 同段同号多份（只报告）
    IgnoredFile,      // 规则外文件（信息项，打开时被忽略）
    StructureError    // 非 ZIP / 中央目录损坏（只报告）
};

struct HealthIssue {
    IssueKind kind;
    std::wstring detail; // 证据文本（含具体文件名/页号）
    bool fixable = false;
    bool informational = false; // IgnoredFile 等信息项，不计入问题数
};

struct RenameProposal {
    std::wstring from; // 原成员基名
    std::wstring to;   // 建议目标基名（冲突时为推断出的目标，仅供展示）
    bool conflict = false; // 目标名已被占用，修复时跳过
};

struct HealthReport {
    bool sourceOk = false; // 来源可枚举（无结构级致命问题）
    bool isZip = false;
    std::vector<HealthIssue> issues;
    std::vector<RenameProposal> renames; // 与 BadPageName 一一对应的可推断项
    int pageCount = 0;                   // 合规页图总数
    bool HasFixable() const {
        for (const auto& i : issues)
            if (i.fixable) return true;
        return false;
    }
    int SeriousCount() const {
        int n = 0;
        for (const auto& i : issues)
            if (!i.informational) ++n;
        return n;
    }
};

// 对 path（UVZ/ZIP 包或 PDG 文件夹）做一次完整体检。
HealthReport RunHealthCheck(const std::wstring& path);
// 同上，但 ZIP 包为 ZipCrypto 加密包时用 password（窄字节串）读成员。
HealthReport RunHealthCheck(const std::wstring& path, const std::string& password);

struct RepairOptions {
    bool fixContents = true;
    bool fixInfo = true;
    bool fixRenames = true;
};

// 执行修复：ZIP 包轮换回原路径（原包留 .bak）；文件夹生成同级「文件夹名.uvz」，本身不动。
bool RepairSource(const std::wstring& path, const HealthReport& report,
                  const RepairOptions& opt, std::wstring& outResultPath,
                  std::wstring& err);
// 同上，加密包用 password 读成员（写出的修复包为未加密包，原包留 .bak）。
bool RepairSource(const std::wstring& path, const HealthReport& report,
                  const RepairOptions& opt, std::wstring& outResultPath,
                  std::wstring& err, const std::string& password);

// 以文件名/文件夹名推定书名（与 BookSource 的回退口径一致）。
std::wstring FallbackTitle(const std::wstring& path);
