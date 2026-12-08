// thumbtest：FolioZThumb.dll 的离线测试程序（不随产品发布）。
// 用法：thumbtest.exe <test-wp0.uvz 路径> [FolioZThumb.dll 路径] [输出 BMP 路径] [大包路径]
//   默认 DLL 路径 = 程序同目录 FolioZThumb.dll；默认 BMP = 程序同目录 thumb-out.bmp。
//   第 4 个参数（可选）= >512 MB 的大包路径（/tmp 合成，不进仓库）；给了才测大包。
// 测 5 件事（任一失败退出码 1）：
//   1. 页名分类 / 封面挑选（与 BookSource 同口径的单元测试）；
//   2. IThumbnailProvider：流初始化 → GetThumbnail(256) → 存 BMP → 非白校验；
//   3. IQueryInfo：IPersistFile::Load → GetInfoTip → 核对样书的 6 个字段；
//   3b. 大包（>512 MB）：随机读中央目录 + 单条目抽取、DLL 两提供程序同样出图/出提示、
//       旧整包读入在该包上必败（对照，证明测试确实覆盖了新路径）；
//   4. DllRegisterServer / DllUnregisterServer：注册表键写入与清除；
//   另有反向测试：非 ZIP 文件调 GetThumbnail 必须优雅失败、不崩溃。
#include <windows.h>

#include <objidl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <thumbcache.h>

#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <string>
#include <vector>

#include "cover.h"
#include "infotip.h"
#include "thumbids.h"
#include "zipread.h"

namespace {
int g_fail = 0;

void Check(bool ok, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("%s %s\n", ok ? "PASS" : "FAIL", buf);
    if (!ok) ++g_fail;
}

std::wstring ExeDir() {
    wchar_t path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L".";
    std::wstring d(path, n);
    size_t p = d.find_last_of(L"\\/");
    return p == std::wstring::npos ? d : d.substr(0, p);
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                            out.data(), n, nullptr, nullptr);
    return out;
}

bool RegHasValue(const std::wstring& subKey, const wchar_t* valueName,
                 const std::wstring& expect) {
    std::wstring got;
    wchar_t buf[1024];
    DWORD cb = sizeof(buf);
    LONG r = RegGetValueW(HKEY_CURRENT_USER, subKey.c_str(), valueName, RRF_RT_REG_SZ,
                          nullptr, buf, &cb);
    if (r != ERROR_SUCCESS) return false;
    got.assign(buf, cb / sizeof(wchar_t));
    if (!got.empty() && got.back() == L'\0') got.pop_back();
    return got == expect;
}

bool RegKeyGone(const std::wstring& subKey) {
    HKEY h = nullptr;
    LONG r = RegOpenKeyExW(HKEY_CURRENT_USER, subKey.c_str(), 0, KEY_READ, &h);
    if (r == ERROR_SUCCESS) RegCloseKey(h);
    return r != ERROR_SUCCESS;
}

// 把 HBITMAP 存为 32bpp BMP（自底向上），返回 false 表示写盘失败。
bool SaveBitmapBmp(HBITMAP bmp, const std::wstring& outPath) {
    BITMAP bm{};
    if (!GetObjectW(bmp, sizeof(bm), &bm) || !bm.bmBits) return false;
    int cx = bm.bmWidth, cy = bm.bmHeight;
    if (cx <= 0 || cy <= 0) return false;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    fh.bfType = 0x4D42; // 'BM'
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + static_cast<DWORD>(cx) * cy * 4;
    ih.biSize = sizeof(ih);
    ih.biWidth = cx;
    ih.biHeight = cy; // 正值 = 自底向上
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    HANDLE h = CreateFileW(outPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(h, &fh, sizeof(fh), &written, nullptr) &&
              WriteFile(h, &ih, sizeof(ih), &written, nullptr);
    // 逐行倒序写（DIB 自顶向下 → BMP 自底向上）。
    const uint32_t* src = static_cast<const uint32_t*>(bm.bmBits);
    for (int y = cy - 1; ok && y >= 0; --y)
        ok = WriteFile(h, src + static_cast<size_t>(y) * cx,
                       static_cast<DWORD>(cx) * 4, &written, nullptr);
    CloseHandle(h);
    return ok != FALSE;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        fwprintf(stderr, L"用法：thumbtest.exe <test-wp0.uvz> [FolioZThumb.dll] [out.bmp]\n");
        return 2;
    }
    std::wstring uvzPath = argv[1];
    std::wstring dllPath =
        argc >= 3 ? argv[2] : ExeDir() + L"\\FolioZThumb.dll";
    std::wstring bmpPath =
        argc >= 4 ? argv[3] : ExeDir() + L"\\thumb-out.bmp";

    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) {
        printf("FAIL CoInitializeEx hr=0x%08X\n", static_cast<unsigned>(hr));
        return 1;
    }

    // ---- 1) 页名分类 / 封面挑选 ----
    {
        struct Case {
            const char* name;
            int seg, num;
        };
        static const Case kCases[] = {
            {"cov001.pdg", 0, 1}, {"cov002.pdg", 0, 2}, {"bok001.pdg", 1, 1},
            {"leg001.pdg", 2, 1}, {"fow001.pdg", 3, 1}, {"!00001.pdg", 4, 1},
            {"000001.pdg", 5, 1}, {"att001.pdg", 6, 1}, {"bac001.pdg", 7, 1},
            {"000001.jpg", 5, 1},
        };
        for (const Case& c : kCases) {
            int seg = -1, num = 0;
            bool ok = ClassifyThumbPageName(c.name, seg, num) && seg == c.seg &&
                      num == c.num;
            Check(ok, "classify %s -> seg %d num %d", c.name, c.seg, c.num);
        }
        int seg = -1, num = 0;
        Check(!ClassifyThumbPageName("xyz001.pdg", seg, num), "classify xyz001.pdg 非法");
        Check(!ClassifyThumbPageName("cov01.pdg", seg, num), "classify cov01.pdg 非法");
        Check(!ClassifyThumbPageName("cov001", seg, num), "classify 无扩展名 非法");
        Check(ClassifyThumbPageName("COV001.pdg", seg, num) && seg == 0 && num == 1,
              "classify COV001.pdg 大写同样合法");

        auto mk = [](const char* n) {
            ZipMemberInfo m;
            m.name = n;
            return m;
        };
        std::vector<ZipMemberInfo> list = {mk("bac001.pdg"), mk("000001.pdg"),
                                           mk("cov002.pdg"), mk("cov001.pdg"),
                                           mk("fow001.pdg")};
        ZipMemberInfo picked;
        Check(PickCoverMember(list, picked) && picked.name == "cov001.pdg",
              "pick cover: cov001 优先于 fow001/正文");
        std::vector<ZipMemberInfo> list2 = {mk("cov002.pdg"), mk("000001.pdg")};
        Check(PickCoverMember(list2, picked) && picked.name == "000001.pdg",
              "pick cover: cov002 移末尾，正文页当选");
        std::vector<ZipMemberInfo> list3 = {mk("BookInfo.dat")};
        Check(!PickCoverMember(list3, picked), "pick cover: 无页图返回 false");
        ZipMemberInfo info;
        std::vector<ZipMemberInfo> list4 = {mk("cov001.pdg"), mk("bookinfo.dat")};
        Check(FindBookInfoMember(list4, info) && info.name == "bookinfo.dat",
              "find BookInfo.dat（小写基名）");
    }

    // ---- 2) + 3) 通过 DLL 类厂建出两个提供程序 ----
    HMODULE dll = LoadLibraryW(dllPath.c_str());
    Check(dll != nullptr, "LoadLibrary FolioZThumb.dll");
    if (!dll) {
        CoUninitialize();
        return 1;
    }
    using DllGetClassObjectFn = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
    auto pGetClassObject = reinterpret_cast<DllGetClassObjectFn>(
        GetProcAddress(dll, "DllGetClassObject"));
    Check(pGetClassObject != nullptr, "GetProcAddress DllGetClassObject");
    if (!pGetClassObject) {
        FreeLibrary(dll);
        CoUninitialize();
        return 1;
    }

    IClassFactory* factory = nullptr;
    hr = pGetClassObject(kClsidUvThumb, IID_IClassFactory,
                         reinterpret_cast<void**>(&factory));
    Check(SUCCEEDED(hr) && factory, "DllGetClassObject 缩略图 CLSID");
    IThumbnailProvider* thumb = nullptr;
    if (factory) {
        hr = factory->CreateInstance(nullptr, IID_IThumbnailProvider,
                                     reinterpret_cast<void**>(&thumb));
        Check(SUCCEEDED(hr) && thumb, "CreateInstance IThumbnailProvider");
        factory->Release();
    }

    if (thumb) {
        IStream* stream = nullptr;
        hr = SHCreateStreamOnFileEx(uvzPath.c_str(), STGM_READ, FILE_ATTRIBUTE_NORMAL,
                                    FALSE, nullptr, &stream);
        Check(SUCCEEDED(hr) && stream, "SHCreateStreamOnFileEx 样书");
        if (stream) {
            IInitializeWithStream* init = nullptr;
            hr = thumb->QueryInterface(IID_IInitializeWithStream,
                                       reinterpret_cast<void**>(&init));
            Check(SUCCEEDED(hr) && init, "QI IInitializeWithStream");
            if (init) {
                hr = init->Initialize(stream, STGM_READ);
                Check(SUCCEEDED(hr), "Initialize(流)");
                init->Release();
            }
            HBITMAP bmp = nullptr;
            WTS_ALPHATYPE alpha = WTSAT_UNKNOWN;
            hr = thumb->GetThumbnail(256, &bmp, &alpha);
            Check(SUCCEEDED(hr) && bmp, "GetThumbnail(256) hr=0x%08X",
                  static_cast<unsigned>(hr));
            if (bmp) {
                BITMAP bm{};
                GetObjectW(bmp, sizeof(bm), &bm);
                Check(bm.bmWidth == 256 && bm.bmHeight == 256,
                      "位图 256x256（实得 %ldx%ld)", bm.bmWidth, bm.bmHeight);
                // 非白校验：样书封面不是纯白；角上应为白底（letterbox）。
                const uint32_t* px = static_cast<const uint32_t*>(bm.bmBits);
                size_t total = static_cast<size_t>(bm.bmWidth) * bm.bmHeight;
                size_t nonWhite = 0;
                for (size_t i = 0; i < total; ++i)
                    if ((px[i] & 0x00FFFFFFu) != 0x00FFFFFFu) ++nonWhite;
                Check(nonWhite > total / 20, "位图非白像素 %zu/%zu（>5%%）",
                      nonWhite, total);
                Check(SaveBitmapBmp(bmp, bmpPath), "保存 BMP 到 %s",
                      Narrow(bmpPath).c_str());
                DeleteObject(bmp);
            }
            stream->Release();
        }
        // 反向测试：非 ZIP 文件必须优雅失败。
        {
            std::wstring badPath = ExeDir() + L"\\thumbtest-notzip.txt";
            HANDLE h = CreateFileW(badPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                const char* txt = "this is not a zip package\n";
                DWORD w = 0;
                WriteFile(h, txt, static_cast<DWORD>(strlen(txt)), &w, nullptr);
                CloseHandle(h);
            }
            IStream* badStream = nullptr;
            hr = SHCreateStreamOnFileEx(badPath.c_str(), STGM_READ,
                                        FILE_ATTRIBUTE_NORMAL, FALSE, nullptr,
                                        &badStream);
            if (SUCCEEDED(hr) && badStream) {
                IInitializeWithStream* init2 = nullptr;
                // 同一个对象不能二次 Initialize（已绑样书流）——用类厂新建一个。
                IClassFactory* f2 = nullptr;
                if (SUCCEEDED(pGetClassObject(kClsidUvThumb, IID_IClassFactory,
                                              reinterpret_cast<void**>(&f2)))) {
                    IThumbnailProvider* t2 = nullptr;
                    if (SUCCEEDED(f2->CreateInstance(
                            nullptr, IID_IThumbnailProvider,
                            reinterpret_cast<void**>(&t2)))) {
                        hr = t2->QueryInterface(IID_IInitializeWithStream,
                                                reinterpret_cast<void**>(&init2));
                        if (SUCCEEDED(hr) && init2) {
                            init2->Initialize(badStream, STGM_READ);
                            init2->Release();
                        }
                        HBITMAP badBmp = nullptr;
                        WTS_ALPHATYPE a2 = WTSAT_UNKNOWN;
                        hr = t2->GetThumbnail(256, &badBmp, &a2);
                        Check(FAILED(hr) && badBmp == nullptr,
                              "非 ZIP 文件 GetThumbnail 优雅失败 hr=0x%08X",
                              static_cast<unsigned>(hr));
                        if (badBmp) DeleteObject(badBmp);
                        t2->Release();
                    }
                    f2->Release();
                }
                badStream->Release();
            }
            DeleteFileW(badPath.c_str());
        }
        thumb->Release();
    }

    // ---- 3) IQueryInfo ----
    {
        IClassFactory* factory2 = nullptr;
        hr = pGetClassObject(kClsidUvInfoTip, IID_IClassFactory,
                             reinterpret_cast<void**>(&factory2));
        Check(SUCCEEDED(hr) && factory2, "DllGetClassObject 信息提示 CLSID");
        IQueryInfo* tip = nullptr;
        if (factory2) {
            hr = factory2->CreateInstance(nullptr, IID_IQueryInfo,
                                          reinterpret_cast<void**>(&tip));
            Check(SUCCEEDED(hr) && tip, "CreateInstance IQueryInfo");
            factory2->Release();
        }
        if (tip) {
            IPersistFile* persist = nullptr;
            hr = tip->QueryInterface(IID_IPersistFile,
                                     reinterpret_cast<void**>(&persist));
            Check(SUCCEEDED(hr) && persist, "QI IPersistFile");
            if (persist) {
                hr = persist->Load(uvzPath.c_str(), STGM_READ);
                Check(SUCCEEDED(hr), "IPersistFile::Load 样书");
                persist->Release();
            }
            LPWSTR text = nullptr;
            hr = tip->GetInfoTip(0, &text);
            Check(SUCCEEDED(hr) && text, "GetInfoTip hr=0x%08X",
                  static_cast<unsigned>(hr));
            if (text) {
                printf("--- InfoTip ---\n%s\n--- end ---\n", Narrow(text).c_str());
                std::wstring t = text;
                Check(t.find(L"书名：WP0测试书") != std::wstring::npos,
                      "提示含 书名：WP0测试书");
                Check(t.find(L"作者：Luna构造") != std::wstring::npos,
                      "提示含 作者：Luna构造");
                Check(t.find(L"出版社：测试出版社") != std::wstring::npos,
                      "提示含 出版社：测试出版社");
                Check(t.find(L"出版日期：2026.12") != std::wstring::npos,
                      "提示含 出版日期：2026.12");
                Check(t.find(L"SS号：99999999") != std::wstring::npos,
                      "提示含 SS号：99999999");
                Check(t.find(L"页数：10") != std::wstring::npos, "提示含 页数：10");
                CoTaskMemFree(text);
            }
            // 反向：空路径 GetInfoTip 必须失败。
            LPWSTR t2 = nullptr;
            IQueryInfo* tip2 = nullptr;
            IClassFactory* f3 = nullptr;
            if (SUCCEEDED(pGetClassObject(kClsidUvInfoTip, IID_IClassFactory,
                                          reinterpret_cast<void**>(&f3)))) {
                if (SUCCEEDED(f3->CreateInstance(nullptr, IID_IQueryInfo,
                                                 reinterpret_cast<void**>(&tip2)))) {
                    hr = tip2->GetInfoTip(0, &t2);
                    Check(FAILED(hr) && t2 == nullptr,
                          "未 Load 即 GetInfoTip 优雅失败 hr=0x%08X",
                          static_cast<unsigned>(hr));
                    if (t2) CoTaskMemFree(t2);
                    tip2->Release();
                }
                f3->Release();
            }
            tip->Release();
        }
    }

    // ---- 3b) 大包（>512 MB）随机读：只读中央目录 + 单条目，不整包加载 ----
    // 第 4 个参数没给就跳过（小包调用不受影响）。
    if (argc >= 5) {
        std::wstring bigPath = argv[4];
        uint64_t bigSize = 0;
        {
            HANDLE bh = CreateFileW(bigPath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                    nullptr);
            if (bh != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER sz{};
                if (GetFileSizeEx(bh, &sz)) bigSize = static_cast<uint64_t>(sz.QuadPart);
                CloseHandle(bh);
            }
        }
        Check(bigSize > 512ull * 1024 * 1024, "大包文件 >512 MB（实得 %llu 字节）",
              static_cast<unsigned long long>(bigSize));
        // 对照：旧整包读入在 >512 MB 包上必败（上限仍在）——证明本节确实
        // 覆盖了新路径，不是旧路径恰好走通。
        {
            IStream* s = nullptr;
            hr = SHCreateStreamOnFileEx(bigPath.c_str(), STGM_READ,
                                        FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &s);
            Check(SUCCEEDED(hr) && s, "打开大包流");
            if (s) {
                std::vector<uint8_t> all;
                Check(!ReadStreamFully(s, all), "旧整包读入在大包上应失败（512 MB 上限）");
                s->Release();
            }
        }
        // 新口径直接测层：中央目录 + 单条目抽取。
        {
            FileZipSource src(bigPath);
            Check(src.Seekable(), "大包文件可 Seek");
            std::vector<ZipMemberInfo> members;
            // 注意：结果先存局部变量再 Check——Check 的变长参数可能在条件里
            // 的函数调用之前求值，直接写 members.size() 会印出调用前的旧值。
            bool opened = OpenZipPackage(&src, members);
            Check(opened && !members.empty(),
                  "随机读打开大包：中央目录 %llu 成员",
                  static_cast<unsigned long long>(members.size()));
            ZipMemberInfo cover;
            bool picked = PickCoverMember(members, cover);
            Check(picked && cover.name == "cov001.pdg",
                  "大包挑封面 = cov001.pdg（实得 %s）", cover.name.c_str());
            std::vector<uint8_t> img;
            bool coverOk = ExtractMemberFromSource(&src, cover, {}, img);
            Check(coverOk && !img.empty(), "随机读抽封面 %llu 字节",
                  static_cast<unsigned long long>(img.size()));
            ZipMemberInfo info;
            Check(FindBookInfoMember(members, info), "大包找到 BookInfo.dat");
            std::vector<uint8_t> infoBytes;
            bool infoOk = ExtractMemberFromSource(&src, info, {}, infoBytes);
            Check(infoOk && !infoBytes.empty(), "随机读抽 BookInfo.dat %llu 字节",
                  static_cast<unsigned long long>(infoBytes.size()));
        }
        // 走 DLL 的缩略图提供程序（与小包同一口径）。
        {
            IClassFactory* f = nullptr;
            IThumbnailProvider* t = nullptr;
            if (SUCCEEDED(pGetClassObject(kClsidUvThumb, IID_IClassFactory,
                                          reinterpret_cast<void**>(&f))) &&
                SUCCEEDED(f->CreateInstance(nullptr, IID_IThumbnailProvider,
                                            reinterpret_cast<void**>(&t)))) {
                IStream* stream = nullptr;
                hr = SHCreateStreamOnFileEx(bigPath.c_str(), STGM_READ,
                                            FILE_ATTRIBUTE_NORMAL, FALSE, nullptr,
                                            &stream);
                Check(SUCCEEDED(hr) && stream, "大包：SHCreateStreamOnFileEx");
                if (stream) {
                    IInitializeWithStream* init = nullptr;
                    hr = t->QueryInterface(IID_IInitializeWithStream,
                                           reinterpret_cast<void**>(&init));
                    if (SUCCEEDED(hr) && init) {
                        hr = init->Initialize(stream, STGM_READ);
                        Check(SUCCEEDED(hr), "大包：Initialize(流)");
                        init->Release();
                    }
                    HBITMAP bmp = nullptr;
                    WTS_ALPHATYPE alpha = WTSAT_UNKNOWN;
                    hr = t->GetThumbnail(256, &bmp, &alpha);
                    Check(SUCCEEDED(hr) && bmp, "大包：GetThumbnail(256) hr=0x%08X",
                          static_cast<unsigned>(hr));
                    if (bmp) {
                        BITMAP bm{};
                        GetObjectW(bmp, sizeof(bm), &bm);
                        Check(bm.bmWidth == 256 && bm.bmHeight == 256,
                              "大包：位图 256x256（实得 %ldx%ld)", bm.bmWidth, bm.bmHeight);
                        const uint32_t* px =
                            static_cast<const uint32_t*>(bm.bmBits);
                        size_t total =
                            static_cast<size_t>(bm.bmWidth) * bm.bmHeight;
                        size_t nonWhite = 0;
                        for (size_t i = 0; i < total; ++i)
                            if ((px[i] & 0x00FFFFFFu) != 0x00FFFFFFu) ++nonWhite;
                        Check(nonWhite > total / 20,
                              "大包：位图非白像素 %zu/%zu（>5%%）", nonWhite, total);
                        DeleteObject(bmp);
                    }
                    stream->Release();
                }
                t->Release();
                f->Release();
            } else {
                Check(false, "大包：建 IThumbnailProvider 实例");
                if (f) f->Release();
            }
        }
        // 走 DLL 的信息提示提供程序（BookInfo.dat 与样书同一份，字段相同）。
        {
            IClassFactory* f = nullptr;
            IQueryInfo* tip = nullptr;
            if (SUCCEEDED(pGetClassObject(kClsidUvInfoTip, IID_IClassFactory,
                                          reinterpret_cast<void**>(&f))) &&
                SUCCEEDED(f->CreateInstance(nullptr, IID_IQueryInfo,
                                            reinterpret_cast<void**>(&tip)))) {
                IPersistFile* persist = nullptr;
                hr = tip->QueryInterface(IID_IPersistFile,
                                         reinterpret_cast<void**>(&persist));
                if (SUCCEEDED(hr) && persist) {
                    hr = persist->Load(bigPath.c_str(), STGM_READ);
                    Check(SUCCEEDED(hr), "大包：IPersistFile::Load");
                    persist->Release();
                } else {
                    Check(false, "大包：QI IPersistFile");
                }
                LPWSTR text = nullptr;
                hr = tip->GetInfoTip(0, &text);
                Check(SUCCEEDED(hr) && text, "大包：GetInfoTip hr=0x%08X",
                      static_cast<unsigned>(hr));
                if (text) {
                    std::wstring t = text;
                    Check(t.find(L"书名：WP0测试书") != std::wstring::npos,
                          "大包：提示含 书名：WP0测试书");
                    Check(t.find(L"SS号：99999999") != std::wstring::npos,
                          "大包：提示含 SS号：99999999");
                    CoTaskMemFree(text);
                }
                tip->Release();
                f->Release();
            } else {
                Check(false, "大包：建 IQueryInfo 实例");
                if (f) f->Release();
            }
        }
    } else {
        printf("SKIP 大包测试（未给第 4 个参数 big.uvz）\n");
    }

    // ---- 4) 注册 / 注销（Wine 下验证注册表键） ----
    {
        using DllRegisterServerFn = HRESULT(STDAPICALLTYPE*)();
        auto pReg = reinterpret_cast<DllRegisterServerFn>(
            GetProcAddress(dll, "DllRegisterServer"));
        auto pUnreg = reinterpret_cast<DllRegisterServerFn>(
            GetProcAddress(dll, "DllUnregisterServer"));
        Check(pReg && pUnreg, "GetProcAddress DllRegisterServer/UnregisterServer");
        if (pReg && pUnreg) {
            hr = pReg();
            Check(SUCCEEDED(hr), "DllRegisterServer hr=0x%08X",
                  static_cast<unsigned>(hr));
            Check(RegHasValue(kShellExThumbKey, nullptr, kClsidUvThumbStr),
                  "注册：.uvz ShellEx 缩略图键 = CLSID");
            Check(RegHasValue(kShellExInfoTipKey, nullptr, kClsidUvInfoTipStr),
                  "注册：.uvz ShellEx 信息提示键 = CLSID");
            std::wstring clsidThumbKey =
                std::wstring(L"Software\\Classes\\CLSID\\") + kClsidUvThumbStr;
            std::wstring clsidTipKey =
                std::wstring(L"Software\\Classes\\CLSID\\") + kClsidUvInfoTipStr;
            Check(RegHasValue(clsidThumbKey + L"\\InprocServer32", nullptr,
                              dllPath),
                  "注册：缩略图 InprocServer32 = DLL 路径");
            Check(RegHasValue(clsidThumbKey + L"\\InprocServer32",
                              L"ThreadingModel", L"Apartment"),
                  "注册：缩略图 ThreadingModel = Apartment");
            Check(RegHasValue(clsidTipKey + L"\\InprocServer32", nullptr, dllPath),
                  "注册：信息提示 InprocServer32 = DLL 路径");
            hr = pUnreg();
            Check(SUCCEEDED(hr), "DllUnregisterServer hr=0x%08X",
                  static_cast<unsigned>(hr));
            Check(!RegHasValue(kShellExThumbKey, nullptr, kClsidUvThumbStr),
                  "注销：缩略图 ShellEx 值已清除");
            Check(!RegHasValue(kShellExInfoTipKey, nullptr, kClsidUvInfoTipStr),
                  "注销：信息提示 ShellEx 值已清除");
            Check(RegKeyGone(clsidThumbKey), "注销：缩略图 CLSID 键已删");
            Check(RegKeyGone(clsidTipKey), "注销：信息提示 CLSID 键已删");
        }
    }

    FreeLibrary(dll);
    CoUninitialize();
    printf(g_fail == 0 ? "ALL PASS\n" : "FAILURES: %d\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
