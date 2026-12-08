// 文件关联实现（见 fileassoc.h）：HKCU per-user 注册，仅 .uvz。
#include "fileassoc.h"

#include <windows.h>

#include <shlobj.h>

const wchar_t* kFileAssocProgId = L"FolioZ.uvz";

namespace {
// ProgID 友好名（资源管理器“打开方式”列表与类型列显示用）。
const wchar_t* kProgIdDisplay = L"FolioZ UVZ 图书";
// .uvz 原 ProgID 的备份位置：记在自家 ProgID 键下，注销时取回；
// 旧值为空/无键时不写该值，注销时直接删 .uvz 的默认值。
const wchar_t* kPrevDefaultValue = L"PrevDefault";

std::wstring ExePath() {
    wchar_t path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return std::wstring();
    return std::wstring(path, n);
}

std::wstring ExeDirQuoted() { return L"\"" + ExePath() + L"\""; }

bool RegSetString(HKEY root, const std::wstring& subKey, const wchar_t* valueName,
                  const std::wstring& value) {
    HKEY h = nullptr;
    if (RegCreateKeyExW(root, subKey.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &h,
                        nullptr) != ERROR_SUCCESS)
        return false;
    LONG r = RegSetValueExW(h, valueName, 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(value.c_str()),
                            static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(h);
    return r == ERROR_SUCCESS;
}

// 读字符串值：无键/无值/空串都返回 false（调用方按“无旧值”处理）。
bool RegGetString(HKEY root, const std::wstring& subKey, const wchar_t* valueName,
                  std::wstring& out) {
    wchar_t buf[1024];
    DWORD cb = sizeof(buf);
    LONG r = RegGetValueW(root, subKey.c_str(), valueName, RRF_RT_REG_SZ, nullptr, buf, &cb);
    if (r != ERROR_SUCCESS || cb == 0) return false;
    size_t len = cb / sizeof(wchar_t);
    if (len > 0 && buf[len - 1] == L'\0') --len; // RegGetValue 的 cb 含结尾 \0
    if (len == 0) return false;
    out.assign(buf, len);
    return true;
}

bool RegDeleteValue(HKEY root, const std::wstring& subKey, const wchar_t* valueName) {
    HKEY h = nullptr;
    if (RegOpenKeyExW(root, subKey.c_str(), 0, KEY_SET_VALUE, &h) != ERROR_SUCCESS)
        return false; // 键都不存在 = 值已不在，算成功
    LONG r = RegDeleteValueW(h, valueName);
    RegCloseKey(h);
    return r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND;
}

void NotifyAssocChanged() {
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}
} // namespace

bool FileAssocEnabled() {
    std::wstring cur;
    if (!RegGetString(HKEY_CURRENT_USER, L"Software\\Classes\\.uvz", nullptr, cur))
        return false;
    return cur == std::wstring(kFileAssocProgId);
}

bool SetFileAssocEnabled(bool enable, std::wstring& err) {
    err.clear();
    std::wstring exe = ExePath();
    if (exe.empty()) {
        err = L"无法取得程序自身路径";
        return false;
    }
    if (enable) {
        // 先读 .uvz 当前指向：已是本程序则只补写 ProgID 键（幂等）；否则备份旧值。
        std::wstring oldProg;
        bool hasOld = RegGetString(HKEY_CURRENT_USER, L"Software\\Classes\\.uvz", nullptr,
                                   oldProg);
        bool alreadyOurs = hasOld && oldProg == std::wstring(kFileAssocProgId);
        std::wstring icon = ExeDirQuoted() + L",0";
        std::wstring cmd = ExeDirQuoted() + L" \"%1\"";
        bool ok = true;
        ok &= RegSetString(HKEY_CURRENT_USER,
                           std::wstring(L"Software\\Classes\\") + kFileAssocProgId, nullptr,
                           kProgIdDisplay);
        ok &= RegSetString(HKEY_CURRENT_USER,
                           std::wstring(L"Software\\Classes\\") + kFileAssocProgId +
                               L"\\DefaultIcon",
                           nullptr, icon);
        ok &= RegSetString(HKEY_CURRENT_USER,
                           std::wstring(L"Software\\Classes\\") + kFileAssocProgId +
                               L"\\shell\\open",
                           nullptr, L"打开");
        ok &= RegSetString(HKEY_CURRENT_USER,
                           std::wstring(L"Software\\Classes\\") + kFileAssocProgId +
                               L"\\shell\\open\\command",
                           nullptr, cmd);
        if (!ok) {
            err = L"写入文件关联注册表失败";
            return false;
        }
        if (!alreadyOurs) {
            // 备份旧指向（旧值为空/无键时不留备份值，注销时直接删默认值）。
            if (hasOld)
                RegSetString(HKEY_CURRENT_USER,
                             std::wstring(L"Software\\Classes\\") + kFileAssocProgId,
                             kPrevDefaultValue, oldProg);
            else
                RegDeleteValue(HKEY_CURRENT_USER,
                               std::wstring(L"Software\\Classes\\") + kFileAssocProgId,
                               kPrevDefaultValue);
            if (!RegSetString(HKEY_CURRENT_USER, L"Software\\Classes\\.uvz", nullptr,
                              kFileAssocProgId)) {
                err = L"写入 .uvz 关联失败";
                return false;
            }
        }
    } else {
        // 取消关联：先取回备份的旧指向，再删自家 ProgID 树。
        std::wstring prev;
        bool hasPrev = RegGetString(HKEY_CURRENT_USER,
                                    std::wstring(L"Software\\Classes\\") + kFileAssocProgId,
                                    kPrevDefaultValue, prev);
        // 只有当前确实指向本程序时才动 .uvz（用户中途手动改了别家就不替他擦）。
        if (FileAssocEnabled()) {
            if (hasPrev) {
                RegSetString(HKEY_CURRENT_USER, L"Software\\Classes\\.uvz", nullptr, prev);
            } else {
                RegDeleteValue(HKEY_CURRENT_USER, L"Software\\Classes\\.uvz", nullptr);
            }
        }
        RegDeleteTreeW(HKEY_CURRENT_USER,
                       (std::wstring(L"Software\\Classes\\") + kFileAssocProgId).c_str());
    }
    NotifyAssocChanged();
    return true;
}
