// FolioZThumb.dll：Windows 资源管理器集成（COM in-proc server）。
// 两个处理程序共用一个 DLL、一个开关（主程序设置里统一注册/注销）：
//   1. 缩略图 IThumbnailProvider（CLSID kClsidUvThumb）：.uvz → 封面（cover.cpp）
//   2. 悬停信息提示 IQueryInfo（CLSID kClsidUvInfoTip）：.uvz → BookInfo.dat
//      书目信息（infotip.cpp）
// 仅 .uvz，不碰 .pdf / .zip；HKCU per-user 注册，无需管理员；
// Explorer 进程里不弹界面、不联网、不写文件；损坏包优雅失败（返回错误
// HRESULT），绝不卡住或崩溃 Explorer。
#include <windows.h>

#include <objidl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <thumbcache.h>

#include <string>

#include <new>

#include "cover.h"
#include "infotip.h"
#include "thumbids.h"
#include "zipread.h"

namespace {

// ---------- 模块与对象计数 ----------
HINSTANCE g_hModule = nullptr;
LONG g_cObjects = 0; // 存活的 COM 对象数（DllCanUnloadNow 用）
LONG g_cLocks = 0;   // LockServer 锁数

// ---------- 小工具 ----------
std::wstring GuidKeyPath(const wchar_t* clsidStr) {
    return std::wstring(L"Software\\Classes\\CLSID\\") + clsidStr;
}

bool RegSetString(HKEY root, const std::wstring& subKey, const wchar_t* valueName,
                  const std::wstring& value) {
    HKEY h = nullptr;
    if (RegCreateKeyExW(root, subKey.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr,
                        &h, nullptr) != ERROR_SUCCESS)
        return false;
    LONG r = RegSetValueExW(h, valueName, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                            static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(h);
    return r == ERROR_SUCCESS;
}

bool RegGetString(HKEY root, const std::wstring& subKey, const wchar_t* valueName,
                  std::wstring& out) {
    out.clear();
    wchar_t buf[1024];
    DWORD cb = sizeof(buf);
    LONG r = RegGetValueW(root, subKey.c_str(), valueName, RRF_RT_REG_SZ, nullptr,
                          buf, &cb);
    if (r != ERROR_SUCCESS) return false;
    out.assign(buf, cb / sizeof(wchar_t));
    if (!out.empty() && out.back() == L'\0') out.pop_back();
    return true;
}

std::wstring DllPath() {
    wchar_t path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(g_hModule, path, MAX_PATH);
    return n == 0 || n >= MAX_PATH ? std::wstring() : std::wstring(path, n);
}

// 注册单个处理程序：写 CLSID 键 + .uvz\ShellEx 值；
// 若 ShellEx 原先指向别的处理程序，先把旧值存到 CLSID 键的 PrevHandler，
// 以便注销时原样恢复（不替别人擦屁股，也不替别人留坑）。
bool RegisterHandler(const wchar_t* clsidStr, const wchar_t* friendlyName,
                     const std::wstring& shellExKey, const std::wstring& dllPath) {
    std::wstring clsidKey = GuidKeyPath(clsidStr);
    std::wstring prev;
    if (RegGetString(HKEY_CURRENT_USER, shellExKey, nullptr, prev) && !prev.empty() &&
        prev != clsidStr) {
        RegSetString(HKEY_CURRENT_USER, clsidKey, L"PrevHandler", prev);
    }
    bool ok = true;
    ok &= RegSetString(HKEY_CURRENT_USER, clsidKey, nullptr, friendlyName);
    ok &= RegSetString(HKEY_CURRENT_USER, clsidKey + L"\\InprocServer32", nullptr,
                       dllPath);
    ok &= RegSetString(HKEY_CURRENT_USER, clsidKey + L"\\InprocServer32",
                       L"ThreadingModel", L"Apartment");
    ok &= RegSetString(HKEY_CURRENT_USER, shellExKey, nullptr, clsidStr);
    return ok;
}

bool UnregisterHandler(const wchar_t* clsidStr, const std::wstring& shellExKey) {
    std::wstring cur;
    std::wstring clsidKey = GuidKeyPath(clsidStr);
    if (RegGetString(HKEY_CURRENT_USER, shellExKey, nullptr, cur) && cur == clsidStr) {
        // ShellEx 当前指向我们：有旧值就恢复，没有就删值。
        std::wstring prev;
        if (RegGetString(HKEY_CURRENT_USER, clsidKey, L"PrevHandler", prev) &&
            !prev.empty()) {
            RegSetString(HKEY_CURRENT_USER, shellExKey, nullptr, prev);
        } else {
            HKEY h = nullptr;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, shellExKey.c_str(), 0,
                              KEY_SET_VALUE, &h) == ERROR_SUCCESS) {
                RegDeleteValueW(h, nullptr);
                RegCloseKey(h);
            }
        }
        // GUID 键本身若已空就顺手删掉（删不掉也不算错）。
        RegDeleteKeyW(HKEY_CURRENT_USER, shellExKey.c_str());
    }
    // 删掉自己的 CLSID 树（含 PrevHandler 备份）。
    RegDeleteTreeW(HKEY_CURRENT_USER, clsidKey.c_str());
    return true;
}

// ---------- COM 对象基类（手动引用计数，无 ATL 依赖） ----------
class ComObjectBase {
public:
    ComObjectBase() { InterlockedIncrement(&g_cObjects); }
    virtual ~ComObjectBase() { InterlockedDecrement(&g_cObjects); }
    ULONG AddRefBase() { return static_cast<ULONG>(InterlockedIncrement(&m_ref)); }
    ULONG ReleaseBase() {
        LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return static_cast<ULONG>(r);
    }

private:
    LONG m_ref = 1;
};

// ---------- 缩略图提供程序 ----------
class CUvzThumbnail : public ComObjectBase,
                      public IThumbnailProvider,
                      public IInitializeWithStream,
                      public IInitializeWithFile {
public:
    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IThumbnailProvider)
            *ppv = static_cast<IThumbnailProvider*>(this);
        else if (riid == IID_IInitializeWithStream)
            *ppv = static_cast<IInitializeWithStream*>(this);
        else if (riid == IID_IInitializeWithFile)
            *ppv = static_cast<IInitializeWithFile*>(this);
        else
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return AddRefBase(); }
    ULONG STDMETHODCALLTYPE Release() override { return ReleaseBase(); }

    // IInitializeWithStream
    HRESULT STDMETHODCALLTYPE Initialize(IStream* pstream, DWORD /*grfMode*/) override {
        if (!pstream) return E_INVALIDARG;
        if (m_stream) m_stream->Release();
        m_stream = pstream;
        m_stream->AddRef();
        return S_OK;
    }
    // IInitializeWithFile（备用初始化路径；Explorer 一般走流）
    HRESULT STDMETHODCALLTYPE Initialize(LPCWSTR pszFilePath, DWORD /*grfMode*/) override {
        if (!pszFilePath || !*pszFilePath) return E_INVALIDARG;
        m_path = pszFilePath;
        return S_OK;
    }

    // IThumbnailProvider
    HRESULT STDMETHODCALLTYPE GetThumbnail(UINT cx, HBITMAP* phbmp,
                                           WTS_ALPHATYPE* pdwAlpha) override {
        if (!phbmp || !pdwAlpha) return E_POINTER;
        *phbmp = nullptr;
        *pdwAlpha = WTSAT_ARGB;
        HRESULT hr = E_FAIL;
        if (m_stream) {
            hr = RenderCoverThumbnail(m_stream, cx, phbmp);
        } else if (!m_path.empty()) {
            IStream* fileStream = nullptr;
            hr = SHCreateStreamOnFileEx(m_path.c_str(), STGM_READ, FILE_ATTRIBUTE_NORMAL,
                                        FALSE, nullptr, &fileStream);
            if (SUCCEEDED(hr)) {
                hr = RenderCoverThumbnail(fileStream, cx, phbmp);
                fileStream->Release();
            }
        }
        return hr;
    }

protected:
    ~CUvzThumbnail() override {
        if (m_stream) m_stream->Release();
    }

private:
    IStream* m_stream = nullptr;
    std::wstring m_path;
};

// ---------- 悬停信息提示提供程序 ----------
class CUvzInfoTip : public ComObjectBase,
                    public IQueryInfo,
                    public IPersistFile,
                    public IInitializeWithFile {
public:
    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IQueryInfo)
            *ppv = static_cast<IQueryInfo*>(this);
        else if (riid == IID_IPersistFile)
            *ppv = static_cast<IPersistFile*>(this);
        else if (riid == IID_IPersist)
            *ppv = static_cast<IPersistFile*>(this);
        else if (riid == IID_IInitializeWithFile)
            *ppv = static_cast<IInitializeWithFile*>(this);
        else
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return AddRefBase(); }
    ULONG STDMETHODCALLTYPE Release() override { return ReleaseBase(); }

    // IInitializeWithFile
    HRESULT STDMETHODCALLTYPE Initialize(LPCWSTR pszFilePath, DWORD /*grfMode*/) override {
        if (!pszFilePath || !*pszFilePath) return E_INVALIDARG;
        m_path = pszFilePath;
        return S_OK;
    }

    // IPersist
    HRESULT STDMETHODCALLTYPE GetClassID(CLSID* pClassID) override {
        if (!pClassID) return E_POINTER;
        *pClassID = kClsidUvInfoTip;
        return S_OK;
    }
    // IPersistFile
    HRESULT STDMETHODCALLTYPE IsDirty() override { return S_FALSE; }
    HRESULT STDMETHODCALLTYPE Load(LPCOLESTR pszFileName, DWORD /*dwMode*/) override {
        if (!pszFileName || !*pszFileName) return E_INVALIDARG;
        m_path = pszFileName;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Save(LPCOLESTR, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SaveCompleted(LPCOLESTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCurFile(LPOLESTR* ppszFileName) override {
        if (!ppszFileName) return E_POINTER;
        *ppszFileName = nullptr;
        if (m_path.empty()) return S_FALSE;
        size_t bytes = (m_path.size() + 1) * sizeof(wchar_t);
        LPWSTR copy = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
        if (!copy) return E_OUTOFMEMORY;
        memcpy(copy, m_path.c_str(), bytes);
        *ppszFileName = copy;
        return S_OK;
    }

    // IQueryInfo（基接口声明为 noexcept；体内异常一律转 E_FAIL，
    // 绝不能把 C++ 异常抛进 Explorer 进程）。
    HRESULT STDMETHODCALLTYPE GetInfoTip(DWORD /*dwFlags*/, LPWSTR* ppwszTip) noexcept override {
        try {
            if (!ppwszTip) return E_POINTER;
            *ppwszTip = nullptr;
            if (m_path.empty()) return E_FAIL;
            std::wstring tip;
            HRESULT hr = BuildUvInfoTip(m_path, tip);
            if (FAILED(hr)) return hr;
            size_t bytes = (tip.size() + 1) * sizeof(wchar_t);
            LPWSTR copy = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
            if (!copy) return E_OUTOFMEMORY;
            memcpy(copy, tip.c_str(), bytes);
            *ppwszTip = copy;
            return S_OK;
        } catch (...) {
            return E_FAIL;
        }
    }
    HRESULT STDMETHODCALLTYPE GetInfoFlags(DWORD* pdwFlags) noexcept override {
        if (!pdwFlags) return E_POINTER;
        *pdwFlags = 0;
        return S_OK;
    }

private:
    std::wstring m_path;
};

// ---------- 类厂 ----------
class CThumbClassFactory : public ComObjectBase, public IClassFactory {
public:
    explicit CThumbClassFactory(const GUID& clsid) : m_clsid(clsid) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IClassFactory)
            *ppv = static_cast<IClassFactory*>(this);
        else
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return AddRefBase(); }
    ULONG STDMETHODCALLTYPE Release() override { return ReleaseBase(); }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid,
                                             void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        ComObjectBase* obj = nullptr;
        if (m_clsid == kClsidUvThumb)
            obj = new (std::nothrow) CUvzThumbnail();
        else if (m_clsid == kClsidUvInfoTip)
            obj = new (std::nothrow) CUvzInfoTip();
        else
            return CLASS_E_CLASSNOTAVAILABLE;
        if (!obj) return E_OUTOFMEMORY;
        // 通过 IUnknown 做 QI：QueryInterface 会返回请求的接口并 AddRef；
        // 随后释放对象初始的 1 次引用，引用计数归 QI 的结果所有。
        IUnknown* unk = nullptr;
        if (m_clsid == kClsidUvThumb)
            unk = static_cast<IThumbnailProvider*>(static_cast<CUvzThumbnail*>(obj));
        else
            unk = static_cast<IQueryInfo*>(static_cast<CUvzInfoTip*>(obj));
        HRESULT hr = unk->QueryInterface(riid, ppv);
        obj->ReleaseBase();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock)
            InterlockedIncrement(&g_cLocks);
        else
            InterlockedDecrement(&g_cLocks);
        return S_OK;
    }

private:
    GUID m_clsid;
};
} // namespace

// ---------- DLL 入口与标准导出 ----------
BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpReserved*/) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_hModule = hinstDLL;
        SetThumbModuleInstance(hinstDLL);
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

extern "C" HRESULT STDAPICALLTYPE DllGetClassObject(REFCLSID rclsid, REFIID riid,
                                                    LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (rclsid != kClsidUvThumb && rclsid != kClsidUvInfoTip)
        return CLASS_E_CLASSNOTAVAILABLE;
    CThumbClassFactory* factory = new (std::nothrow) CThumbClassFactory(rclsid);
    if (!factory) return E_OUTOFMEMORY;
    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->ReleaseBase();
    return hr;
}

extern "C" HRESULT STDAPICALLTYPE DllCanUnloadNow() {
    return (g_cObjects == 0 && g_cLocks == 0) ? S_OK : S_FALSE;
}

extern "C" HRESULT STDAPICALLTYPE DllRegisterServer() {
    std::wstring dllPath = DllPath();
    if (dllPath.empty()) return E_FAIL;
    bool ok = true;
    ok &= RegisterHandler(kClsidUvThumbStr, L"FolioZ UVZ 封面缩略图", kShellExThumbKey,
                          dllPath);
    ok &= RegisterHandler(kClsidUvInfoTipStr, L"FolioZ UVZ 书目信息", kShellExInfoTipKey,
                          dllPath);
    return ok ? S_OK : E_FAIL;
}

extern "C" HRESULT STDAPICALLTYPE DllUnregisterServer() {
    UnregisterHandler(kClsidUvThumbStr, kShellExThumbKey);
    UnregisterHandler(kClsidUvInfoTipStr, kShellExInfoTipKey);
    return S_OK;
}
