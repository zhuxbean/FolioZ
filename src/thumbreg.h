#pragma once
// 资源管理器集成开关（缩略图 + 悬停书目信息，共用一个开关）：
// 注册/注销 FolioZThumb.dll 的两个处理程序（HKCU per-user，无需管理员），
// 并通知 Explorer 刷新关联。DLL 与主程序同目录。
// 注册/注销走 DLL 的 DllRegisterServer / DllUnregisterServer（进程内
// LoadLibrary 调用，不起 regsvr32，不闪控制台）。
#include <string>

bool ExplorerShellAvailable(); // FolioZThumb.dll 是否在程序目录
bool ExplorerShellEnabled();   // 当前注册状态（缩略图键指向本程序 CLSID）
bool SetExplorerShellEnabled(bool enable, std::wstring& err);
