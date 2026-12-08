#pragma once
// ziputil：包成员枚举、变换重打包与 .bak 轮换；来源为 ZIP/UVZ 包或 PDG 文件夹，写出一律先写临时文件再轮换。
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

// 打开来源：目录 -> 文件夹，文件 -> ZIP 包（整包读入内存）；结构损坏返回 nullptr 并填 err。
std::unique_ptr<MemberSource> OpenMemberSource(const std::wstring& path, bool& isZip,
                                               std::wstring& err);
// 同上，加密包用 password 解成员；密码缺失/错误时 Next() 明确报错。
std::unique_ptr<MemberSource> OpenMemberSourceEx(const std::wstring& path, bool& isZip,
                                                 std::wstring& err,
                                                 const std::string& password);

// 读取来源的全部成员（字节全量）。出错返回 false。
bool ReadAllMembers(MemberSource& src, std::vector<MemberItem>& out);

// 写包变换：apply 可改名/改字节，返回 false = 不写入新包；appends 为末尾追加。
struct PackageTransform {
    std::function<bool(MemberItem&)> apply;
    std::vector<MemberItem> appends;
};

// 把 members 经 transform 写成新 ZIP 包到 outPath（直接写目标路径，不做轮换）。
bool WritePackageFile(const std::vector<MemberItem>& members,
                      const PackageTransform& transform,
                      const std::wstring& outPath, std::wstring& err);

// .bak 轮换：新包换上 targetPath，makeBackup 时原文件先改名 .bak，失败尽量恢复；makeBackup=false 直接替换、不留 .bak。
bool RotateIntoPlace(const std::wstring& tmpPath, const std::wstring& targetPath,
                     std::wstring& err, bool makeBackup = true);

// 替换包内一个成员（基名不分大小写匹配，不存在则追加），走临时文件 + 轮换。
bool ReplaceMemberInPackage(const std::wstring& pkgPath, const std::wstring& memberName,
                            const std::vector<uint8_t>& bytes, std::wstring& err,
                            bool makeBackup = true);
// 同上，加密包先用 password 读出；写出的新包为未加密包，调用方应告知用户。
bool ReplaceMemberInPackageEx(const std::wstring& pkgPath, const std::wstring& memberName,
                              const std::vector<uint8_t>& bytes, std::wstring& err,
                              const std::string& password, bool makeBackup = true);

// 写整个文件（创建/覆盖）。
bool WriteWholeFile(const std::wstring& path, const std::vector<uint8_t>& bytes);
// 整文件写（可选 .bak）：备份失败即返回 false 不写；makeBackup=false 直接覆盖。
bool WriteFileWithOptionalBak(const std::wstring& path, const std::vector<uint8_t>& bytes,
                              bool makeBackup);
bool ReadWholeFileBytes(const std::wstring& path, std::vector<uint8_t>& out);
