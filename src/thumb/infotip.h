#pragma once
// 悬停书目信息：从 UVZ 包读 BookInfo.dat，取关键字段拼成多行提示文本。
// 只读、不写盘、不联网、不弹界面；无 BookInfo.dat / 字段全缺返回 E_FAIL。
#include <string>

#include <windows.h>

// 生成悬停提示文本（每行「字段名：值」，\r\n 分隔；字段缺失跳过该行）。
HRESULT BuildUvInfoTip(const std::wstring& filePath, std::wstring& outTip);
