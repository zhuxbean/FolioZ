#pragma once
// 文件关联：仅 .uvz 登记为 FolioZ.uvz（HKCU，无需管理员）；原 ProgID 备份、取消时恢复。
// 不写 UserChoice（系统哈希管理），首次双击可能需选一次 FolioZ。
#include <string>

// FolioZ.uvz 的 ProgID（注册/注销/测试共用）。
extern const wchar_t* kFileAssocProgId;

bool FileAssocEnabled(); // 当前 .uvz 是否指向 FolioZ.uvz
bool SetFileAssocEnabled(bool enable, std::wstring& err);
