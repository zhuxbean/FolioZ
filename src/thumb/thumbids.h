#pragma once
// 资源管理器集成（缩略图 + 悬停书目信息）共用的 CLSID 与注册键。
// 两个处理程序各一个 CLSID（2026-12-06 新生成，与任何已注册处理程序无冲突）。
// 改动此处即改动 DLL 注册与主程序开关的判定依据，三处（thumb.cpp /
// thumbreg.cpp / thumbtest.cpp）都以这里为准，不要在别处硬编码。
#include <windows.h>

// 缩略图处理程序（IThumbnailProvider）：.uvz → 封面。
static const GUID kClsidUvThumb = {
    0x127F78F0, 0x6F0F, 0x44F7,
    {0x8B, 0xCF, 0xA4, 0xEA, 0x92, 0x79, 0x25, 0x6D}};
// 悬停信息提示处理程序（IQueryInfo）：.uvz → BookInfo.dat 书目信息。
static const GUID kClsidUvInfoTip = {
    0x32819F29, 0xF3EC, 0x42E1,
    {0xA1, 0xF2, 0x1C, 0x75, 0x96, 0x15, 0x44, 0x8D}};

// Explorer 注册用的 ShellEx 键（固定 GUID，系统规定）：
// 缩略图 {E357FCCD-A995-4576-B01F-234630154E96}，信息提示
// {00021500-0000-0000-C000-000000000046}。注册位置一律
// HKCU\Software\Classes（per-user，无需管理员），只碰 .uvz，绝不碰 .pdf。
static const wchar_t kShellExThumbKey[] =
    L"Software\\Classes\\.uvz\\ShellEx\\{E357FCCD-A995-4576-B01F-234630154E96}";
static const wchar_t kShellExInfoTipKey[] =
    L"Software\\Classes\\.uvz\\ShellEx\\{00021500-0000-0000-C000-000000000046}";

// CLSID 字符串（带花括号，注册表值用这个形式）。
static const wchar_t kClsidUvThumbStr[] = L"{127F78F0-6F0F-44F7-8BCF-A4EA9279256D}";
static const wchar_t kClsidUvInfoTipStr[] = L"{32819F29-F3EC-42E1-A1F2-1C759615448D}";
