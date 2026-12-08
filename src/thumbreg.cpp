// 资源管理器集成开关实现（见 thumbreg.h）。
#include "thumbreg.h"

#include <windows.h>

#include <shlobj.h>

#include "thumb/thumbids.h"

namespace {
std::wstring DllFilePath() {
    wchar_t path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return std::wstring();
    std::wstring dir(path, n);
    size_t p = dir.find_last_of(L"\\/");
    if (p != std::wstring::npos) dir.resize(p);
    return dir + L"\\FolioZThumb.dll";
}

std::wstring HresultText(HRESULT hr) {
    wchar_t buf[64];
    swprintf_s(buf, L"HRESULT 0x%08X", static_cast<unsigned>(hr));
    return buf;
}
} // namespace

bool ExplorerShellAvailable() {
    std::wstring dll = DllFilePath();
    if (dll.empty()) return false;
    return GetFileAttributesW(dll.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool ExplorerShellEnabled() {
    wchar_t buf[128];
    DWORD cb = sizeof(buf);
    LONG r = RegGetValueW(HKEY_CURRENT_USER, kShellExThumbKey, nullptr,
                          RRF_RT_REG_SZ, nullptr, buf, &cb);
    if (r != ERROR_SUCCESS || cb == 0) return false;
    size_t len = cb / sizeof(wchar_t);
    if (len > 0 && buf[len - 1] == L'\0') --len; // RegGetValue 的 cb 含结尾 \0
    return std::wstring(buf, len) == std::wstring(kClsidUvThumbStr);
}

bool SetExplorerShellEnabled(bool enable, std::wstring& err) {
    err.clear();
    std::wstring dll = DllFilePath();
    if (dll.empty() || GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        err = L"找不到 FolioZThumb.dll（应与主程序在同一目录）";
        return false;
    }
    HMODULE h = LoadLibraryW(dll.c_str());
    if (!h) {
        err = L"无法加载 FolioZThumb.dll";
        return false;
    }
    using DllRegFn = HRESULT(STDAPICALLTYPE*)();
    auto fn = reinterpret_cast<DllRegFn>(
        GetProcAddress(h, enable ? "DllRegisterServer" : "DllUnregisterServer"));
    if (!fn) {
        err = L"FolioZThumb.dll 缺少注册导出函数";
        FreeLibrary(h);
        return false;
    }
    HRESULT hr = fn();
    FreeLibrary(h);
    if (FAILED(hr)) {
        err = enable ? L"注册资源管理器集成失败（" + HresultText(hr) + L"）"
                     : L"注销资源管理器集成失败（" + HresultText(hr) + L"）";
        return false;
    }
    // 通知 Explorer 刷新文件关联与缩略图缓存。
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return true;
}
