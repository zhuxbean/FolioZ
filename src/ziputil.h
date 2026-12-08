#pragma once
// ziputil：包成员的枚举、变换重打包与 .bak 轮换——体检/修复/BookInfo 编辑共用的
// 包机械层。来源可以是 ZIP/UVZ 包文件，也可以是 PDG 散页文件夹；成员统一以
// 「成员名（'/' 分隔的相对名）+ 字节」产出。写出一律先写临时文件再轮换，
// 绝不在原文件上原地改（修复纪律见一期详细设计）。
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct MemberItem {
    std::wstring name;         // 归一化成员名（'/' 分隔）
    std::wstring originalName; // 来源中的原始名（ZIP 原样；文件夹为文件名）
    std::vector<uint8_t> bytes;
};

class MemberSource {
public:
    virtual ~MemberSource() = default;
    // 取下一成员；返回 false 表示枚举结束（error 为空）或出错（error 非空）。
    virtual bool Next(MemberItem& item) = 0;
    std::wstring error;
};

// 打开来源：目录 -> 文件夹来源；文件 -> ZIP 包来源（整包读入内存，与 ZipBook 同口径）。
// ZIP 结构损坏（非 ZIP / 中央目录坏）返回 nullptr 并在 err 里说明。
std::unique_ptr<MemberSource> OpenMemberSource(const std::wstring& path, bool& isZip,
                                               std::wstring& err);
// 同上，但 ZIP 包为 ZipCrypto 加密包时用 password（窄字节串）解成员；
// 密码缺失/错误时 Next() 以明确 error 失败，不静默跳过。
std::unique_ptr<MemberSource> OpenMemberSourceEx(const std::wstring& path, bool& isZip,
                                                 std::wstring& err,
                                                 const std::string& password);

// 读取来源的全部成员（字节全量）。出错返回 false。
bool ReadAllMembers(MemberSource& src, std::vector<MemberItem>& out);

// 写包变换：apply 对每个成员调用，可改名/改字节，返回 false = 该成员不写入新包；
// appends 为末尾追加的新成员。
struct PackageTransform {
    std::function<bool(MemberItem&)> apply;
    std::vector<MemberItem> appends;
};

// 把 members 经 transform 写成新 ZIP 包到 outPath（直接写目标路径，不做轮换）。
bool WritePackageFile(const std::vector<MemberItem>& members,
                      const PackageTransform& transform,
                      const std::wstring& outPath, std::wstring& err);

// .bak 轮换：tmpPath（已写好的新包）换上 targetPath；makeBackup 时原
// targetPath 若存在先改名为 targetPath + L".bak"（已有的 .bak 覆盖），失败时
// 尽量恢复原状。makeBackup=false 时以 MoveFileEx 替换方式直接换上，不留
// .bak（失败时原包保持不动）——「从网络获取书签」写回专用（v1.6.5）。
bool RotateIntoPlace(const std::wstring& tmpPath, const std::wstring& targetPath,
                     std::wstring& err, bool makeBackup = true);

// 替换 ZIP 包内一个成员的字节（按基名不分大小写匹配；不存在则以 memberName 追加），
// 走临时文件 + 轮换（makeBackup 时留 .bak）。供 BookInfo 编辑器保存用。
bool ReplaceMemberInPackage(const std::wstring& pkgPath, const std::wstring& memberName,
                            const std::vector<uint8_t>& bytes, std::wstring& err,
                            bool makeBackup = true);
// 同上，但原包为加密包时先用 password 读出全部成员。注意：写出的新包为
// 未加密包（原加密包在 makeBackup 时保留为 .bak），调用方应把这一点告知用户。
bool ReplaceMemberInPackageEx(const std::wstring& pkgPath, const std::wstring& memberName,
                              const std::vector<uint8_t>& bytes, std::wstring& err,
                              const std::string& password, bool makeBackup = true);

// 写整个文件（创建/覆盖）。
bool WriteWholeFile(const std::wstring& path, const std::vector<uint8_t>& bytes);
// 整文件写（可选 .bak 备份）：makeBackup 且目标已存在时先复制为 +.bak，
// 备份失败即返回 false 不写（与 RotateIntoPlace 的包路径口径一致）；
// makeBackup=false 时直接覆盖、不留 .bak。
bool WriteFileWithOptionalBak(const std::wstring& path, const std::vector<uint8_t>& bytes,
                              bool makeBackup);
bool ReadWholeFileBytes(const std::wstring& path, std::vector<uint8_t>& out);
