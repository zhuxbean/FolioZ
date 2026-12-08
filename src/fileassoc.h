#pragma once
// 文件关联（仅 .uvz，不碰 .pdf / .zip / .tiff）：
// 把 .uvz 的 ProgID 登记为 FolioZ.uvz，双击用 FolioZ 打开。
// HKCU per-user 注册，无需管理员；原 ProgID 先备份、取消关联时原样恢复。
// 注意：Win10/11 的 UserChoice 哈希由系统管理，本文件不写
// Explorer\FileExts\.uvz\UserChoice——首次双击仍可能弹一次“选择应用”，
// 用户选 FolioZ 后即固定（详见 docs/资源管理器集成.md）。
#include <string>

// FolioZ.uvz 的 ProgID（全仓库唯一来源，注册/注销/测试共用）。
extern const wchar_t* kFileAssocProgId;

bool FileAssocEnabled(); // 当前 .uvz 是否指向 FolioZ.uvz
bool SetFileAssocEnabled(bool enable, std::wstring& err);
