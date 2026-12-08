#pragma once
// 封面缩略图渲染：从 UVZ 包（IStream）取出封面页图，WIC 解码，
// 按白底合成到 cx×cx 的 HBITMAP（与主程序左栏缩略图的白底规则一致）。
// 只读、不写盘、不联网、不弹界面；损坏/加密无密码/无封面都返回失败 HRESULT。
#include <windows.h>

#include <objidl.h> // IStream

// 渲染封面缩略图。*outBmp 成功时为调用方所有的 HBITMAP（DeleteObject 释放）。
HRESULT RenderCoverThumbnail(IStream* stream, UINT cx, HBITMAP* outBmp);
