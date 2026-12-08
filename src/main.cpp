// 新版 UVZ 阅读器 · 一期第三块：显示模式（单页/双页/连续）+ 工具栏 + 缩略图
// + 设置/会话/MRU/手动书签 + 程序图标。纯 Win32 / WIC / GDI+（仅工具栏图标绘制）。
// 第一、二块的读链、包体检与修复、转 PDF 代码原样保留。
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <vsstyle.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <gdiplus.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <list>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "booksource.h"
#include "cpconv.h"
#include "datcodec.h"
#include "fileassoc.h"
#include "health.h"
#include "imgpipe.h"
#include "mediasource.h"
#include "nettoc.h"
#include "ocr.h"
#include "ocrbatch.h"
#include "ocrort.h"
#include "ocrpdf.h"
#include "pdfexport.h"
#include "thumbreg.h"
#include "viewlogic.h"
#include "ziputil.h"
#ifndef UVZ_NO_PDFWINRT
#include "ocrwinrt.h"
#include "pdfwinrt.h"
#endif

namespace {

const wchar_t* kAppTitle = L"FolioZ"; // v1.4.1 定名（原占位名「新版UVZ阅读器」）
const wchar_t* kAppVersion = L"3.1.6"; // 与 version.rc 的 VERSIONINFO 同步
// 单实例转发魔数（WM_COPYDATA 的 dwData）：第二个进程把书路径传给首实例时
// 的口令，防其它程序误发 COPYDATA 被当成开书请求。
constexpr ULONG_PTR kSingleInstanceMagic = 0xF01D5A;
const int kPanelWidth = 268;
const int kThumbW = 208;
const int kAppIconId = 1; // app.rc 中的图标资源 ID

enum MenuId {
    IDM_OPEN = 101, IDM_OPENFOLDER, IDM_CLOSE, IDM_EXIT, IDM_SETTINGS = 110,
    IDM_SAVEPAGE = 105, IDM_PRINT = 106, IDM_PASSWORDS = 107,
    IDM_VIEW_TOOLBAR = 150, IDM_VIEW_STATUS, IDM_VIEW_PANEL, IDM_FULLSCREEN = 153,
    IDM_FSEXIT = 154, IDM_TB_CUSTOMIZE = 155,
    IDM_ICON_SMALL = 160, IDM_ICON_MED, IDM_ICON_LARGE,
    IDM_FITPAGE = 201, IDM_FITWIDTH, IDM_FITHEIGHT, IDM_ACTUAL, IDM_ZOOMIN, IDM_ZOOMOUT,
    IDM_ZOOMCUSTOM,
    IDM_FIRST = 301, IDM_PREV, IDM_NEXT, IDM_LAST, IDM_GOTO,
    IDM_ROT_LEFT = 320, IDM_ROT_RIGHT, IDM_ROT_180,
    IDM_DISP_SINGLE = 330, IDM_DISP_DUAL, IDM_DISP_CONT, IDM_DISP_FIRSTALONE,
    IDM_FLIP_LTR, IDM_FLIP_RTL,
    IDM_EXPANDALL = 401, IDM_COLLAPSEALL,
    IDM_ABOUT = 501,
    IDM_HEALTH = 601, IDM_EDITINFO, IDM_EXPORTPDF, IDM_EDITTOC = 604, IDM_NET_TOC = 605,
    IDM_BM_ADD = 620, IDM_BM_MANAGE,
    IDM_PIPE_TOGGLE = 701, IDM_PIPE_DLG, IDM_EXPORTIMG,
    IDM_OCR_PAGE = 710, IDM_OCR_REGION, IDM_OCR_STATUS,
    IDM_OCR_BATCH = 713, IDM_OCR_TOCGEN, IDM_OCR_IGNORE,
    IDM_MRU_FIRST = 4000, IDM_MRU_LAST = 4019, IDM_MRU_CLEAR = 4020,
    IDT_SEGCOMBO = 960, IDT_PAGETOTAL = 961, IDT_PAGEEDIT = 962, IDT_GOBTN = 963,
    IDT_ZOOMCOMBO = 964,
};

enum class ZoomMode { FitPage = 0, FitWidth, FitHeight, Actual, Custom };
enum DispMode { DispSingle = 0, DispDual = 1, DispContinuous = 2, DispDualCont = 3 };

HINSTANCE g_inst = nullptr;
HWND g_main = nullptr, g_tree = nullptr, g_view = nullptr, g_status = nullptr;
HWND g_toolbar = nullptr, g_tabs = nullptr, g_thumbs = nullptr, g_bmList = nullptr;
HWND g_segCombo = nullptr, g_pageEdit = nullptr, g_pageUnit = nullptr, g_goBtn = nullptr;
const int kPageUnitW96 = 76; // 页码单元宽 96 DPI 基线（原版阅读器 紧凑单框比例，v1.4.1）
HWND g_zoomCombo = nullptr, g_zoomEdit = nullptr; // 缩放组合框本体与它的编辑子窗
HWND g_zoomDisp = nullptr; // 缩放显示态（自绘只读，v1.4.1 兜底形态）：常态占槽位，真组合框仅交互时亮出
ZoomBoxState g_zoomState = ZoomBoxState::Display; // Display 时真组合框必隐藏（选区无从显示的不变量）
std::wstring g_zoomDispText = L"100%";            // 显示态绘制文本（SyncZoomCombo 维护）
bool g_zoomDropSel = false; // 本次下拉已发生 SELCHANGE（CBN_CLOSEUP 据此分辨空关）
HMENU g_mruMenu = nullptr;
IWICImagingFactory* g_wic = nullptr;
ULONG_PTR g_gdiplusToken = 0;

std::unique_ptr<Book> g_book;
std::wstring g_bookPath; // 当前书的来源路径（体检/编辑/导出用）
std::string g_bookPassword;   // 当前书的 ZipCrypto 密码（窄字节串；空 = 无/未加密）
std::vector<std::wstring> g_passwords; // 密码表（[Passwords]，启动时载入）
bool g_fullscreen = false;            // 全屏模式
bool g_fsToolbarShown = false;        // 全屏时工具栏是否正被唤出
RECT g_fsRestoreRect{};
DWORD g_fsRestoreStyle = 0;
bool g_fsWasMaximized = false;
HMENU g_fsMenu = nullptr;             // 全屏时摘下的菜单栏，退出时装回
int g_cur = -1;          // 当前页序列下标，-1 = 未打开
ZoomMode g_zoom = ZoomMode::FitPage;
double g_customScale = 1.0;
int g_dispMode = DispSingle;
// 显示模式 = 页布局（单/双）× 滚动方式（翻页/连续）的组合：0 单页+翻页、
// 1 双页+翻页、2 单页+连续、3 双页+连续。原三选一互斥枚举下双页与连续
// 不可兼得（双页时布局只有当前一组、滚轮只能整组翻页），Judy 真机反馈后
// 改为可组合模型，全部判定走这两个谓词。
bool DualLayout() { return g_dispMode == DispDual || g_dispMode == DispDualCont; }
bool ContScroll() { return g_dispMode == DispContinuous || g_dispMode == DispDualCont; }
bool g_flipRTL = false;
bool g_firstAlone = true;
int g_rot = 0; // 顺时针 90° 的倍数：0..3
int g_sx = 0, g_sy = 0; // 视图滚动偏移（缩放后像素）

// 设置与持久化状态
std::wstring g_iniPath;
ReaderSettings g_set;
MruList g_mru;
std::vector<BookmarkItem> g_bookmarks;

// ---------- v1.1.0 多书标签（底部标签栏） ----------
// 模型：全局 g_book/视图状态永远是「活动书」的工作区；每本打开的书另有
// 一个 BookTabState 快照（非活动时连 Book 本体一起收进快照）。切换 =
// 捕获活动书快照 -> 清全部派生缓存 -> 挂接目标书快照并重建 UI。
// 缓存切换即释放是既定口径（切回重渲染可接受），源句柄随 Book 按书持有。
struct BookTabState {
    std::unique_ptr<Book> book; // 非活动时持有 Book 本体；活动时为空（在 g_book）
    std::wstring path;
    std::string password;
    std::wstring title;
    int cur = -1; // 显示页下标
    ZoomMode zoom = ZoomMode::FitPage;
    double customScale = 1.0;
    int dispMode = DispSingle;
    bool flipRTL = false;
    bool firstAlone = true;
    int rot = 0;
    int sx = 0, sy = 0;
    PipeParams pipe;
    std::set<int> treeExpanded; // 已展开的目录条目下标（lParam 口径）
    bool treeFresh = true;      // 从未捕获过展开态（挂接时保持 BuildTree 缺省全展开）
    int thumbScroll = 0;
};
std::vector<std::unique_ptr<BookTabState>> g_bookTabs;
int g_activeTab = -1; // g_bookTabs 下标；-1 = 无书打开
HWND g_bookBar = nullptr; // 底部书标签栏（自绘控件，类名 UvzBookTabs）
const int kBookBarH = 27;
int g_tabScrollPx = 0;   // 标签栏横向滚动偏移（像素）
int g_tabHover = -1;     // 悬停的标签下标（tooltip 用）
int g_tabHoverClose = -1; // 悬停在其 ✕ 上的标签下标（-1 = 无，v1.2.0 轻量叉悬停态）
HWND g_tabTip = nullptr; // 标签栏 tooltip
struct TabGeom {
    RECT tab{0, 0, 0, 0};
    RECT close{0, 0, 0, 0};
};
std::vector<TabGeom> g_tabGeom; // 最近一次布局算出的每签几何（绘制/命中共用）
RECT g_tabArrowL{0, 0, 0, 0}, g_tabArrowR{0, 0, 0, 0};
bool g_tabArrows = false;
void SwitchBookTab(int idx);   // 前置声明（实现在打开/关闭段）
void CloseBookTab(int idx);    // 前置声明
void UpdateBookTabBar();       // 前置声明
void LayoutBookTabBar();       // 前置声明（重算 g_tabGeom 并重绘）
int BookBarH();                // 前置声明：标签栏高（kBookBarH 按当前 DPI 缩放）

// ---------- 全局 UI 字体（统一字体修正） ----------
// 此前全程序从不自建字体：只有工具栏右侧 4 个控件与目录编辑器树被零散地
// 设成 DEFAULT_GUI_FONT，其余控件（页签/目录树/缩略图/书签/状态栏/全部
// 对话框）各自吃系统缺省字体，中文 Windows 上缺省映射与 GUI 字体不是同一
// 套，观感不一且发糊。统一为单一字体对象：微软雅黑 UI 9pt 常规，
// WM_SETFONT 全量下发（主窗口在 WM_CREATE 末尾、各对话框在 WM_INITDIALOG）。
// 注：菜单字体与系统对话框（打开/打印）字体由操作系统决定，程序不可改；
// 字号按主窗口当前 DPI 换算，DPI 变化时重建并全量下发（见下方高 DPI 段）。
HFONT g_uiFont = nullptr;

// ---------- 高 DPI（PerMonitorV2，v1.2.0） ----------
// 清单声明 PerMonitorV2 后系统不再把窗口位图拉伸上屏，全部度量按窗口
// 所在显示器的 DPI 出物理像素：g_dpi 为主窗口当前 DPI（WM_CREATE 取
// 窗口 DPI、WM_DPICHANGED 维护），Scale() 是唯一的度量缩放入口（设计
// 基线 96 DPI；公式在 viewlogic::DpiScaleValue，原生测试覆盖实码）。
// 例外：页面缩放百分比是内容缩放，与 DPI 解耦，不经 Scale()。
int g_dpi = 96;
int g_uiFontDpi = 96; // g_uiFont 按哪个 DPI 建的（变化时重建）
int Scale(int v) { return DpiScaleValue(v, g_dpi); }

HFONT CreateUiFontForDpi(int dpi) {
    return CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
}

HFONT CreateUiFont() {
    HDC dc = GetDC(nullptr);
    int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSY) : 96;
    if (dc) ReleaseDC(nullptr, dc);
    g_uiFontDpi = dpi;
    return CreateUiFontForDpi(dpi);
}

int BookBarH() { return Scale(kBookBarH); }
void ApplyUiFont(HWND root); // 前置声明（实现紧随其后）

// DPI 变化（或窗口在异 DPI 屏上创建）时按 g_dpi 重建统一字体并全量下发。
// 调用方负责随后 LayoutMain + RefreshView；工具栏图列表由调用方另行重建。
void RebuildUiFontForDpi() {
    if (g_uiFontDpi == g_dpi) return;
    HFONT nf = CreateUiFontForDpi(g_dpi);
    if (!nf) return;
    HFONT old = g_uiFont;
    g_uiFont = nf;
    g_uiFontDpi = g_dpi;
    if (g_main) ApplyUiFont(g_main);
    if (old) DeleteObject(old);
}

// 对话框的 DPI 口径（v1.2.0 核实）：全部自建对话框走内存模板
// （DS_SETFONT + 对话框单位），对话框管理器按模板字体度量随当前 DPI
// 换算布局，管线对话框的动态控件走 MapDialogRect 同口径——均由系统
// 缩放，程序不得再手动缩放（会叠加成双倍）。唯一例外是两个进度对话框
// 里以裸像素 CreateWindowEx 的进度条，创建处已用 Scale() 换算。
// 系统公共对话框（打开/保存/打印）同理由系统缩放。

BOOL CALLBACK ApplyUiFontProc(HWND child, LPARAM) {
    if (g_uiFont) SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(g_uiFont), TRUE);
    return TRUE;
}

// 把统一字体下发给 root 的全部子孙控件（EnumChildWindows 递归枚举）。
void ApplyUiFont(HWND root) {
    if (root && g_uiFont) EnumChildWindows(root, ApplyUiFontProc, 0);
}

// ---------- 页位图缓存（解码 + 旋转后） ----------
struct BmpEntry {
    HBITMAP bmp = nullptr;
    int w = 0, h = 0;
    size_t bytes = 0;
};
std::map<int, BmpEntry> g_bmpCache;
std::list<int> g_bmpLru; // 前 = 最近使用
size_t g_bmpCacheBytes = 0;
const size_t kBmpCacheMaxBytes = 192u * 1024 * 1024;
const size_t kBmpCacheMaxPages = 16;
std::map<int, std::pair<int, int>> g_dimsCache; // 未旋转的原始尺寸
std::map<int, std::pair<double, double>> g_dpiCache; // 页图 DPI（横，纵），状态栏读数用



void EraseBmp(int idx) {
    auto it = g_bmpCache.find(idx);
    if (it == g_bmpCache.end()) return;
    if (it->second.bmp) DeleteObject(it->second.bmp);
    g_bmpCacheBytes -= it->second.bytes;
    g_bmpCache.erase(it);
    g_bmpLru.remove(idx);
}

void ClearScaledCache(); // 前置声明：已缩放页图缓存随源图缓存一并失效（实现在下方）
void ClearPipeCaches();  // 前置声明：二期处理结果/分析缓存随源图缓存一并失效（实现在管线段）

void ClearBitmapCache() {
    for (auto& kv : g_bmpCache)
        if (kv.second.bmp) DeleteObject(kv.second.bmp);
    g_bmpCache.clear();
    g_bmpLru.clear();
    g_bmpCacheBytes = 0;
    ClearScaledCache(); // 缩放图是源图的衍生物，源图清了必须连带失效（换书/旋转/关书共用此路）
    ClearPipeCaches();  // 处理结果与页面分析同样是源图衍生物（旋转会让分析坐标失效）
}

// ---------- 二期：图像处理管线（GUI 侧集成） ----------
// 落点：管线插在解码（GetSrcBitmapRaw）与消费（布局/绘制/缩略图/导出）之间。
// GetPageBitmap(显示页) = 源页解码+旋转 -> [管线] -> (双页分割取半页)。
// 显示路径只处理 ≤2048 的工作图（分析坐标归一化，导出时同一分析用于全分辨率）。
PipeParams g_pipe;    // 当前书的工作参数（开书时由按书预设/缺省预设载入）
bool g_pipeOn = false; // 全局处理开关（与 g_set.pipeOn 同步持久化）

bool PipeOn() { return g_pipeOn && (g_pipe.AnyPixelOp() || g_pipe.split); }
bool AlphaDisplay() { return PipeOn() && g_pipe.forceAlpha; }

// ---------- 三期：OCR 子系统（GUI 侧状态） ----------
// 引擎选择口径（SummarizeOcrEngines 单一出处）：按设置里的变体偏好，
// 组件包实体引擎（v4 默认 / v5 变体）优先于 Windows 系统 OCR，指定
// 变体不可用时回落并在状态行注明；都无则状态行明示无可用引擎。探测
// 结果缓存于 g_ocrStatus，菜单弹出、打开设置与每次 OCR 命令前刷新
// （组件包可由用户中途放入程序目录）。
HMENU g_ocrMenu = nullptr;
OcrEngineStatus g_ocrStatus;
bool g_ocrStatusReady = false;
#ifndef UVZ_NO_PDFWINRT
std::unique_ptr<IOcrEngine> g_systemOcrEngine;
#endif
// 组件包引擎实例按变体缓存（会话懒加载在引擎内；进程内只建一次）。
std::unique_ptr<PackOcrEngine> g_packEngineV4;
std::unique_ptr<PackOcrEngine> g_packEngineV5;

std::wstring GetExeDir() {
    wchar_t path[1024] = L"";
    GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    std::wstring dir = path;
    size_t slash = dir.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring(L".") : dir.substr(0, slash);
}

void RefreshOcrStatus() {
    OcrPackProbe pack = ProbeOcrPack(GetExeDir());
    bool sysAvail = false;
    std::wstring sysName;
#ifndef UVZ_NO_PDFWINRT
    if (!g_systemOcrEngine) g_systemOcrEngine = CreateSystemOcrEngine();
    if (g_systemOcrEngine) {
        sysAvail = g_systemOcrEngine->Available();
        if (sysAvail) sysName = g_systemOcrEngine->DisplayName();
    }
#endif
    auto pref = static_cast<OcrVariantPref>(g_set.ocrVariant);
    g_ocrStatus = SummarizeOcrEngines(pack, sysAvail, sysName, pref);
    g_ocrStatusReady = true;
}

// 取活动变体对应的组件包引擎（按需创建；packDir 为程序目录下 ocrpack）。
PackOcrEngine* GetPackEngine(int variant) {
    std::unique_ptr<PackOcrEngine>& slot = variant == 5 ? g_packEngineV5 : g_packEngineV4;
    if (!slot) {
        slot = std::make_unique<PackOcrEngine>(GetExeDir() + L"\\ocrpack", variant,
                                               g_ocrStatus.pack.version);
    }
    return slot.get();
}

// 当前书的忽略区域（按书持久化；解析失败时视为空）。
std::vector<IgnoreRect> LoadCurrentIgnoreRects() {
    std::vector<IgnoreRect> regs;
    if (!g_bookPath.empty())
        ParseIgnoreRects(LoadOcrIgnoreForBook(g_iniPath, g_bookPath), regs);
    return regs;
}

const int kPipeWorkMax = 2048; // 显示路径工作图最长边

// 显示页序：双页分割开启时一源页展开为左右两显示页；g_cur 与全局页码口径
// 一律是显示页下标，源页口径只在 Book/目录/体检内部使用。
struct DispItem {
    int src = 0;
    int half = 0; // 0 整页 1 左半 2 右半
};
std::vector<DispItem> g_disp;

void RebuildDisp() {
    g_disp.clear();
    if (!g_book) return;
    bool split = PipeOn() && g_pipe.split;
    for (int i = 0; i < static_cast<int>(g_book->pages.size()); ++i) {
        if (split) {
            g_disp.push_back({i, 1});
            g_disp.push_back({i, 2});
        } else {
            g_disp.push_back({i, 0});
        }
    }
}
int DispCount() { return static_cast<int>(g_disp.size()); }
int DispSrc(int d) {
    return (d >= 0 && d < DispCount()) ? g_disp[static_cast<size_t>(d)].src : -1;
}
int SrcToDisp(int src) {
    for (int i = 0; i < DispCount(); ++i)
        if (g_disp[static_cast<size_t>(i)].src == src) return i;
    return -1;
}
std::wstring DispName(int d) {
    int s = DispSrc(d);
    if (s < 0 || !g_book) return L"";
    std::wstring n = g_book->pages[static_cast<size_t>(s)].name;
    int half = g_disp[static_cast<size_t>(d)].half;
    if (half == 1) n += L"（左）";
    else if (half == 2) n += L"（右）";
    return n;
}

// HBITMAP <-> PixImage（32bpp，行序自上而下，两边一致直拷）。
PixImage BitmapToPix(HBITMAP bmp, int w, int h) {
    PixImage img;
    if (!bmp || w <= 0 || h <= 0) return img;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    img.w = w;
    img.h = h;
    img.px.assign(static_cast<size_t>(w) * h, 0);
    HDC dc = GetDC(nullptr);
    GetDIBits(dc, bmp, 0, static_cast<UINT>(h), img.px.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    return img;
}

// premultiply=true 时按 alpha 预乘 RGB（GDI AlphaBlend 的 AC_SRC_ALPHA 约定）。
HBITMAP PixToBitmap(const PixImage& img, bool premultiply) {
    if (img.Empty()) return nullptr;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = img.w;
    bi.bmiHeader.biHeight = -img.h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) return nullptr;
    auto* dst = static_cast<uint32_t*>(bits);
    if (!premultiply) {
        std::memcpy(dst, img.px.data(), img.px.size() * 4);
    } else {
        for (size_t i = 0; i < img.px.size(); ++i) {
            uint32_t c = img.px[i];
            int a = static_cast<int>(c >> 24);
            int r = (static_cast<int>((c >> 16) & 0xFF) * a + 127) / 255;
            int g = (static_cast<int>((c >> 8) & 0xFF) * a + 127) / 255;
            int b = (static_cast<int>(c & 0xFF) * a + 127) / 255;
            dst[i] = (c & 0xFF000000u) | (static_cast<uint32_t>(r) << 16) |
                     (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
        }
    }
    return bmp;
}

bool GetSrcBitmapRaw(int src, HBITMAP& outBmp, int& outW, int& outH); // 实现在下方（原 GetPageBitmap）
bool ProbePageDimsRaw(int idx, int& outW, int& outH);                 // 实现在下方（WIC 探尺寸）

// 页面分析缓存（按源页；分析对象是旋转后的源图，与参数无关，换书/旋转时失效）。
std::map<int, PageAnalysis> g_analysis;
bool GetAnalysis(int src, PageAnalysis& out) {
    auto it = g_analysis.find(src);
    if (it != g_analysis.end()) {
        out = it->second;
        return out.valid;
    }
    PageAnalysis ana;
    HBITMAP bmp = nullptr;
    int w = 0, h = 0;
    if (GetSrcBitmapRaw(src, bmp, w, h) && bmp) {
        PixImage img = BitmapToPix(bmp, w, h);
        if (!img.Empty()) ana = AnalyzePage(DownscaleTo(img, 1400));
    }
    g_analysis[src] = ana;
    out = ana;
    return ana.valid;
}

// 处理结果缓存：源页级（分割前整页）与显示页级（半页）各一份 LRU。
std::map<int, BmpEntry> g_srcProcCache;
std::list<int> g_srcProcLru;
size_t g_srcProcBytes = 0;
const size_t kSrcProcMaxBytes = 96u * 1024 * 1024;
const size_t kSrcProcMaxPages = 6;
std::map<int, BmpEntry> g_dispProcCache;
std::list<int> g_dispProcLru;
size_t g_dispProcBytes = 0;
const size_t kDispProcMaxBytes = 96u * 1024 * 1024;
const size_t kDispProcMaxPages = 8;
std::map<int, int> g_spineCache; // 源页 -> 处理后整页坐标下的有效中缝（分割时写入）

// ---------- 显示管线异步通道（状态部分；投递/工作线程/完成处理在 GetSrcProcessed 后） ----------
// v1.0.0 真机 P0 的教训：管线开启时，连续布局逐页向 PipeDimsOf 要尺寸，旧
// PipeDimsOf 无条件现算整页分析（解码+纠斜/内容框/中缝三项检测），357 页的书
// 在 UI 线程上一口气算完整本——系统事件日志 Application Hang 1002、
// HangType=Unknown（UI 线程自陷长计算、非跨线程互等）正是此形。修法两条：
// ①布局取尺寸只偷看已缓存的分析，绝不在布局里现算（见 PipeDimsOf）；
// ②显示页图的处理投递到进程级专用工作线程（纯 PixImage 计算，不碰
// GDI/WIC/全局缓存），完成经 PostMessage 回 UI 线程入缓存并失效重绘；
// 未就绪期间绘制层先显示原图（强制透明除外，其 alpha 口径与原图不同，
// 未就绪时画占位）。同步全分辨率通道（打印/导出/另存）不受影响。
const UINT WM_PIPEPAGE_READY = WM_APP + 22;
struct PipeJob {
    int src = 0;
    uint64_t gen = 0;
    PipeParams params; // 投递时的参数快照（工作线程不读全局 g_pipe）
    PixImage img;      // 旋转后的源页像素（全尺寸），工作线程内降到工作尺寸
    bool prefetch = false; // 预取投递（窗口外时可被新窗口剪除；绘制投递永不剪）
};
struct PipeResult {
    int src = 0;
    uint64_t gen = 0;
    bool ok = false;
    PixImage img;     // 处理后的工作尺寸整页
    PageAnalysis ana; // 该页分析（与同步 GetAnalysis 同口径：全尺寸降 1400 分析）
    bool anaValid = false;
    int spine = -1; // 处理后坐标中缝（split 时有效）
};
std::atomic<uint64_t> g_pipeGen{0}; // 代次：ClearPipeCaches 时递增，过期结果一律丢弃
std::set<int> g_pipePending;        // 已投递未完成的源页（UI 线程）
std::set<int> g_pipeFailed;         // 本代次内处理失败的源页，不再重复投递（UI 线程）
// ---------- 完成合并应用（v1.1.0） ----------
// 热修后逐页完成逐页应用：滚动中处理图一页页当面换入、尺寸变化逐页重排，
// 观感糙。改为：完成结果先暂存，100ms 定时器批量应用（一次入缓存、一次
// 失效、至多一次重排）；裁边/分割引起的重排若赶上滚动进行中，延后到
// 滚动停顿（≥180ms 无滚动活动）再做（重排本身有锚点补偿保位）。
std::vector<PipeResult*> g_pipeApplyStash; // 已完成待合并应用的结果（UI 线程持有）
std::set<int> g_pipeStashed;               // 已完成未应用的源页（防重复投递/占位判定）
bool g_pipeApplyTimerOn = false;
bool g_pipeRelayoutPending = false; // 有一批尺寸变化的重排被滚动延后中
bool g_pipeRepaintPending = false;   // 有一批结果已入缓存、整帧重绘被滚动延后中
const UINT kPipeApplyTimer = 12;    // WM_TIMER id（9 = 全屏唤出工具栏）
DWORD g_lastScrollTick = 0;         // 最近一次滚动活动时刻（GetTickCount）
int g_scrollDir = 1;                // 最近阅读方向：+1 页增 / -1 页减（预取窗口偏向用）
std::deque<PipeJob*> g_pipeQueue;   // 待处理队列（互斥保护）
std::mutex g_pipeMutex;
std::condition_variable g_pipeCv;
void KickPipeJob(int src, bool prefetch = false); // 前置声明（实现在管线段）：投递一页的异步处理
void PrefetchPipeWindow(); // 前置声明（实现在翻页段）：按可见范围+方向预投递处理
bool PipeDimsOf(int src, int& procW, int& procH, int& spineX); // 前置声明（实现在管线段）
void RefreshView();        // 前置声明（实现在布局段）
void InvalidateViewContent(); // 前置声明（实现在布局段）：标后备缓冲帧失效后重绘
void InvalidateThumbs();   // 前置声明（实现在缩略图段）
void EraseScaledForPage(int dispPage); // 前置声明（实现在已缩放缓存段）
void EraseThumbEntry(int dispPage);    // 前置声明（实现在缩略图段）
void ResetThumbMetrics();              // 前置声明（实现在缩略图段）

void ClearPipeCaches() {
    for (auto& kv : g_srcProcCache)
        if (kv.second.bmp) DeleteObject(kv.second.bmp);
    for (auto& kv : g_dispProcCache)
        if (kv.second.bmp) DeleteObject(kv.second.bmp);
    g_srcProcCache.clear();
    g_srcProcLru.clear();
    g_srcProcBytes = 0;
    g_dispProcCache.clear();
    g_dispProcLru.clear();
    g_dispProcBytes = 0;
    g_analysis.clear();
    g_spineCache.clear();
    // 异步通道换代：在途/排队中的旧结果（旧参数/旧书/旧朝向）回来时一律作废，
    // 待处理与失败集合随代次清空（队列里的旧任务由工作线程按代次跳过）。
    g_pipeGen.fetch_add(1);
    g_pipePending.clear();
    g_pipeFailed.clear();
    // 合并应用暂存一并作废（结果对象由此处负责销毁），定时器停掉。
    for (PipeResult* r : g_pipeApplyStash) delete r;
    g_pipeApplyStash.clear();
    g_pipeStashed.clear();
    g_pipeRelayoutPending = false;
    g_pipeRepaintPending = false;
    if (g_pipeApplyTimerOn && g_main) KillTimer(g_main, kPipeApplyTimer);
    g_pipeApplyTimerOn = false;
}

void ProcCachePut(std::map<int, BmpEntry>& cache, std::list<int>& lru, size_t& bytes,
                  size_t maxBytes, size_t maxPages, int key, HBITMAP bmp, int w, int h) {
    BmpEntry e;
    e.bmp = bmp;
    e.w = w;
    e.h = h;
    e.bytes = static_cast<size_t>(w) * h * 4;
    auto old = cache.find(key);
    if (old != cache.end()) {
        if (old->second.bmp) DeleteObject(old->second.bmp);
        bytes -= old->second.bytes;
        lru.remove(key);
        cache.erase(old);
    }
    cache[key] = e;
    lru.push_front(key);
    bytes += e.bytes;
    while ((cache.size() > maxPages || bytes > maxBytes) && lru.size() > 1) {
        int k = lru.back();
        lru.pop_back();
        auto it = cache.find(k);
        if (it != cache.end()) {
            if (it->second.bmp) DeleteObject(it->second.bmp);
            bytes -= it->second.bytes;
            cache.erase(it);
        }
    }
}

bool ProcCacheGet(std::map<int, BmpEntry>& cache, std::list<int>& lru, int key, HBITMAP& out,
                  int& w, int& h) {
    auto it = cache.find(key);
    if (it == cache.end()) return false;
    lru.remove(key);
    lru.push_front(key);
    out = it->second.bmp;
    w = it->second.w;
    h = it->second.h;
    return out != nullptr;
}

void ProcCacheErase(std::map<int, BmpEntry>& cache, std::list<int>& lru, size_t& bytes, int key) {
    auto it = cache.find(key);
    if (it == cache.end()) return;
    if (it->second.bmp) DeleteObject(it->second.bmp);
    bytes -= it->second.bytes;
    cache.erase(it);
    lru.remove(key);
}

// 源页处理后（分割前）的整页位图（显示路径）。管线关时直通源图缓存。
// 管线开时不在 UI 线程现算：命中处理缓存直接返回；未命中只投递异步处理
// （KickPipeJob），本次先回原图顶上（处理完成的消息回来后自动换成处理图）；
// 强制透明时原图的 alpha 口径不对（纸面不是透明），未就绪返回未就绪、
// 由绘制层画占位。同步全分辨率处理在 RenderPageFullRes（打印/导出/另存），
// 不经此路。
bool GetSrcProcessed(int src, HBITMAP& out, int& w, int& h) {
    if (!PipeOn()) return GetSrcBitmapRaw(src, out, w, h);
    if (ProcCacheGet(g_srcProcCache, g_srcProcLru, src, out, w, h)) return true;
    KickPipeJob(src);
    if (g_pipe.forceAlpha) return false;
    return GetSrcBitmapRaw(src, out, w, h);
}

// ---------- 显示管线异步通道（工作线程/投递/完成处理） ----------
// 工作线程只做纯 PixImage 计算（imgpipe 全部函数无状态、无全局），不碰
// GDI/WIC/任何全局缓存；与 UI 线程之间只经互斥队列与 PostMessage 交接。
// 计算口径与旧同步实现逐项一致：分析在全尺寸源图降 1400 上做，处理在
// 降到 kPipeWorkMax 的工作图上做，中缝在处理后整页上检测。
void PipeWorkerMain() {
    for (;;) {
        PipeJob* job = nullptr;
        {
            std::unique_lock<std::mutex> lk(g_pipeMutex);
            g_pipeCv.wait(lk, [] { return !g_pipeQueue.empty(); });
            job = g_pipeQueue.front();
            g_pipeQueue.pop_front();
        }
        if (!job) continue;
        if (job->gen != g_pipeGen.load()) { // 投递后参数/书/朝向已变：整单作废
            delete job;
            continue;
        }
        auto* res = new PipeResult();
        res->src = job->src;
        res->gen = job->gen;
        PixImage img = std::move(job->img);
        if (!img.Empty()) {
            res->ana = AnalyzePage(DownscaleTo(img, 1400));
            res->anaValid = res->ana.valid;
            if (std::max(img.w, img.h) > kPipeWorkMax) img = DownscaleTo(img, kPipeWorkMax);
            ApplyPipe(img, job->params, res->anaValid ? &res->ana : nullptr);
            if (job->params.split) {
                // 中缝在处理后整页上检测（纠斜/裁边之后坐标才准）；检不出取中点，叠加手动偏移。
                std::vector<uint8_t> gray;
                ToGray(img, gray);
                int sp = DetectSpineX(gray, img.w, img.h);
                if (sp < 0) sp = img.w / 2;
                sp += job->params.splitOffset * img.w / 1000;
                res->spine = std::clamp(sp, 1, img.w - 1);
            }
            res->img = std::move(img);
            res->ok = !res->img.Empty();
        }
        delete job;
        if (!g_main || !PostMessageW(g_main, WM_PIPEPAGE_READY, 0,
                                     reinterpret_cast<LPARAM>(res)))
            delete res;
    }
}

void EnsurePipeWorker() {
    static bool started = false;
    if (started) return;
    started = true;
    // 双工作者：管线计算是纯 PixImage 函数（无状态、不碰 GDI/WIC/全局
    // 缓存），两条线程只经互斥队列与代次原子量交接，结果经 PostMessage
    // 回 UI 线程合并应用——并发不改变缓存/代次语义，只把吞吐翻倍，
    // 预取窗口（前 8/后 4 显示页）能在滚动间隙里更快备齐。
    std::thread(PipeWorkerMain).detach();
    std::thread(PipeWorkerMain).detach();
}

// 投递一页的异步处理（UI 线程）。已缓存/在途/已暂存待应用/已失败都不
// 重复投递；源图尚未就绪（如 PDF 异步渲染未落地）时不投递，绘制层
// 后续帧会再试。prefetch=true 的单子在预取窗口外移时可被剪除。
void KickPipeJob(int src, bool prefetch) {
    if (!PipeOn() || !g_book) return;
    if (g_pipePending.count(src) || g_pipeFailed.count(src) || g_pipeStashed.count(src)) return;
    if (g_srcProcCache.count(src)) return;
    HBITMAP raw = nullptr;
    int rw = 0, rh = 0;
    if (!GetSrcBitmapRaw(src, raw, rw, rh) || !raw) return;
    PixImage img = BitmapToPix(raw, rw, rh);
    if (img.Empty()) {
        g_pipeFailed.insert(src);
        return;
    }
    auto* job = new PipeJob();
    job->src = src;
    job->gen = g_pipeGen.load();
    job->params = g_pipe;
    job->img = std::move(img);
    job->prefetch = prefetch;
    g_pipePending.insert(src);
    EnsurePipeWorker();
    {
        std::lock_guard<std::mutex> lk(g_pipeMutex);
        g_pipeQueue.push_back(job);
    }
    g_pipeCv.notify_one();
}

// 显示页是否正等处理结果（绘制层占位判定用：在途或已完成待合并应用）。
bool PipePagePending(int dispPage) {
    if (!PipeOn()) return false;
    int src = DispSrc(dispPage);
    return src >= 0 && (g_pipePending.count(src) > 0 || g_pipeStashed.count(src) > 0);
}

// 异步处理完成（UI 线程，WM_PIPEPAGE_READY）：结果先暂存，由 100ms
// 定时器合并应用（见 ApplyPipeStash）——滚动中不再逐页当面换图、逐页
// 失效重绘。失败/过期在此即时了结（不进暂存）。
void OnPipePageReady(PipeResult* res) {
    if (!res) return;
    std::unique_ptr<PipeResult> guard(res);
    if (res->gen != g_pipeGen.load()) return; // 过期结果：安静丢弃（待处理集合已属新代次）
    g_pipePending.erase(res->src);
    if (!g_book) return;
    if (!res->ok) {
        g_pipeFailed.insert(res->src);
        return;
    }
    guard.release();
    g_pipeApplyStash.push_back(res);
    g_pipeStashed.insert(res->src);
    if (!g_pipeApplyTimerOn && g_main) {
        SetTimer(g_main, kPipeApplyTimer, 100, nullptr);
        g_pipeApplyTimerOn = true;
    }
}

// 合并应用一批完成结果：逐个入缓存（分析/中缝/处理图 + 衍生缓存擦除，
// 口径与旧逐页应用一致），整批只触发至多一次失效重绘；任一页尺寸
// 与布局估计不符（裁边/分割）时整批只重排一次——且若滚动正在进行，
// 重排延后到停顿点（g_pipeRelayoutPending，定时器后续拍补上）。
void ApplyPipeStash() {
    if (g_pipeApplyStash.empty() || !g_book) return;
    std::vector<PipeResult*> batch;
    batch.swap(g_pipeApplyStash);
    bool anyDims = false;
    for (PipeResult* res : batch) {
        std::unique_ptr<PipeResult> guard(res);
        g_pipeStashed.erase(res->src);
        if (res->gen != g_pipeGen.load()) continue; // 暂存期间换代：作废
        // 尺寸变更判定要在写入分析/处理缓存之前取估计值——布局当前用的正是估计口径。
        int ew = 0, eh = 0, esp = 0;
        bool haveEst = PipeDimsOf(res->src, ew, eh, esp);
        if (res->anaValid) g_analysis[res->src] = res->ana;
        if (res->spine >= 0) g_spineCache[res->src] = res->spine;
        HBITMAP bmp = PixToBitmap(res->img, g_pipe.forceAlpha);
        if (!bmp) {
            g_pipeFailed.insert(res->src);
            continue;
        }
        ProcCachePut(g_srcProcCache, g_srcProcLru, g_srcProcBytes, kSrcProcMaxBytes,
                     kSrcProcMaxPages, res->src, bmp, res->img.w, res->img.h);
        for (int d = 0; d < DispCount(); ++d) {
            if (DispSrc(d) != res->src) continue;
            ProcCacheErase(g_dispProcCache, g_dispProcLru, g_dispProcBytes, d);
            EraseScaledForPage(d);
            EraseThumbEntry(d);
        }
        if (g_pipe.crop) anyDims = anyDims || !haveEst || ew != res->img.w || eh != res->img.h;
        if (g_pipe.split) anyDims = anyDims || !haveEst || esp != res->spine;
    }
    if (anyDims) {
        ResetThumbMetrics(); // 缩略图条目高按新尺寸重算
        if (GetTickCount() - g_lastScrollTick < 180) {
            g_pipeRelayoutPending = true; // 滚动中：延后到停顿点（锚点补偿保位不回退）
        } else {
            g_pipeRelayoutPending = false;
            RefreshView(); // 重排（连续模式有锚点补偿，阅读位置不跳）
        }
    } else if (GetTickCount() - g_lastScrollTick < 180) {
        // 滚动中先记账：平移帧的新露条带会继续按当前缓存绘制（当面换图是
        // 既有口径），停顿点再整帧重绘把新旧条带统一成同一版本（见
        // InvalidateViewContent 的淡带根因说明）。
        g_pipeRepaintPending = true;
    } else {
        InvalidateViewContent();
    }
    InvalidateThumbs();
    PrefetchPipeWindow(); // 落地后顺势把预取窗口补齐（滚动方向前方的页提前备好）
}

// 100ms 合并定时器：应用暂存；被延后的重排在滚动停顿 ≥180ms 后补上；
// 无事可做时自停（下次有结果完成时由 OnPipePageReady 重新武装）。
void OnPipeApplyTimer() {
    ApplyPipeStash();
    if (g_pipeRelayoutPending && GetTickCount() - g_lastScrollTick >= 180) {
        g_pipeRelayoutPending = false;
        RefreshView();
    }
    if (g_pipeRepaintPending && GetTickCount() - g_lastScrollTick >= 180) {
        g_pipeRepaintPending = false;
        InvalidateViewContent(); // 滚动停顿：整帧按当前缓存重绘，新旧条带归一
    }
    if (g_pipeApplyStash.empty() && !g_pipeRelayoutPending && !g_pipeRepaintPending) {
        if (g_main) KillTimer(g_main, kPipeApplyTimer);
        g_pipeApplyTimerOn = false;
    }
}

// 处理后尺寸与中缝估计（不触发整页处理、不触发整页分析，供布局探尺寸）：
// 工作尺寸 -> 分析内容框映射 -> 中缝由分析中缝映射（与处理完成的实测
// 中缝可能差几个像素，半页位图本身用实测值裁切，布局仅差一个均匀缩放，可接受）。
// 分析只偷看缓存：布局是全书逐页调用的热路径，绝不能在这里现算分析——
// v1.0.0 曾在此无条件调用 GetAnalysis，管线一开、连续布局逐页解码+分析
// 整本书，UI 线程陷在长计算里被系统判「未响应」（HangType=Unknown）。
// 分析未就绪时按原图工作尺寸估算（中缝取中点、不裁边），处理完成的消息
// 回来后由 OnPipePageReady 比对实测尺寸、必要时重排修正。
bool PipeDimsOf(int src, int& procW, int& procH, int& spineX) {
    int rw = 0, rh = 0;
    {
        auto it = g_bmpCache.find(src);
        if (it != g_bmpCache.end()) {
            rw = it->second.w;
            rh = it->second.h;
        } else {
            int pw = 0, ph = 0;
            if (!ProbePageDimsRaw(src, pw, ph)) return false;
            if (g_rot % 2 == 1) {
                rw = ph;
                rh = pw;
            } else {
                rw = pw;
                rh = ph;
            }
        }
    }
    double ws = 1.0;
    int mx = std::max(rw, rh);
    if (mx > kPipeWorkMax) ws = static_cast<double>(kPipeWorkMax) / mx;
    int ww = std::max(1, static_cast<int>(rw * ws + 0.5));
    int wh = std::max(1, static_cast<int>(rh * ws + 0.5));
    procW = ww;
    procH = wh;
    spineX = ww / 2;
    PageAnalysis ana;
    bool haveAna = false;
    if (auto ait = g_analysis.find(src); ait != g_analysis.end() && ait->second.valid) {
        ana = ait->second; // 只偷看已缓存的分析（异步通道/对话框/全分辨率通道算好的）
        haveAna = true;
    }
    if (haveAna && ana.spineX >= 0 && ana.anaW > 0)
        spineX = static_cast<int>(ana.spineX * (static_cast<double>(ww) / ana.anaW) + 0.5);
    if (g_pipe.crop && haveAna && ana.hasCrop && ana.anaW > 0 && ana.anaH > 0) {
        double sx = static_cast<double>(ww) / ana.anaW;
        double sy = static_cast<double>(wh) / ana.anaH;
        int mxp = ww * g_pipe.cropMarginPct / 100;
        int myp = wh * g_pipe.cropMarginPct / 100;
        int x0 = std::clamp(static_cast<int>(ana.cropX * sx) - mxp, 0, ww - 1);
        int y0 = std::clamp(static_cast<int>(ana.cropY * sy) - myp, 0, wh - 1);
        int cw = static_cast<int>(ana.cropW * sx + 0.5) + 2 * mxp;
        int ch = static_cast<int>(ana.cropH * sy + 0.5) + 2 * myp;
        procW = std::clamp(cw, 1, ww - x0);
        procH = std::clamp(ch, 1, wh - y0);
        spineX -= x0;
    }
    spineX += g_pipe.splitOffset * procW / 1000;
    spineX = std::clamp(spineX, 1, std::max(1, procW - 1));
    return true;
}

// ---------- 已缩放页图缓存（当前显示尺寸的页图） ----------
// WM_PAINT 原先每帧都把全分辨率源图（动辄 1600×2300）用 HALFTONE 缩放一遍，
// 滚动一格＝整屏可见页全量重缩放一遍——这是连续滚动顿挫的主因。改为每页在
// 每个目标尺寸下只缩放一次并缓存，之后滚动/重绘命中缓存走 BitBlt，贵活只做一次。
// 失效策略：目标尺寸写进键，缩放比/窗口尺寸一变自然换键、旧条目靠 LRU 淘汰；
// 源图缓存清空时经 ClearBitmapCache 连带清空本缓存。预算沿用源图缓存的思路
// （字节上限＋条目上限双限），缩放图远小于源图，128MB 足够覆盖滚动局部性。
struct ScaledKey {
    int page = 0, w = 0, h = 0;
    bool operator<(const ScaledKey& o) const {
        if (page != o.page) return page < o.page;
        if (w != o.w) return w < o.w;
        return h < o.h;
    }
    bool operator==(const ScaledKey& o) const { return page == o.page && w == o.w && h == o.h; }
};
struct ScaledEntry {
    HBITMAP bmp = nullptr;
    size_t bytes = 0;
};
std::map<ScaledKey, ScaledEntry> g_scaledCache;
std::list<ScaledKey> g_scaledLru; // 前 = 最近使用
size_t g_scaledCacheBytes = 0;
const size_t kScaledCacheMaxBytes = 128u * 1024 * 1024;
const size_t kScaledCacheMaxPages = 24;

void ClearScaledCache() {
    for (auto& kv : g_scaledCache)
        if (kv.second.bmp) DeleteObject(kv.second.bmp);
    g_scaledCache.clear();
    g_scaledLru.clear();
    g_scaledCacheBytes = 0;
}

// 取某页在目标显示尺寸 (dw,dh) 下的位图（缓存所有，调用方不得删除）。
// 首次出现该尺寸时用 HALFTONE 从源图缩放一次并入缓存；失败返回 nullptr，
// 调用方退回直接 StretchBlt 源图（旧路径，行为不变）。
HBITMAP GetScaledBitmap(HDC refDc, int page, HBITMAP srcBmp, int sw, int sh, int dw, int dh) {
    if (!srcBmp || dw <= 0 || dh <= 0) return nullptr;
    ScaledKey key{page, dw, dh};
    auto it = g_scaledCache.find(key);
    if (it != g_scaledCache.end()) {
        g_scaledLru.remove(key);
        g_scaledLru.push_front(key);
        return it->second.bmp;
    }
    // 强制透明时缩放图必须是带 alpha 的 DIBSection 且走 AlphaBlend（源图已预乘）：
    // CreateCompatibleBitmap 的 alpha 通道不可靠，StretchBlt 也会把预乘结果搅坏。
    bool alpha = AlphaDisplay();
    HBITMAP scaled = nullptr;
    if (alpha) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = dw;
        bi.bmiHeader.biHeight = -dh;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        scaled = CreateDIBSection(refDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        // DIBSection 像素未初始化：先清零成全透明，AlphaBlend 才是以透明为底
        // 的正确预乘缩放（不清零会把随机垃圾当底色混进去）。
        if (scaled && bits)
            std::memset(bits, 0, static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4);
    } else {
        scaled = CreateCompatibleBitmap(refDc, dw, dh);
    }
    if (!scaled) return nullptr;
    HDC sdc = CreateCompatibleDC(refDc);
    HDC ddc = CreateCompatibleDC(refDc);
    if (!sdc || !ddc) {
        if (sdc) DeleteDC(sdc);
        if (ddc) DeleteDC(ddc);
        DeleteObject(scaled);
        return nullptr;
    }
    HGDIOBJ o1 = SelectObject(sdc, srcBmp);
    HGDIOBJ o2 = SelectObject(ddc, scaled);
    if (alpha) {
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        AlphaBlend(ddc, 0, 0, dw, dh, sdc, 0, 0, sw, sh, bf);
    } else {
        SetStretchBltMode(ddc, HALFTONE);
        SetBrushOrgEx(ddc, 0, 0, nullptr);
        StretchBlt(ddc, 0, 0, dw, dh, sdc, 0, 0, sw, sh, SRCCOPY);
    }
    SelectObject(sdc, o1);
    SelectObject(ddc, o2);
    DeleteDC(sdc);
    DeleteDC(ddc);
    ScaledEntry e;
    e.bmp = scaled;
    e.bytes = static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4;
    g_scaledCache[key] = e;
    g_scaledLru.push_front(key);
    g_scaledCacheBytes += e.bytes;
    while ((g_scaledCache.size() > kScaledCacheMaxPages || g_scaledCacheBytes > kScaledCacheMaxBytes) &&
           g_scaledLru.size() > 1) {
        ScaledKey old = g_scaledLru.back();
        g_scaledLru.pop_back();
        auto oit = g_scaledCache.find(old);
        if (oit != g_scaledCache.end()) {
            if (oit->second.bmp) DeleteObject(oit->second.bmp);
            g_scaledCacheBytes -= oit->second.bytes;
            g_scaledCache.erase(oit);
        }
    }
    return scaled;
}

// 擦除某显示页的全部已缩放图（源图版本变更时用：管线处理图到达后，
// 按原图缩放出的条目必须作废，否则绘制层会一直命中旧图）。
void EraseScaledForPage(int dispPage) {
    for (auto it = g_scaledCache.begin(); it != g_scaledCache.end();) {
        if (it->first.page != dispPage) {
            ++it;
            continue;
        }
        if (it->second.bmp) DeleteObject(it->second.bmp);
        g_scaledCacheBytes -= it->second.bytes;
        g_scaledLru.remove(it->first);
        it = g_scaledCache.erase(it);
    }
}

// ---------- 缩略图缓存 ----------
std::map<int, HBITMAP> g_thumbCache;
std::list<int> g_thumbLru;
const size_t kThumbCacheMax = 160;
std::vector<int> g_thumbItemH; // 每页缩略图条目高度（含标签）
int g_thumbTotalH = 0;
int g_thumbScroll = 0;

void ClearThumbCache() {
    for (auto& kv : g_thumbCache) DeleteObject(kv.second);
    g_thumbCache.clear();
    g_thumbLru.clear();
    g_thumbItemH.clear();
    g_thumbTotalH = 0;
    g_thumbScroll = 0;
}

// 擦除某显示页的缩略图（源图版本变更时用，理由同 EraseScaledForPage）。
void EraseThumbEntry(int dispPage) {
    auto it = g_thumbCache.find(dispPage);
    if (it == g_thumbCache.end()) return;
    if (it->second) DeleteObject(it->second);
    g_thumbCache.erase(it);
    g_thumbLru.remove(dispPage);
}

// 只重置条目度量（不动已缓存的缩略图与滚动位置）：处理后尺寸变化时，
// EnsureThumbMetrics 见尺寸表为空会按新尺寸重算条目高。
void ResetThumbMetrics() {
    g_thumbItemH.clear();
    g_thumbTotalH = 0;
}

// ---------- 布局 ----------
struct Placed {
    int page;
    int x, y, w, h; // 内容坐标（未缩放）
};
std::vector<Placed> g_layout;
int g_contentW = 0, g_contentH = 0;
double g_scale = 1.0;

// ---------- 工具 ----------
std::wstring TrimW(const std::wstring& s) {
    size_t b = s.find_first_not_of(L" \t\r\n");
    if (b == std::wstring::npos) return L"";
    size_t e = s.find_last_not_of(L" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::wstring GetDlgEditText(HWND hwnd, int id) {
    HWND e = GetDlgItem(hwnd, id);
    int n = GetWindowTextLengthW(e);
    std::wstring s(static_cast<size_t>(std::max(n, 0)) + 1, L'\0');
    if (n > 0) GetWindowTextW(e, s.data(), n + 1);
    s.resize(static_cast<size_t>(std::max(n, 0)));
    return s;
}

// ---------- WIC 解码 ----------
bool DecodePageImage(const std::vector<uint8_t>& bytes, HBITMAP& outBmp, int& outW, int& outH) {
    outBmp = nullptr;
    if (!g_wic || bytes.empty()) return false;
    IStream* stream = SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size()));
    if (!stream) return false;
    IWICBitmapDecoder* decoder = nullptr;
    HRESULT hr = g_wic->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    stream->Release();
    if (FAILED(hr) || !decoder) return false;
    IWICBitmapFrameDecode* frame = nullptr;
    hr = decoder->GetFrame(0, &frame);
    decoder->Release();
    if (FAILED(hr) || !frame) return false;
    IWICFormatConverter* conv = nullptr;
    hr = g_wic->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr) && conv) {
        hr = conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                              nullptr, 0.0, WICBitmapPaletteTypeCustom);
    }
    frame->Release();
    if (FAILED(hr) || !conv) { if (conv) conv->Release(); return false; }
    UINT w = 0, h = 0;
    conv->GetSize(&w, &h);
    if (w == 0 || h == 0) { conv->Release(); return false; }
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = static_cast<LONG>(w);
    bi.bmiHeader.biHeight = -static_cast<LONG>(h); // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) { conv->Release(); return false; }
    hr = conv->CopyPixels(nullptr, w * 4, w * 4 * h, static_cast<BYTE*>(bits));
    conv->Release();
    if (FAILED(hr)) { DeleteObject(bmp); return false; }
    outBmp = bmp;
    outW = static_cast<int>(w);
    outH = static_cast<int>(h);
    return true;
}

// 页图 DPI（状态栏读数用）：WIC 读文件元数据分辨率（JFIF 密度 / PNG
// pHYs / TIFF Resolution）；无元数据时 WIC 报 96——扫描页没有 96 DPI
// 的，视为未知。v3.1.5：未知不再按扫描惯例取 300（那是编造的数字，
// Mars：没有 dpi 就显示横杠）；归一化为 0 表示未知，调用方先试字节
// 解析兜底（ParseImageDpiFromBytes），仍无则状态栏显示 "-"。
// v3.1.4 修：96→未知的归一化必须在 WIC 值进缓存前做——否则
// ProbePageDimsRaw 顺带缓存的 96 会绕过 ProbePageDpiRaw 的归一化，
// 状态栏会直接显示 96dpi。
static void NormalizeUnknownDpi(double& dx, double& dy) {
    if (std::fabs(dx - 96.0) < 0.5 && std::fabs(dy - 96.0) < 0.5) {
        dx = dy = 0.0; // 未知
    }
}

// 仅探尺寸（不解码像素），连续/缩略图布局用。
bool ProbePageDimsRaw(int idx, int& outW, int& outH) {
    auto it = g_dimsCache.find(idx);
    if (it != g_dimsCache.end()) {
        outW = it->second.first;
        outH = it->second.second;
        return true;
    }
    if (g_book && g_book->ProbePageSize(static_cast<size_t>(idx), outW, outH)) {
        // 免解码尺寸（PDF 按 MediaBox×渲染 DPI 推算）：布局/缩略图度量
        // 逐页探尺寸时绝不触发整页渲染——这是打开大 PDF 不再卡死的关键。
        g_dimsCache[idx] = {outW, outH};
        double pdx = 0, pdy = 0;
        if (g_book->ProbePageDpi(static_cast<size_t>(idx), pdx, pdy))
            g_dpiCache[idx] = {pdx, pdy};
        return true;
    }
    if (!g_book || !g_wic) return false;
    std::vector<uint8_t> bytes;
    if (!g_book->ReadPage(static_cast<size_t>(idx), bytes) || bytes.empty()) return false;
    IStream* stream = SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size()));
    if (!stream) return false;
    IWICBitmapDecoder* decoder = nullptr;
    HRESULT hr = g_wic->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    stream->Release();
    if (FAILED(hr) || !decoder) return false;
    IWICBitmapFrameDecode* frame = nullptr;
    hr = decoder->GetFrame(0, &frame);
    decoder->Release();
    if (FAILED(hr) || !frame) return false;
    UINT w = 0, h = 0;
    frame->GetSize(&w, &h);
    // 顺带取文件元数据 DPI（状态栏读数用）：JFIF 密度 / PNG pHYs /
    // TIFF Resolution；无元数据时 WIC 报 96，见 NormalizeUnknownDpi。
    // WIC 无值时直接解析源字节兜底（JFIF/EXIF/pHYs），仍无则记未知
    // （0,0），与 ProbePageDpiRaw 同一口径。
    double fdx = 0, fdy = 0;
    if (SUCCEEDED(frame->GetResolution(&fdx, &fdy)) && fdx > 0 && fdy > 0)
        NormalizeUnknownDpi(fdx, fdy);
    if (fdx <= 0 || fdy <= 0) {
        double bx = 0, by = 0;
        if (ParseImageDpiFromBytes(bytes, bx, by)) {
            fdx = bx;
            fdy = by;
        } else {
            fdx = fdy = 0.0;
        }
    }
    g_dpiCache[idx] = {fdx, fdy};
    frame->Release();
    if (w == 0 || h == 0) return false;
    g_dimsCache[idx] = {static_cast<int>(w), static_cast<int>(h)};
    outW = static_cast<int>(w);
    outH = static_cast<int>(h);
    return true;
}

// 探页图 DPI（状态栏读数用）：优先用书源自报（PDF 为 150 渲染 DPI），
// 其次用 WIC 读文件元数据分辨率；无元数据时 WIC 报 96，归一化见
// NormalizeUnknownDpi（定义在 ProbePageDimsRaw 之前），再试字节解析
// 兜底（ParseImageDpiFromBytes）；仍无返回 false（未知，调用方显示
// 横杠 "-"）。v3.1.5：不再取 300。
bool ProbePageDpiRaw(int idx, double& dpiX, double& dpiY) {
    auto it = g_dpiCache.find(idx);
    if (it != g_dpiCache.end()) {
        dpiX = it->second.first;
        dpiY = it->second.second;
        return dpiX > 0 && dpiY > 0;
    }
    if (g_book) {
        double pdx = 0, pdy = 0;
        if (g_book->ProbePageDpi(static_cast<size_t>(idx), pdx, pdy) && pdx > 0 && pdy > 0) {
            g_dpiCache[idx] = {pdx, pdy};
            dpiX = pdx;
            dpiY = pdy;
            return true;
        }
    }
    if (!g_book || !g_wic) return false;
    std::vector<uint8_t> bytes;
    if (!g_book->ReadPage(static_cast<size_t>(idx), bytes) || bytes.empty()) return false;
    IStream* stream = SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size()));
    if (!stream) return false;
    IWICBitmapDecoder* decoder = nullptr;
    HRESULT hr = g_wic->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    stream->Release();
    if (FAILED(hr) || !decoder) return false;
    IWICBitmapFrameDecode* frame = nullptr;
    hr = decoder->GetFrame(0, &frame);
    decoder->Release();
    if (FAILED(hr) || !frame) return false;
    double dx = 0, dy = 0;
    bool has = SUCCEEDED(frame->GetResolution(&dx, &dy)) && dx > 0 && dy > 0;
    frame->Release();
    if (has) NormalizeUnknownDpi(dx, dy);
    if (dx <= 0 || dy <= 0) {
        // WIC 无元数据（报 96 或取不到）：直接解析源字节兜底。
        double bx = 0, by = 0;
        if (ParseImageDpiFromBytes(bytes, bx, by)) {
            dx = bx;
            dy = by;
        } else {
            dx = dy = 0.0;
        }
    }
    g_dpiCache[idx] = {dx, dy};
    dpiX = dx;
    dpiY = dy;
    return dx > 0 && dy > 0;
}

// 显示尺寸（参数为显示页下标）：管线关 = 源页解码尺寸（含旋转宽高互换）；
// 管线开 = 处理后尺寸（半页为对应半宽），优先取现成位图、否则按分析估计。
bool GetPageDims(int d, int& outW, int& outH) {
    int src = DispSrc(d);
    if (src < 0) src = d;
    if (!PipeOn()) {
        int w = 0, h = 0;
        auto it = g_bmpCache.find(src);
        if (it != g_bmpCache.end()) {
            outW = it->second.w;
            outH = it->second.h;
            return true;
        }
        if (!ProbePageDimsRaw(src, w, h)) return false;
        if (g_rot % 2 == 1) {
            outW = h;
            outH = w;
        } else {
            outW = w;
            outH = h;
        }
        return true;
    }
    int half = (d >= 0 && d < DispCount()) ? g_disp[static_cast<size_t>(d)].half : 0;
    if (half == 0) {
        auto it = g_srcProcCache.find(src);
        if (it != g_srcProcCache.end()) {
            outW = it->second.w;
            outH = it->second.h;
            return true;
        }
    } else {
        auto it = g_dispProcCache.find(d);
        if (it != g_dispProcCache.end()) {
            outW = it->second.w;
            outH = it->second.h;
            return true;
        }
    }
    int pw = 0, ph = 0, sp = 0;
    if (!PipeDimsOf(src, pw, ph, sp)) return false;
    auto sit = g_spineCache.find(src);
    if (sit != g_spineCache.end()) sp = sit->second;
    if (half == 1) {
        outW = sp;
        outH = ph;
    } else if (half == 2) {
        outW = pw - sp;
        outH = ph;
    } else {
        outW = pw;
        outH = ph;
    }
    return true;
}

// 像素级旋转（作用于显示，不改原图）。rotCW = 顺时针 90° 倍数 1..3。
HBITMAP RotateBitmapPixels(HBITMAP src, int w, int h, int rotCW, int& outW, int& outH) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    std::vector<uint32_t> px(static_cast<size_t>(w) * h);
    HDC dc = GetDC(nullptr);
    GetDIBits(dc, src, 0, static_cast<UINT>(h), px.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    outW = (rotCW % 2 == 1) ? h : w;
    outH = (rotCW % 2 == 1) ? w : h;
    BITMAPINFO bi2 = bi;
    bi2.bmiHeader.biWidth = outW;
    bi2.bmiHeader.biHeight = -outH;
    void* bits = nullptr;
    HBITMAP dst = CreateDIBSection(nullptr, &bi2, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dst) return nullptr;
    auto* d = static_cast<uint32_t*>(bits);
    for (int sy = 0; sy < h; ++sy) {
        for (int sx = 0; sx < w; ++sx) {
            int dx, dy;
            switch (rotCW) {
                case 1: dx = h - 1 - sy; dy = sx; break;        // 90° CW
                case 2: dx = w - 1 - sx; dy = h - 1 - sy; break; // 180°
                default: dx = sy; dy = w - 1 - sx; break;        // 270° CW
            }
            d[static_cast<size_t>(dy) * outW + dx] = px[static_cast<size_t>(sy) * w + sx];
        }
    }
    return dst;
}

// ---------- PDF 异步渲染（视图通道） ----------
// 视图取图不走同步 ReadPage：PDF 页渲染在专用渲染线程上排队完成，
// 本层只投递请求、接收完成消息、把 PNG 解码入既有位图缓存。布局尺寸
// 由 ProbePageSize 给出（不渲染），请求未完成时页面先白页占位，完成
// 后失效重绘贴图。导出/打印/全分辨率渲染仍走同步 ReadPage（其等待在
// 渲染服务一侧，单向依赖不构成跨线程互等——见 pdfwinrt.cpp 说明）。
const UINT WM_PDFPAGE_READY = WM_APP + 21;
struct PdfPendingInfo {
    int src = 0;
    int rot = 0;
    uint64_t bookGen = 0;
};
std::map<int, uint64_t> g_pdfPending;             // src -> cookie（在途）
std::map<uint64_t, PdfPendingInfo> g_pdfByCookie; // cookie -> 请求信息
std::set<int> g_pdfFailed; // 本书内渲染失败的源页（不再重试，避免绘制热循环）
uint64_t g_pdfBookGen = 0; // CloseBook 时递增，作废在途结果

void OnPdfRenderDone(uint64_t cookie) {
    // 渲染线程上调用：只投递消息，绝不在此碰 UI/缓存。
    if (g_main) PostMessageW(g_main, WM_PDFPAGE_READY, static_cast<WPARAM>(cookie), 0);
}

void KickPdfRender(int src) {
    if (!g_book) return;
    if (g_pdfPending.count(src) || g_pdfFailed.count(src)) return;
    uint64_t cookie = g_book->RequestPageAsync(static_cast<size_t>(src), &OnPdfRenderDone);
    if (cookie == 0) {
        g_pdfFailed.insert(src);
        return;
    }
    g_pdfPending[src] = cookie;
    PdfPendingInfo info;
    info.src = src;
    info.rot = g_rot;
    info.bookGen = g_pdfBookGen;
    g_pdfByCookie[cookie] = info;
}

// 页字节 -> 解码 -> 旋转 -> 入源页位图缓存。同步读链与 PDF 异步完成
// 共用同一落点，保证两条路径的缓存口径一致。
bool InsertRawBitmapFromBytes(int idx, const std::vector<uint8_t>& bytes) {
    HBITMAP bmp = nullptr;
    int w = 0, h = 0;
    if (!DecodePageImage(bytes, bmp, w, h)) return false;
    g_dimsCache[idx] = {w, h};
    if (g_rot != 0) {
        int rw = 0, rh = 0;
        HBITMAP rb = RotateBitmapPixels(bmp, w, h, g_rot, rw, rh);
        DeleteObject(bmp);
        if (!rb) return false;
        bmp = rb;
        w = rw;
        h = rh;
    }
    BmpEntry e;
    e.bmp = bmp;
    e.w = w;
    e.h = h;
    e.bytes = static_cast<size_t>(w) * h * 4;
    g_bmpCache[idx] = e;
    g_bmpLru.push_front(idx);
    g_bmpCacheBytes += e.bytes;
    while ((g_bmpCache.size() > kBmpCacheMaxPages || g_bmpCacheBytes > kBmpCacheMaxBytes) &&
           g_bmpLru.size() > 1) {
        EraseBmp(g_bmpLru.back());
    }
    return true;
}

// 取源页位图（解码+旋转，带 LRU 缓存）。管线处理在此之上（GetSrcProcessed）。
bool GetSrcBitmapRaw(int idx, HBITMAP& outBmp, int& outW, int& outH) {
    auto it = g_bmpCache.find(idx);
    if (it != g_bmpCache.end()) {
        g_bmpLru.remove(idx);
        g_bmpLru.push_front(idx);
        outBmp = it->second.bmp;
        outW = it->second.w;
        outH = it->second.h;
        return outBmp != nullptr;
    }
    if (!g_book) return false;
    if (g_book->AsyncRenderBacked()) {
        // 异步来源（PDF）：投递渲染请求后先返回未就绪，绘制层画占位；
        // 完成消息到达时 InsertRawBitmapFromBytes 入缓存并失效重绘。
        KickPdfRender(idx);
        return false;
    }
    std::vector<uint8_t> bytes;
    if (!g_book->ReadPage(static_cast<size_t>(idx), bytes)) return false;
    if (!InsertRawBitmapFromBytes(idx, bytes)) return false;
    return GetSrcBitmapRaw(idx, outBmp, outW, outH); // 刚入缓存，必命中
}

// 取显示页位图（布局/绘制/缩略图的统一入口）：整页 = 源页处理结果；
// 半页 = 处理后整页按实测中缝裁出的对应一半（独立缓存）。
// 处理图未就绪时（异步通道在途）：整页由 GetSrcProcessed 回原图顶上；
// 半页用原图降到工作尺寸、按估计中缝先切一半顶上（临时半页入半页缓存，
// 处理完成时被 OnPipePageReady 擦除、按实测中缝重切）。强制透明未就绪
// 时不回原图（alpha 口径不对），返回未就绪由绘制层画占位。
bool GetPageBitmap(int d, HBITMAP& outBmp, int& outW, int& outH) {
    int src = DispSrc(d);
    if (src < 0) return false;
    int half = (d >= 0 && d < DispCount()) ? g_disp[static_cast<size_t>(d)].half : 0;
    if (!PipeOn() || half == 0) return GetSrcProcessed(src, outBmp, outW, outH);
    if (ProcCacheGet(g_dispProcCache, g_dispProcLru, d, outBmp, outW, outH)) return true;
    HBITMAP full = nullptr;
    int fw = 0, fh = 0;
    if (ProcCacheGet(g_srcProcCache, g_srcProcLru, src, full, fw, fh) && full) {
        int sp = fw / 2;
        auto sit = g_spineCache.find(src);
        if (sit != g_spineCache.end()) sp = sit->second;
        PixImage img = BitmapToPix(full, fw, fh);
        if (img.Empty()) return false;
        PixImage halfImg = SplitHalf(img, sp, half == 1);
        // 强制透明时源图已预乘，半页直拷即可（再乘一次会发暗）。
        HBITMAP bmp = PixToBitmap(halfImg, false);
        if (!bmp) return false;
        ProcCachePut(g_dispProcCache, g_dispProcLru, g_dispProcBytes, kDispProcMaxBytes,
                     kDispProcMaxPages, d, bmp, halfImg.w, halfImg.h);
        outBmp = bmp;
        outW = halfImg.w;
        outH = halfImg.h;
        return true;
    }
    KickPipeJob(src);
    if (g_pipe.forceAlpha) return false;
    HBITMAP raw = nullptr;
    int rw = 0, rh = 0;
    if (!GetSrcBitmapRaw(src, raw, rw, rh) || !raw) return false;
    PixImage img = BitmapToPix(raw, rw, rh);
    if (img.Empty()) return false;
    if (std::max(rw, rh) > kPipeWorkMax) img = DownscaleTo(img, kPipeWorkMax);
    int sp = img.w / 2;
    int pw = 0, ph = 0, psp = 0;
    if (PipeDimsOf(src, pw, ph, psp)) sp = std::clamp(psp, 1, img.w - 1);
    PixImage halfImg = SplitHalf(img, sp, half == 1);
    HBITMAP bmp = PixToBitmap(halfImg, false);
    if (!bmp) return false;
    ProcCachePut(g_dispProcCache, g_dispProcLru, g_dispProcBytes, kDispProcMaxBytes,
                 kDispProcMaxPages, d, bmp, halfImg.w, halfImg.h);
    outBmp = bmp;
    outW = halfImg.w;
    outH = halfImg.h;
    return true;
}

// ---------- 前置声明（跨段互相引用） ----------
void UpdateStatus();
void UpdateScrollbars();
void RebuildLayout();
void GoToPage(int idx);
void SyncToolbarPageBox();
void SyncZoomCombo();
#ifdef UVZ_ZOOM_PROBE
static void ZoomProbeSample(const char* tag); // 定义在缩放组合框一节（调试探针）
#endif
void RefreshBookmarkList();
void InvalidateThumbs();
void LayoutMain();
void BuildToolbar();
void DoPipeDialog();
void DoExportImages();

// ---------- 状态栏 ----------
// 分栏：0 页码 / 1 页名 / 2 模式信息 / 3 右下角图片读数（v1.6.2）。
// 第 3 栏宽度按读数实测文本收窄、贴右边缘（右端留出尺寸握把位置），
// 随状态栏实际宽度重算（创建/DPI 变更/每次布局时调用），读数样式与
// 状态文字一致（同一状态栏控件缺省绘制）。
int g_statusReadoutW = 0; // 第 3 栏读数文本实测宽（像素），0 = 未量到

// 量第 3 栏读数文本宽（状态栏字体实测）：供 SetStatusParts 把第 3 栏
// 收窄到刚好容下读数。
int MeasureStatusReadout(const std::wstring& s) {
    if (s.empty() || !g_status) return 0;
    HFONT f = (HFONT)SendMessageW(g_status, WM_GETFONT, 0, 0);
    if (!f) f = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HDC hdc = GetDC(g_status);
    if (!hdc) return 0;
    HFONT of = (HFONT)SelectObject(hdc, f);
    SIZE sz{};
    GetTextExtentPoint32W(hdc, s.c_str(), static_cast<int>(s.size()), &sz);
    SelectObject(hdc, of);
    ReleaseDC(g_status, hdc);
    return sz.cx;
}

void SetStatusParts() {
    if (!g_status) return;
    RECT sr;
    GetClientRect(g_status, &sr);
    int sw = static_cast<int>(sr.right - sr.left);
    int p1 = Scale(420);
    // 第 3 栏宽 = 读数实测宽 + 右边距（尺寸握把宽 + 间隙）；未量到读数
    // 时沿用旧的固定 215。
    int grip = GetSystemMetrics(SM_CXVSCROLL) + Scale(8);
    int p3w = g_statusReadoutW > 0 ? g_statusReadoutW + grip : Scale(215);
    int p2 = std::max(p1 + Scale(60), sw - p3w);
    int parts[4] = {Scale(200), p1, p2, -1};
    SendMessageW(g_status, SB_SETPARTS, 4, reinterpret_cast<LPARAM>(parts));
}

void UpdateStatus() {
    if (!g_status) return;
    if (g_book && g_cur >= 0 && DispCount() > 0) {
        wchar_t buf[96];
        int total = DispCount();
        if (DualLayout()) {
            auto grp = DualGroupPages(DualGroupOfPage(g_cur, g_firstAlone), total, g_firstAlone);
            if (grp.size() == 2)
                swprintf_s(buf, L"第 %d-%d / %d 页", grp[0] + 1, grp[1] + 1, total);
            else
                swprintf_s(buf, L"第 %d / %d 页", g_cur + 1, total);
        } else {
            swprintf_s(buf, L"第 %d / %d 页", g_cur + 1, total);
        }
        SendMessageW(g_status, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(buf));
        std::wstring pname = DispName(g_cur);
        SendMessageW(g_status, SB_SETTEXTW, 1, reinterpret_cast<LPARAM>(pname.c_str()));
        // 缩放倍数只在工具栏缩放组合框里显示（单一出处），状态栏不再重复。
        std::wstring info = DualLayout() ? L"双页" : L"单页";
        if (ContScroll()) info += L" · 连续";
        if (g_rot != 0) info += L" · 旋转 " + std::to_wstring(g_rot * 90) + L"°";
        if (g_pipeOn) info += L" · 图像处理开"; // 全局处理开关的状态栏指示
        SendMessageW(g_status, SB_SETTEXTW, 2, reinterpret_cast<LPARAM>(info.c_str()));
        // 右下角图片读数（v1.6.2，对照原版）：首显页在全书完整图片序列
        // （Book::pages，8 段全含）中的序号/总数 + 该页图原生像素尺寸。
        // 尺寸走 ProbePageDimsRaw（源页原生口径：不经旋转/管线/缩放，
        // PDF 为 MediaBox×150 DPI 的渲染目标尺寸，与渲染产物逐像素一致）。
        // DPI 走 ProbePageDpiRaw（文件元数据；无元数据未知，读数显示横杠
        // "-"，PDF 取 150）。
        std::wstring readout;
        int fd = FirstShownPage(g_cur, total, DualLayout(), g_firstAlone);
        int src = DispSrc(fd);
        if (src >= 0) {
            int w = 0, h = 0;
            bool has = ProbePageDimsRaw(src, w, h);
            double dpiX = 0, dpiY = 0;
            ProbePageDpiRaw(src, dpiX, dpiY);
            readout = FormatImageReadout(src + 1, static_cast<int>(g_book->pages.size()),
                                         w, h, has, dpiX, dpiY);
        }
        // 读数变化时重算第 3 栏宽，使其贴紧右边缘。
        int rw = MeasureStatusReadout(readout);
        if (rw != g_statusReadoutW) {
            g_statusReadoutW = rw;
            SetStatusParts();
        }
        SendMessageW(g_status, SB_SETTEXTW, 3, reinterpret_cast<LPARAM>(readout.c_str()));
    } else {
        if (g_statusReadoutW != 0) {
            g_statusReadoutW = 0;
            SetStatusParts();
        }
        SendMessageW(g_status, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(L"就绪"));
        SendMessageW(g_status, SB_SETTEXTW, 1, reinterpret_cast<LPARAM>(L""));
        SendMessageW(g_status, SB_SETTEXTW, 2, reinterpret_cast<LPARAM>(L""));
        SendMessageW(g_status, SB_SETTEXTW, 3, reinterpret_cast<LPARAM>(L""));
    }
}

// ---------- 布局引擎 ----------
// 按当前显示模式把要展示的页排进内容坐标（未缩放），并算出缩放比。
void RebuildLayout() {
    // 连续模式锚点补偿：重排前先记下旧布局/旧缩放/旧滚动位置，重排后把
    // 锚点页钉回原屏幕位置——页尺寸估计被实测修正、尺寸来源切换等引起
    // 的行高变化不再让正在读的内容上下跳（补偿公式在 viewlogic，可测）。
    std::vector<AnchorPlaced> oldAnchor;
    double oldScale = g_scale;
    int oldScrollY = g_sy;
    bool wantAnchor = ContScroll() && g_sy > 0 && !g_layout.empty();
    if (wantAnchor) {
        oldAnchor.reserve(g_layout.size());
        for (const auto& pl : g_layout) oldAnchor.push_back({pl.page, pl.y, pl.h});
    }
    g_layout.clear();
    g_contentW = g_contentH = 0;
    if (!g_book || g_cur < 0 || DispCount() == 0 || !g_view) {
        g_scale = 1.0;
        SyncZoomCombo();
        return;
    }
    RECT rc;
    GetClientRect(g_view, &rc);
    int vw = std::max(1, static_cast<int>(rc.right - rc.left));
    int vh = std::max(1, static_cast<int>(rc.bottom - rc.top));
    int total = DispCount();
    const int GAP = 12;

    // 行模型：每行是阅读序的一组页（单页布局一行一页；双页布局一行一个
    // 对开组，组序由 viewlogic 的 DualGroup* 给出）。翻页方式只排当前行；
    // 连续方式把所有行纵向堆叠滚动——双页+连续即以对开页为行滚动。
    std::vector<std::vector<int>> rows;
    if (DualLayout()) {
        if (ContScroll()) {
            int gc = DualGroupCount(total, g_firstAlone);
            for (int g = 0; g < gc; ++g)
                rows.push_back(DualGroupPages(g, total, g_firstAlone));
        } else {
            rows.push_back(DualGroupPages(DualGroupOfPage(g_cur, g_firstAlone), total, g_firstAlone));
        }
    } else if (ContScroll()) {
        for (int i = 0; i < total; ++i) rows.push_back({i});
    } else {
        rows.push_back({g_cur});
    }
    std::map<int, std::pair<int, int>> dims;
    for (auto& row : rows)
        for (int p : row) {
            int w = 0, h = 0;
            if (!GetPageDims(p, w, h)) { w = 800; h = 1131; } // 探不到尺寸时用 A4 比例兜底
            dims[p] = {w, h};
        }

    if (ContScroll()) {
        std::vector<int> rowW(rows.size()), rowH(rows.size());
        int maxw = 0;
        for (size_t r = 0; r < rows.size(); ++r) {
            int wsum = 0, hmax = 0;
            for (size_t k = 0; k < rows[r].size(); ++k) {
                auto d = dims[rows[r][k]];
                wsum += d.first + (k ? GAP : 0);
                hmax = std::max(hmax, d.second);
            }
            rowW[r] = wsum;
            rowH[r] = hmax;
            maxw = std::max(maxw, wsum);
        }
        int y = 0;
        for (size_t r = 0; r < rows.size(); ++r) {
            int x0 = (maxw - rowW[r]) / 2; // 行在内容宽内居中
            // 行内各页 x：左起 = 阅读序自左向右；右起（双页）= 首页面占右侧槽位。
            // g_layout 始终按阅读序压入（滚动反推当前页按行首条目即阅读首页面）。
            std::vector<int> xs(rows[r].size(), x0);
            if (rows[r].size() == 2 && DualLayout() && g_flipRTL) {
                xs[0] = x0 + dims[rows[r][1]].first + GAP;
                xs[1] = x0;
            } else {
                int acc = x0;
                for (size_t k = 0; k < rows[r].size(); ++k) {
                    xs[k] = acc;
                    acc += dims[rows[r][k]].first + GAP;
                }
            }
            for (size_t k = 0; k < rows[r].size(); ++k) {
                auto d = dims[rows[r][k]];
                Placed pl;
                pl.page = rows[r][k];
                pl.w = d.first;
                pl.h = d.second;
                pl.x = xs[k];
                pl.y = y + (rowH[r] - d.second) / 2; // 行内垂直居中
                g_layout.push_back(pl);
            }
            y += rowH[r] + GAP;
        }
        g_contentW = maxw;
        g_contentH = rows.empty() ? 0 : y - GAP;
    } else if (rows[0].size() == 2) {
        int p1 = rows[0][0], p2 = rows[0][1];
        int w1 = dims[p1].first, h1 = dims[p1].second;
        int w2 = dims[p2].first, h2 = dims[p2].second;
        g_contentW = w1 + GAP + w2;
        g_contentH = std::max(h1, h2);
        Placed a, b;
        a.page = p1; a.w = w1; a.h = h1; a.y = (g_contentH - h1) / 2;
        b.page = p2; b.w = w2; b.h = h2; b.y = (g_contentH - h2) / 2;
        if (!g_flipRTL) { // 左起：第一页在左
            a.x = 0;
            b.x = w1 + GAP;
        } else { // 右起：第一页在右
            b.x = 0;
            a.x = w2 + GAP;
        }
        g_layout.push_back(a);
        g_layout.push_back(b);
    } else if (rows[0].size() == 1) {
        Placed pl;
        pl.page = rows[0][0];
        pl.x = pl.y = 0;
        pl.w = dims[pl.page].first;
        pl.h = dims[pl.page].second;
        g_layout.push_back(pl);
        g_contentW = pl.w;
        g_contentH = pl.h;
    }

    // 缩放比与工具栏缩放组合框共用 viewlogic 的 ComputeZoomScale（同一口径，
    // 含连续模式下适页/适高退化适宽、内容为空回 1.0）；夹取沿用 [0.02, 8.0]。
    double scale = ComputeZoomScale(static_cast<int>(g_zoom), ContScroll(), vw, vh,
                                    g_contentW, g_contentH, g_customScale);
    g_scale = std::clamp(scale, 0.02, 8.0);
    if (wantAnchor && ContScroll() && !g_layout.empty()) {
        std::vector<AnchorPlaced> newAnchor;
        newAnchor.reserve(g_layout.size());
        for (const auto& pl : g_layout) newAnchor.push_back({pl.page, pl.y, pl.h});
        double v = AnchorScrollY(oldAnchor, oldScale, oldScrollY, newAnchor, g_scale);
        if (v >= 0) g_sy = static_cast<int>(v + 0.5); // 上限由随后 UpdateScrollbars 夹取
    }
    SyncZoomCombo(); // 有效倍数（适系模式随窗口尺寸变）实时回显到组合框
}

void ComputeOrigin(int vw, int vh, int& ox, int& oy) {
    int dw = static_cast<int>(g_contentW * g_scale);
    int dh = static_cast<int>(g_contentH * g_scale);
    ox = dw <= vw ? (vw - dw) / 2 : -g_sx;
    oy = dh <= vh ? (vh - dh) / 2 : -g_sy;
}

void UpdateScrollbars() {
    if (!g_view) return;
    RECT rc;
    GetClientRect(g_view, &rc);
    int vw = rc.right - rc.left, vh = rc.bottom - rc.top;
    int dw = static_cast<int>(g_contentW * g_scale);
    int dh = static_cast<int>(g_contentH * g_scale);
    bool canX = dw > vw, canY = dh > vh;
    g_sx = std::clamp(g_sx, 0, std::max(0, dw - vw));
    g_sy = std::clamp(g_sy, 0, std::max(0, dh - vh));
    SCROLLINFO si{};
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = canX ? dw - 1 : 0;
    si.nPage = canX ? static_cast<UINT>(vw) : 0;
    si.nPos = g_sx;
    SetScrollInfo(g_view, SB_HORZ, &si, TRUE);
    si.nMax = canY ? dh - 1 : 0;
    si.nPage = canY ? static_cast<UINT>(vh) : 0;
    si.nPos = g_sy;
    SetScrollInfo(g_view, SB_VERT, &si, TRUE);
}

// ---------- 离屏后备缓冲（双缓冲） ----------
// WM_PAINT 若直接往窗口 DC 画，屏幕会先出现整幅背景色、再逐页盖上内容，
// 滚动时每步都把这个中间过程露给肉眼——即「一明一暗」的闪烁。改为全部
// 绘制先落离屏位图、最后一次 BitBlt 上屏，屏幕上只出现完整帧。
// 缓冲按客户区尺寸缓存复用，尺寸变了才重建。
struct BackBuffer {
    HBITMAP bmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    int w = 0, h = 0;
    // 返回已选入缓冲位图的内存 DC（失败返回 nullptr）；用完须 End()。
    HDC Begin(HDC refDc, int cw, int ch) {
        if (!bmp || w != cw || h != ch) {
            Reset();
            bmp = CreateCompatibleBitmap(refDc, cw, ch);
            if (!bmp) return nullptr;
            w = cw;
            h = ch;
        }
        HDC mem = CreateCompatibleDC(refDc);
        if (!mem) return nullptr;
        oldBmp = SelectObject(mem, bmp);
        return mem;
    }
    void End(HDC mem) {
        if (!mem) return;
        if (oldBmp) SelectObject(mem, oldBmp);
        oldBmp = nullptr;
        DeleteDC(mem);
    }
    void Reset() {
        if (bmp) DeleteObject(bmp);
        bmp = nullptr;
        oldBmp = nullptr;
        w = h = 0;
    }
};
static BackBuffer s_thumbBuf;
static BackBuffer s_viewBuf;    // 视图当前帧缓冲
static BackBuffer s_viewBufAlt; // 滚动平时时中转缓冲（与 s_viewBuf 乒乓交换）
// s_viewBuf 是否持有一张完整帧、以及该帧对应的内容原点（ComputeOrigin 口径）。
// 滚动平移后由 HandleScrollShift 维护；任何整帧失效（尺寸/布局/内容变化）清掉。
static bool s_frameValid = false;
static int s_frameOx = 0, s_frameOy = 0;

// 视图刷新一条龙：重排 -> 滚动条 -> 状态栏 -> 重绘。
void RefreshView() {
    RebuildLayout();
    UpdateScrollbars();
    UpdateStatus();
    s_frameValid = false; // 布局/内容已变，缓冲里的旧帧作废，下一帧全量渲染
    if (g_view) InvalidateRect(g_view, nullptr, FALSE); // 视图双缓冲全覆盖重绘，不请求系统擦除
    SyncToolbarPageBox();
}

// 缓冲内容失效：页图缓存内容已变（管线处理图落地、PDF 异步渲染落地），
// 但布局与原点没变时用。只调 InvalidateRect 是无效的——WM_PAINT 见
// s_frameValid 为真会直接把后备缓冲的旧帧上屏、不重渲内容。v1.1.0 真机
// 「淡带」根因正是于此：连续滚动中同一页的不同横条带在不同时刻分别按
// 原图（未处理，发淡）与处理图（浓黑）绘进同一帧缓冲，结果应用时又只
// 失效不标失效，混合帧被平移滚动一路带走、长期残留成一条笔直横带；
// 必须先标帧失效，下一帧才走 RenderViewContent 整帧按当前缓存重绘。
void InvalidateViewContent() {
    s_frameValid = false;
    if (g_view) InvalidateRect(g_view, nullptr, FALSE);
}

// 强制透明显示时的页底：0 棋盘格（16px 双灰格图案刷）/ 1 白 / 2 灰 / 3 黑。
void FillAlphaBackdrop(HDC dc, int x, int y, int w, int h, int bgMode) {
    RECT r{x, y, x + w, y + h};
    if (bgMode == 0) {
        static HBRUSH s_brush = nullptr;
        if (!s_brush) {
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = 16;
            bi.bmiHeader.biHeight = -16;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            void* bits = nullptr;
            HBITMAP tile = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (tile && bits) {
                auto* px = static_cast<uint32_t*>(bits);
                for (int yy = 0; yy < 16; ++yy)
                    for (int xx = 0; xx < 16; ++xx)
                        px[yy * 16 + xx] = ((xx / 8) + (yy / 8)) % 2 ? 0xFFC8C8C8u : 0xFFF2F2F2u;
                s_brush = CreatePatternBrush(tile);
                DeleteObject(tile);
            }
        }
        if (s_brush) {
            SetBrushOrgEx(dc, x, y, nullptr);
            FillRect(dc, &r, s_brush);
            return;
        }
    }
    COLORREF c = bgMode == 1 ? RGB(255, 255, 255)
                 : bgMode == 2 ? RGB(128, 128, 128)
                 : bgMode == 3 ? RGB(0, 0, 0)
                               : RGB(242, 242, 242);
    HBRUSH b = CreateSolidBrush(c);
    FillRect(dc, &r, b);
    DeleteObject(b);
}

// 把当前视图内容渲染进后备缓冲 buf（尺寸 cw×ch），只光栅化 clip 区。
// 页图优先走已缩放缓存 BitBlt（见 GetScaledBitmap），1:1 时直拷源图，
// 缓存生成失败才退回 HALFTONE StretchBlt。WM_PAINT 与滚动平移共用此路，
// 保证任何一帧的内容都由同一套逻辑产出。
void RenderViewContent(HDC buf, HDC refDc, int cw, int ch, const RECT& clip) {
    IntersectClipRect(buf, clip.left, clip.top, clip.right, clip.bottom);
    RECT rc{0, 0, cw, ch};
    HBRUSH bg = CreateSolidBrush(RGB(0x60, 0x60, 0x60));
    FillRect(buf, &rc, bg);
    DeleteObject(bg);
    if (!g_layout.empty()) {
        int ox = 0, oy = 0;
        ComputeOrigin(cw, ch, ox, oy);
        HDC src = CreateCompatibleDC(refDc);
        SetStretchBltMode(buf, HALFTONE);
        SetBrushOrgEx(buf, 0, 0, nullptr);
        for (const auto& pl : g_layout) {
            int dx = ox + static_cast<int>(pl.x * g_scale);
            int dy = oy + static_cast<int>(pl.y * g_scale);
            int dw = std::max(1, static_cast<int>(pl.w * g_scale + 0.5));
            int dh = std::max(1, static_cast<int>(pl.h * g_scale + 0.5));
            // 只处理与待绘区相交的页：滚动时待绘区只是新露出的条带，带外的页
            // 连位图查询都省掉（判定含 1px 页框余量）。
            if (dx + dw + 1 < clip.left || dy + dh + 1 < clip.top ||
                dx - 1 > clip.right || dy - 1 > clip.bottom) continue;
            HBITMAP bmp = nullptr;
            int bw = 0, bh = 0;
            if (!GetPageBitmap(pl.page, bmp, bw, bh) || !bmp) {
                if (g_book && (g_book->AsyncRenderBacked() || PipePagePending(pl.page))) {
                    // 异步渲染/管线处理未落地：白页占位（白底+页框），完成时失效重绘贴图。
                    RECT pr{dx, dy, dx + dw, dy + dh};
                    HBRUSH wb = CreateSolidBrush(RGB(255, 255, 255));
                    FillRect(buf, &pr, wb);
                    DeleteObject(wb);
                    RECT fr2{dx - 1, dy - 1, dx + dw + 1, dy + dh + 1};
                    FrameRect(buf, &fr2, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
                }
                continue;
            }
            RECT fr{dx - 1, dy - 1, dx + dw + 1, dy + dh + 1};
            FrameRect(buf, &fr, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            if (AlphaDisplay()) {
                // 强制透明：先铺所选底（棋盘格/白/灰/黑），再以预乘 alpha 混合上屏。
                FillAlphaBackdrop(buf, dx, dy, dw, dh, g_set.alphaBg);
                BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
                if (dw == bw && dh == bh) {
                    HGDIOBJ old = SelectObject(src, bmp);
                    AlphaBlend(buf, dx, dy, dw, dh, src, 0, 0, bw, bh, bf);
                    SelectObject(src, old);
                } else if (HBITMAP scaled = GetScaledBitmap(refDc, pl.page, bmp, bw, bh, dw, dh)) {
                    HGDIOBJ old = SelectObject(src, scaled);
                    AlphaBlend(buf, dx, dy, dw, dh, src, 0, 0, dw, dh, bf);
                    SelectObject(src, old);
                } else {
                    HGDIOBJ old = SelectObject(src, bmp);
                    AlphaBlend(buf, dx, dy, dw, dh, src, 0, 0, bw, bh, bf);
                    SelectObject(src, old);
                }
            } else if (dw == bw && dh == bh) {
                HGDIOBJ old = SelectObject(src, bmp);
                BitBlt(buf, dx, dy, dw, dh, src, 0, 0, SRCCOPY);
                SelectObject(src, old);
            } else if (HBITMAP scaled = GetScaledBitmap(refDc, pl.page, bmp, bw, bh, dw, dh)) {
                // 命中/生成已缩放页图：BitBlt 上屏，不再每帧 HALFTONE 重缩放。
                HGDIOBJ old = SelectObject(src, scaled);
                BitBlt(buf, dx, dy, dw, dh, src, 0, 0, SRCCOPY);
                SelectObject(src, old);
            } else {
                HGDIOBJ old = SelectObject(src, bmp);
                StretchBlt(buf, dx, dy, dw, dh, src, 0, 0, bw, bh, SRCCOPY);
                SelectObject(src, old);
            }
        }
        DeleteDC(src);
    }
    SelectClipRgn(buf, nullptr); // 复位裁剪，调用方后续操作不受条带裁剪影响
}

// 滚动后的帧平移（连续滚动顺滑的关键）：滚动只是把已画好的内容平移时，
// 在后备缓冲内部把上一帧 BitBlt 进中转缓冲的偏移位置（两个不同位图之间
// 的拷贝，行为完全确定），只把新露出的条带用 RenderViewContent 补画，
// 然后整窗失效——WM_PAINT 见缓冲已是当前原点的完整帧，只做一次 BitBlt
// 上屏。每格的绘制成本＝条带面积，与窗口大小无关；平移是内存位图整块
// 拷贝，无缩放参与。此前滚动走整窗失效，每格把全部可见页从全分辨率
// 源图 HALFTONE 重缩放一遍，面积与帧时都白白贵了一个窗口量级。
// 为什么不平移屏幕像素（ScrollWindowEx）：Wine 下实测它把像素带搬错位，
// 且错位带不在失效区内、后续绘制永远修不回来（2026-12-04 冒烟实证：
// 滚动数步后页面出现重复横带并长期残留）。缓冲内平移只用普通 BitBlt，
// 在 Wine 与真机上行为一致、可验证。
// oldOx/oldOy = 滚动前的内容原点（调用方在改 g_sx/g_sy 前用 ComputeOrigin 取）。
// 平移量为 0（已到尽头）时画面无变化、直接返回；平移量不小于窗口尺寸或
// 缓冲里没有完整旧帧时退回整窗失效＋下一帧全量渲染（仍走双缓冲＋不擦除）。
void HandleScrollShift(HWND hwnd, int oldOx, int oldOy) {
    g_lastScrollTick = GetTickCount(); // 滚动活动时刻（管线重排延后判定用）
    RECT rc;
    GetClientRect(hwnd, &rc);
    int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
    if (cw <= 0 || ch <= 0) return;
    int ox = 0, oy = 0;
    ComputeOrigin(cw, ch, ox, oy);
    int dx = oldOx - ox, dy = oldOy - oy;
    if (dx == 0 && dy == 0) return;
    int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    bool shifted = false;
    if (s_frameValid && s_frameOx == oldOx && s_frameOy == oldOy &&
        adx < cw && ady < ch && IsWindowVisible(hwnd)) {
        HDC dc = GetDC(hwnd);
        if (dc) {
            HDC srcB = s_viewBuf.Begin(dc, cw, ch);
            HDC dstB = s_viewBufAlt.Begin(dc, cw, ch);
            if (srcB && dstB) {
                // 中转缓冲先整幅填底色：重叠区随即被平移内容覆盖，露出条带
                // 随后由 RenderViewContent 完整重绘（其内部同样先填底色）。
                HBRUSH bg = CreateSolidBrush(RGB(0x60, 0x60, 0x60));
                FillRect(dstB, &rc, bg);
                DeleteObject(bg);
                // 内容在屏幕上的位移 = 原点位移 (ox-oldOx, oy-oldOy) = (-dx, -dy)：
                // 向下滚动时 oy 变小、内容上移，新帧第 r 行 = 旧帧第 r+dy 行。
                // （首版把目标/源偏移写反，平移方向整个颠倒，已由缓冲转储定位修正。）
                int mx = -dx, my = -dy;
                int amx = mx < 0 ? -mx : mx, amy = my < 0 ? -my : my;
                BitBlt(dstB, mx > 0 ? mx : 0, my > 0 ? my : 0, cw - amx, ch - amy,
                       srcB, mx < 0 ? -mx : 0, my < 0 ? -my : 0, SRCCOPY);
                // 新露出条带：单轴平移时是矩形一条；双轴（对角）平移时是
                // L 形——整幅横条 + 余下竖条，两笔补齐。旧实现只补 L 的角
                // 部小矩形，其余露出区留着底色，而 WM_PAINT 又把平移后的
                // 缓冲当完整帧直接上屏，残缺会长期留在画面上（错位残帧）。
                if (mx != 0 && my != 0) {
                    RECT hStrip{0, my > 0 ? 0 : ch - amy, cw, my > 0 ? my : ch};
                    RenderViewContent(dstB, dc, cw, ch, hStrip);
                    RECT vStrip{mx > 0 ? 0 : cw - amx, my > 0 ? my : 0,
                                mx > 0 ? mx : cw, my > 0 ? ch : ch - amy};
                    RenderViewContent(dstB, dc, cw, ch, vStrip);
                } else {
                    RECT strip{mx > 0 ? 0 : (mx < 0 ? cw - amx : 0),
                               my > 0 ? 0 : (my < 0 ? ch - amy : 0),
                               mx > 0 ? mx : cw, my > 0 ? my : ch};
                    RenderViewContent(dstB, dc, cw, ch, strip);
                }
                shifted = true;
            }
            if (dstB) s_viewBufAlt.End(dstB);
            if (srcB) s_viewBuf.End(srcB);
            ReleaseDC(hwnd, dc);
        }
    }
    if (shifted) {
        std::swap(s_viewBuf, s_viewBufAlt);
        s_frameOx = ox;
        s_frameOy = oy;
        // s_frameValid 保持 true：s_viewBuf 现在持有新原点的完整帧。
    } else {
        s_frameValid = false; // 下一帧走全量渲染
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

// 连续模式：由滚动位置反推当前页（取视口中线所在的页）。
void UpdateCurrentFromScroll() {
    if (!ContScroll() || g_layout.empty() || !g_view) return;
    RECT rc;
    GetClientRect(g_view, &rc);
    int vh = rc.bottom - rc.top;
    int ox = 0, oy = 0;
    ComputeOrigin(rc.right - rc.left, vh, ox, oy);
    double centerContentY = (vh / 2.0 - oy) / g_scale;
    int found = g_layout.back().page;
    for (const auto& pl : g_layout) {
        if (centerContentY < pl.y + pl.h) { found = pl.page; break; }
    }
    if (found != g_cur) {
        g_scrollDir = found > g_cur ? 1 : -1;
        g_cur = found;
        UpdateStatus();
        SyncToolbarPageBox();
        InvalidateThumbs();
        PrefetchPipeWindow(); // 滚动换页：预取窗口随新位置重建
    }
}

// ---------- 翻页 ----------
void GoToPage(int idx) {
#ifdef UVZ_ZOOM_PROBE
    ZoomProbeSample("GoToPage");
#endif
    if (!g_book || DispCount() == 0) return;
    idx = std::clamp(idx, 0, DispCount() - 1);
    if (g_cur >= 0 && idx != g_cur) g_scrollDir = idx > g_cur ? 1 : -1;
    g_cur = idx;
    if (ContScroll()) {
        RebuildLayout();
        for (const auto& pl : g_layout) {
            if (pl.page == idx) {
                g_sy = static_cast<int>(pl.y * g_scale);
                g_sx = 0;
                break;
            }
        }
    } else {
        g_sx = g_sy = 0;
    }
    RefreshView();
    InvalidateThumbs();
    PrefetchPipeWindow();
}

// 管线预取（v1.1.0）：以可见显示页为中心、按最近阅读方向偏置的窗口
// （顺向 8 页 / 逆向 4 页，单位显示页）提前投递处理，页面进入视野前
// 备好处理图，滚动中不再当面换图。投递优先序：可见页 -> 顺向 -> 逆向；
// 队列里已出窗口的旧预取单顺手剪除（绘制投递的单永不剪）。跳页/翻页/
// 滚动换页/一批结果落地时都会以新位置为中心重建本窗口。
void PrefetchPipeWindow() {
    if (!PipeOn() || !g_book || !g_view || g_layout.empty()) return;
    RECT vrc;
    GetClientRect(g_view, &vrc);
    int vw = vrc.right - vrc.left, vh = vrc.bottom - vrc.top;
    int ox = 0, oy = 0;
    ComputeOrigin(vw, vh, ox, oy);
    int firstVis = -1, lastVis = -1;
    for (const auto& pl : g_layout) {
        int top = oy + static_cast<int>(pl.y * g_scale);
        int bot = oy + static_cast<int>((pl.y + pl.h) * g_scale);
        if (bot > 0 && top < vh) {
            if (firstVis < 0) firstVis = pl.page;
            lastVis = pl.page;
        }
    }
    if (firstVis < 0) {
        if (g_cur < 0) return;
        firstVis = lastVis = g_cur;
    }
    int ahead = g_scrollDir >= 0 ? 8 : 4;
    int behind = g_scrollDir >= 0 ? 4 : 8;
    int lo = std::max(0, firstVis - behind);
    int hi = std::min(DispCount() - 1, lastVis + ahead);
    std::vector<int> order;
    std::set<int> seenSrc;
    auto push = [&](int d) {
        // 上限 10 个源页：投递要在 UI 线程解码源图（KickPipeJob 内），且源图
        // 缓存只有 16 页——预取过量会反过来挤掉正在看的页、造成新的卡顿。
        if (order.size() >= 10) return;
        int s = DispSrc(d);
        if (s >= 0 && seenSrc.insert(s).second) order.push_back(s);
    };
    for (int d = firstVis; d <= lastVis; ++d) push(d);
    for (int d = lastVis + 1; d <= hi; ++d) push(d);
    for (int d = firstVis - 1; d >= lo; --d) push(d);
    {
        std::lock_guard<std::mutex> lk(g_pipeMutex);
        std::set<int> want(order.begin(), order.end());
        std::deque<PipeJob*> kept;
        for (PipeJob* j : g_pipeQueue) {
            if (j->prefetch && !want.count(j->src)) {
                g_pipePending.erase(j->src);
                delete j;
            } else {
                kept.push_back(j);
            }
        }
        g_pipeQueue.swap(kept);
    }
    for (int s : order) KickPipeJob(s, true);
}

void ShowPage(int idx) { GoToPage(idx); }

void StepPage(int delta) {
    if (g_cur < 0 || !g_book) return;
    int total = DispCount();
    if (DualLayout()) {
        int grp = DualGroupOfPage(g_cur, g_firstAlone) + delta;
        grp = std::clamp(grp, 0, DualGroupCount(total, g_firstAlone) - 1);
        GoToPage(DualGroupStartPage(grp, g_firstAlone));
    } else {
        GoToPage(g_cur + delta);
    }
}

// 绕指定视图点缩放（鼠标点下的内容点保持不动）。
void ZoomAtPoint(POINT pt, double newScale) {
    if (!g_view || g_contentW <= 0) return;
    newScale = std::clamp(newScale, 0.05, 8.0);
    RECT rc;
    GetClientRect(g_view, &rc);
    int vw = rc.right - rc.left, vh = rc.bottom - rc.top;
    int ox = 0, oy = 0;
    ComputeOrigin(vw, vh, ox, oy);
    double cx = (pt.x - ox) / g_scale;
    double cy = (pt.y - oy) / g_scale;
    g_zoom = ZoomMode::Custom;
    g_customScale = newScale;
    RebuildLayout(); // g_scale 随之更新（Custom 口径）
    int dw = static_cast<int>(g_contentW * g_scale);
    int dh = static_cast<int>(g_contentH * g_scale);
    g_sx = dw <= vw ? 0 : static_cast<int>(cx * g_scale - pt.x);
    g_sy = dh <= vh ? 0 : static_cast<int>(cy * g_scale - pt.y);
    RefreshView();
}

void ZoomStep(double factor) {
    if (!g_view) return;
    RECT rc;
    GetClientRect(g_view, &rc);
    POINT center{(rc.right - rc.left) / 2, (rc.bottom - rc.top) / 2};
    ZoomAtPoint(center, g_scale * factor);
}

void SetRotation(int rotCW) {
    int nr = ((rotCW % 4) + 4) % 4;
    if (nr == g_rot) return;
    g_rot = nr;
    ClearBitmapCache();
    ClearThumbCache();
    RefreshView();
    InvalidateThumbs();
}

// ---------- 对话框模板工具（内存模板，沿用第一块） ----------
struct TemplateBuilder {
    std::vector<BYTE> b;
    void Align() { while (b.size() % 4) b.push_back(0); }
    void W(WORD v) { b.push_back(static_cast<BYTE>(v & 0xFF)); b.push_back(static_cast<BYTE>(v >> 8)); }
    void D(DWORD v) { W(static_cast<WORD>(v & 0xFFFF)); W(static_cast<WORD>(v >> 16)); }
    void S(const wchar_t* s) { while (*s) W(static_cast<WORD>(*s++)); W(0); }
    void Item(DWORD style, short x, short y, short cx, short cy, WORD id,
              WORD clsAtom, const wchar_t* text) {
        Align();
        D(style); D(0);
        W(static_cast<WORD>(x)); W(static_cast<WORD>(y));
        W(static_cast<WORD>(cx)); W(static_cast<WORD>(cy));
        W(id);
        W(0xFFFF); W(clsAtom);
        S(text);
        W(0);
    }
};

void BeginDlgTemplate(TemplateBuilder& t, const wchar_t* title, short cx, short cy, WORD cdit) {
    t.D(WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_SETFONT);
    t.D(0);
    t.W(cdit);
    t.W(0); t.W(0); t.W(cx); t.W(cy);
    t.W(0);
    t.W(0);
    t.S(title);
    t.W(9); t.S(L"MS Shell Dlg");
}

// ---------- 弹窗居中（v1.4.2 通则：所有弹窗在主窗口所在屏正中央弹出） ----------
// Judy 真机指出 v1.4.1 关于框贴在屏幕左上弹出，立通则：阅读器所有弹窗
// 弹出时都要在屏幕正中央。定位依据：优先参考窗口（对话框的所有者 /
// MessageBox 的父窗口），须可见且非最小化；不可用时退到主窗口；再不
// 可用退主显示器。按依据窗口所在显示器的**工作区**（rcWork，不含任
// 务栏）正中央计算，对话框大于工作区时钳回左上。只改位置，尺寸、内
// 容与行为一律不动。接入面：自建对话框在 WM_INITDIALOG 首行调用
// CenterDialog(hwnd)；MessageBox 无 WM_INITDIALOG 可挂，经 MsgBox()
// 的 CBT 钩子接入；系统通用对话框（打开/另存/打印）经各自钩子接入。
void CenterDialog(HWND dlg, HWND refHint = nullptr) {
    HWND ref = refHint;
    if (!ref || !IsWindowVisible(ref) || IsIconic(ref))
        ref = GetWindow(dlg, GW_OWNER);
    if ((!ref || !IsWindowVisible(ref) || IsIconic(ref)) && g_main &&
        IsWindowVisible(g_main) && !IsIconic(g_main))
        ref = g_main;
    HMONITOR mon = ref ? MonitorFromWindow(ref, MONITOR_DEFAULTTONEAREST)
                       : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return;
    RECT wr{};
    if (!GetWindowRect(dlg, &wr)) return;
    int w = wr.right - wr.left, h = wr.bottom - wr.top;
    int aw = mi.rcWork.right - mi.rcWork.left, ah = mi.rcWork.bottom - mi.rcWork.top;
    int x = mi.rcWork.left + (aw - w) / 2, y = mi.rcWork.top + (ah - h) / 2;
    if (x < mi.rcWork.left) x = mi.rcWork.left;
    if (y < mi.rcWork.top) y = mi.rcWork.top;
    if (x + w > mi.rcWork.right) x = std::max(mi.rcWork.left, mi.rcWork.right - w);
    if (y + h > mi.rcWork.bottom) y = std::max(mi.rcWork.top, mi.rcWork.bottom - h);
    SetWindowPos(dlg, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// MessageBox 居中：系统消息框不发 WM_INITDIALOG，只能靠 CBT 钩子在
// 窗口激活瞬间（HCBT_ACTIVATE，此时框体已定尺寸、尚未显示）居中，
// 随即卸钩。钩子只活在一次 MsgBox 调用期间、限本线程。
HHOOK g_centerMsgHook = nullptr;
HWND g_centerMsgRef = nullptr;
LRESULT CALLBACK CenterMsgCbtProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HCBT_ACTIVATE && wp) {
        CenterDialog(reinterpret_cast<HWND>(wp), g_centerMsgRef);
        if (g_centerMsgHook) {
            UnhookWindowsHookEx(g_centerMsgHook);
            g_centerMsgHook = nullptr;
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

int MsgBox(HWND parent, const wchar_t* text, const wchar_t* caption, UINT type) {
    g_centerMsgRef = parent;
    g_centerMsgHook =
        SetWindowsHookExW(WH_CBT, CenterMsgCbtProc, nullptr, GetCurrentThreadId());
    int r = ::MessageBoxW(parent, text, caption, type);
    if (g_centerMsgHook) {
        UnhookWindowsHookEx(g_centerMsgHook);
        g_centerMsgHook = nullptr;
    }
    g_centerMsgRef = nullptr;
    return r;
}

// 系统通用对话框（打开/另存）居中：Explorer 式钩子收到 CDN_INITDONE
// 时把钩子对话框的父窗口（即真正的通用对话框）居中，并投递一条自定
// 义消息在初始化链走完后再校正一次——comdlg 在 INITDONE 之后仍可能
// 按其保存/默认位置重布一次（Wine 实测初版只挂 INITDONE 被它盖掉），
// 投递消息在模态循环开始后才派发，落点必在系统布位之后。
UINT_PTR CALLBACK CenterOfnHookProc(HWND hwnd, UINT msg, WPARAM, LPARAM lp) {
    if (msg == WM_NOTIFY) {
        auto* nm = reinterpret_cast<OFNOTIFYW*>(lp);
        if (nm && nm->hdr.code == CDN_INITDONE) {
            CenterDialog(GetParent(hwnd));
            PostMessageW(hwnd, WM_APP + 42, 0, 0);
        }
    } else if (msg == WM_APP + 42) {
        CenterDialog(GetParent(hwnd));
    }
    return 0;
}

// 系统打印对话框居中：打印钩子收到 WM_INITDIALOG 时居中（hwnd 即对
// 话框本体），同样投递一条延迟校正防系统在初始化后段重布；返回 0
// 让系统继续默认初始化。
UINT_PTR CALLBACK CenterPrintHookProc(HWND hwnd, UINT msg, WPARAM, LPARAM) {
    if (msg == WM_INITDIALOG) {
        CenterDialog(hwnd);
        PostMessageW(hwnd, WM_APP + 43, 0, 0);
    } else if (msg == WM_APP + 43) {
        CenterDialog(hwnd);
    }
    return 0;
}

// 通用单行输入对话框（加书签命名 / 书签改名共用）。
std::wstring g_inputText;
std::wstring g_inputLabel;

INT_PTR CALLBACK InputDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd);
            SetDlgItemTextW(hwnd, 1000, g_inputLabel.c_str());
            SetDlgItemTextW(hwnd, 1001, g_inputText.c_str());
            SendDlgItemMessageW(hwnd, 1001, EM_SETSEL, 0, -1);
            SetFocus(GetDlgItem(hwnd, 1001));
            return FALSE;
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK) {
                g_inputText = GetDlgEditText(hwnd, 1001);
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) { EndDialog(hwnd, 0); return TRUE; }
            break;
    }
    return FALSE;
}

bool PromptInput(HWND parent, const wchar_t* title, const wchar_t* label, std::wstring& inOut) {
    g_inputText = inOut;
    g_inputLabel = label;
    TemplateBuilder t;
    BeginDlgTemplate(t, title, 260, 76, 4);
    t.Item(WS_CHILD | WS_VISIBLE, 8, 8, 244, 10, 1000, 0x0082, L"");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 8, 22, 244, 13, 1001, 0x0081, L"");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 96, 52, 70, 16, IDOK, 0x0080, L"确定");
    t.Item(WS_CHILD | WS_VISIBLE, 176, 52, 70, 16, IDCANCEL, 0x0080, L"取消");
    INT_PTR r = DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                        parent, InputDlgProc, 0);
    if (r != IDOK) return false;
    inOut = g_inputText;
    return true;
}

// ---------- 密码输入对话框（加密包打开时） ----------
std::wstring g_pwdLabel;
std::wstring g_pwdText;
bool g_pwdSave = false;

INT_PTR CALLBACK PasswordDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd);
            SetDlgItemTextW(hwnd, 1000, g_pwdLabel.c_str());
            SetFocus(GetDlgItem(hwnd, 1001));
            return FALSE;
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK) {
                g_pwdText = GetDlgEditText(hwnd, 1001);
                g_pwdSave = IsDlgButtonChecked(hwnd, 1002) == BST_CHECKED;
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) { EndDialog(hwnd, 0); return TRUE; }
            break;
    }
    return FALSE;
}

// 询问 ZipCrypto 密码；成功返回 true 并填 outText/outSave。
bool PromptPassword(HWND parent, const std::wstring& label, std::wstring& outText,
                    bool& outSave) {
    g_pwdLabel = label;
    g_pwdText.clear();
    g_pwdSave = false;
    TemplateBuilder t;
    BeginDlgTemplate(t, L"输入密码", 280, 92, 5);
    t.Item(WS_CHILD | WS_VISIBLE, 8, 8, 264, 20, 1000, 0x0082, L"");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_PASSWORD | ES_AUTOHSCROLL, 8, 30, 264, 13,
           1001, 0x0081, L"");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 8, 48, 160, 12, 1002, 0x0080,
           L"保存到密码表");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 116, 68, 70, 16, IDOK, 0x0080, L"确定");
    t.Item(WS_CHILD | WS_VISIBLE, 196, 68, 70, 16, IDCANCEL, 0x0080, L"取消");
    INT_PTR r = DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                        parent, PasswordDlgProc, 0);
    if (r != IDOK) return false;
    outText = g_pwdText;
    outSave = g_pwdSave;
    return true;
}

// ---------- 关于对话框（v1.4.1 PDFgear 式样，代 MessageBox；v1.4.2 补版权/邮箱行） ----------
// 居中排版：大号程序图标（FolioZ，96px 档）→ 大字应用名 → 版本（取
// kAppVersion 单一来源）→ 支持格式行 → 版权行 → 署名行 → 邮箱行 →
// 底部居中蓝色实心「确定」按钮（自绘；Enter/Esc/点按均可关闭）。标
// 题用大号字、不加粗（全程序不加粗口径针对常规控件；此框标题按
// PDFgear 式样以字号取势）。度量走 Scale() 随 DPI；其余文本用统一
// 雅黑 UI。弹出位置走 v1.4.2 居中通则（WM_INITDIALOG 首行 CenterDialog）。
HFONT g_aboutTitleFont = nullptr;
HICON g_aboutIcon = nullptr;

INT_PTR CALLBACK AboutDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_INITDIALOG: {
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd);
            // 图标：从程序图标资源按 96px 档加载（app.ico 内含大档，
            // LoadImage 取最接近档缩放），静态控件按物理像素居中落位。
            g_aboutIcon = static_cast<HICON>(LoadImageW(
                g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON, Scale(96), Scale(96),
                LR_DEFAULTCOLOR));
            HWND ico = GetDlgItem(hwnd, 1000);
            if (g_aboutIcon)
                SendMessageW(ico, STM_SETICON, reinterpret_cast<WPARAM>(g_aboutIcon), 0);
            RECT crc;
            GetClientRect(hwnd, &crc);
            SetWindowPos(ico, nullptr, (crc.right - crc.left - Scale(96)) / 2, Scale(16),
                         Scale(96), Scale(96), SWP_NOZORDER);
            // 标题大字（仅此框；不加粗）。
            g_aboutTitleFont = CreateFontW(
                -Scale(21), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
            if (g_aboutTitleFont)
                SendDlgItemMessageW(hwnd, 1001, WM_SETFONT,
                                    reinterpret_cast<WPARAM>(g_aboutTitleFont), TRUE);
            wchar_t ver[64];
            swprintf_s(ver, L"版本：%s", kAppVersion);
            SetDlgItemTextW(hwnd, 1002, ver);
            SetFocus(GetDlgItem(hwnd, IDOK));
            return FALSE;
        }
        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lp);
            if (dis->CtlID != IDOK) return FALSE;
            bool pressed = (dis->itemState & ODS_SELECTED) != 0;
            COLORREF bg = pressed ? RGB(0x0A, 0x4C, 0xB4) : RGB(0x0B, 0x57, 0xD0);
            HBRUSH br = CreateSolidBrush(bg);
            HPEN pen = CreatePen(PS_SOLID, 1, bg);
            HGDIOBJ ob = SelectObject(dis->hDC, br), op = SelectObject(dis->hDC, pen);
            int rr = Scale(6);
            RoundRect(dis->hDC, dis->rcItem.left, dis->rcItem.top, dis->rcItem.right,
                      dis->rcItem.bottom, rr, rr);
            SelectObject(dis->hDC, ob);
            SelectObject(dis->hDC, op);
            DeleteObject(br);
            DeleteObject(pen);
            HFONT old = nullptr;
            if (g_uiFont) old = static_cast<HFONT>(SelectObject(dis->hDC, g_uiFont));
            SetBkMode(dis->hDC, TRANSPARENT);
            SetTextColor(dis->hDC, RGB(0xFF, 0xFF, 0xFF));
            wchar_t label[16];
            GetDlgItemTextW(hwnd, IDOK, label, 16);
            RECT tr = dis->rcItem;
            DrawTextW(dis->hDC, label, -1, &tr,
                      DT_CENTER | DT_SINGLELINE | DT_VCENTER);
            if (old) SelectObject(dis->hDC, old);
            return TRUE;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK) { EndDialog(hwnd, IDOK); return TRUE; }
            if (LOWORD(wp) == IDCANCEL) { EndDialog(hwnd, 0); return TRUE; }
            break;
        case WM_DESTROY:
            if (g_aboutTitleFont) { DeleteObject(g_aboutTitleFont); g_aboutTitleFont = nullptr; }
            if (g_aboutIcon) { DestroyIcon(g_aboutIcon); g_aboutIcon = nullptr; }
            break;
    }
    return FALSE;
}

void ShowAboutDialog(HWND parent) {
    TemplateBuilder t;
    BeginDlgTemplate(t, L"关于", 252, 205, 8);
    t.Item(WS_CHILD | WS_VISIBLE | SS_ICON, 93, 8, 66, 40, 1000, 0x0082, L"");
    t.Item(WS_CHILD | WS_VISIBLE | SS_CENTER, 8, 60, 236, 16, 1001, 0x0082,
           L"FolioZ");
    t.Item(WS_CHILD | WS_VISIBLE | SS_CENTER, 8, 84, 236, 11, 1002, 0x0082, L"");
    t.Item(WS_CHILD | WS_VISIBLE | SS_CENTER, 8, 103, 236, 13, 1003, 0x0082,
           L"支持 UVZ/ZIP 包、PDF、TIFF 与 PDG 散页文件夹。");
    t.Item(WS_CHILD | WS_VISIBLE | SS_CENTER, 8, 124, 236, 11, 1004, 0x0082,
           L"By Brianvinzhu");
    t.Item(WS_CHILD | WS_VISIBLE | SS_CENTER, 8, 142, 236, 11, 1006, 0x0082,
           L"Email：sccdhaike@gmail.com");
    t.Item(WS_CHILD | WS_VISIBLE | SS_CENTER, 8, 160, 236, 11, 1005, 0x0082,
           L"Copyright © 2026 FolioZ. All rights reserved.");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON | BS_OWNERDRAW, 86, 178, 80, 17,
           IDOK, 0x0080, L"确定");
    DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                            parent, AboutDlgProc, 0);
}

// 宽串（UTF-16）→ 本地代码页窄串（ZipCrypto 密码按字节口径，与打包工具一致）。
std::string WideToAcp(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_ACP, 0, w.data(), static_cast<int>(w.size()),
                                nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(std::max(0, n)), '\0');
    if (n > 0)
        WideCharToMultiByte(CP_ACP, 0, w.data(), static_cast<int>(w.size()), s.data(), n,
                            nullptr, nullptr);
    return s;
}

std::wstring AcpToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(0, n)), L'\0');
    if (n > 0)
        MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

// ---------- 目录树长标题换行 ----------
// 对照 原版阅读器：长标题折成 2~3 行完整显示，短条目仍占 1 行。
// TreeView 原生只画单行文本，长标题会被截断。做法：
//   1) 树加 TVS_NONEVENHEIGHT（逐项变高 iIntegral 在真机上以此风格为准），
//      再加 TVS_NOHSCROLL（折行后文本不再需要横向滚动）；
//   2) 每项按当前树宽算折行数，写 TVITEMEX.iIntegral（行数；行高 = 树标准
//      行高，DrawText 折行行距 = 字体行高，行数×标准行高恒装得下）；
//   3) NM_CUSTOMDRAW 里 CDRF_SKIPDEFAULT 全项自绘：选中底色、连接虚线、
//      chevron 折叠符号（手绘，首行居中）、折行文本（按字符宽度预先折行，
//      逐行绘制；不用 DrawText 的 DT_WORDBREAK，见 TreeSplitLines）。
// 宽度口径：文本区右端 = 客户区右端 - 纵向滚动条宽。滚动条是否出现不影
// 响正确性：多留 17px 只会让个别标题早折一行，不会溢出到滚动条下。

// 树字体单行高（tmHeight + tmExternalLeading），与 DrawText 折行行距同口径。
int TreeTextLineHeight(HDC dc) {
    TEXTMETRICW tm{};
    if (!GetTextMetricsW(dc, &tm)) return Scale(16);
    int h = tm.tmHeight + tm.tmExternalLeading;
    return h > 0 ? h : Scale(16);
}

// 按字符宽度贪心折行：每行装得下为止，超宽即断行（CJK 逐字断行）。
// 不用 DrawText 的 DT_WORDBREAK——探针实测它对无空格 CJK 标题断行不可靠：
// “一、特殊结构沉积物性肾病（568）”单行宽 189px，在 161px 宽内仍量成
// 1 行（超长“词”不断行），标题尾部随之被截断；“四、肾小动脉特殊结构
// 沉积物（573）”在 180px 宽内同样量成 1 行。改用 GetTextExtentExPointW
// 按字符累加，量绘同一口径。断行不在括号组内：若本行含未闭合的开括号，
// 把断点退到该括号之前（页码“（568）”不断开；括号组本身超宽时下一行
// 仍按宽度断行，不会死循环）。返回行数；outLines 非空时输出各行文本。
int TreeSplitLines(HDC dc, const std::wstring& text, int availW,
                   std::vector<std::wstring>* outLines) {
    std::vector<std::wstring> lines;
    size_t pos = 0;
    while (pos < text.size()) {
        int fit = 0;
        SIZE sz{};
        int remain = static_cast<int>(text.size() - pos);
        GetTextExtentExPointW(dc, text.c_str() + pos, remain,
                              availW > 0 ? availW : 0, &fit, nullptr, &sz);
        if (fit <= 0) fit = 1;
        if (fit > remain) fit = remain;
        // 不在括号组内断行：找本行最外层未闭合的开括号，断点退到它之前。
        {
            int depth = 0, openStart = -1;
            for (int i = 0; i < fit; ++i) {
                wchar_t c = text[pos + i];
                if (c == L'（' || c == L'(' || c == L'《' || c == L'「' || c == L'【' || c == L'[' || c == L'{') {
                    if (depth == 0) openStart = i;
                    ++depth;
                } else if (c == L'）' || c == L')' || c == L'》' || c == L'」' || c == L'】' || c == L']' || c == L'}') {
                    if (depth > 0) {
                        --depth;
                        if (depth == 0) openStart = -1;
                    }
                }
            }
            if (depth > 0 && openStart > 0) fit = openStart;
        }
        lines.push_back(text.substr(pos, fit));
        pos += static_cast<size_t>(fit);
    }
    if (lines.empty()) lines.push_back(text);
    if (outLines) *outLines = lines;
    return static_cast<int>(lines.size());
}

// 某项文本区可用宽：客户区宽 - 文本左偏移 - 右边距 - 纵向滚动条宽。
// 文本左偏移优先用实测 rect（可见项），收起的子树取不到时按缩进推算
// （TVS_LINESATROOT 下文本偏移 = indent × (depth + 1)，与系统一致）。
int TreeItemTextAvailW(HTREEITEM item, int depth, int clientW) {
    int textX = -1;
    RECT tr{};
    if (TreeView_GetItemRect(g_tree, item, &tr, TRUE)) textX = tr.left;
    if (textX < 0) textX = TreeView_GetIndent(g_tree) * (depth + 1);
    int w = clientW - textX - 2 - GetSystemMetrics(SM_CXVSCROLL);
    return w;
}

// 递归重算全部条目的折行数。
void TreeApplyWrapH(HDC dc, int clientW, HTREEITEM item, int depth) {
    while (item) {
        wchar_t buf[1024];
        TVITEMW tv{};
        tv.mask = TVIF_TEXT | TVIF_HANDLE;
        tv.hItem = item;
        tv.pszText = buf;
        tv.cchTextMax = 1024;
        if (TreeView_GetItem(g_tree, &tv) && buf[0]) {
            int availW = TreeItemTextAvailW(item, depth, clientW);
            int lines = TreeSplitLines(dc, buf, availW, nullptr);
            TVITEMEXW ex{};
            ex.mask = TVIF_HANDLE | TVIF_INTEGRAL;
            ex.hItem = item;
            ex.iIntegral = lines;
            TreeView_SetItem(g_tree, &ex);
        }
        HTREEITEM child = TreeView_GetChild(g_tree, item);
        if (child) TreeApplyWrapH(dc, clientW, child, depth + 1);
        item = TreeView_GetNextSibling(g_tree, item);
    }
}

// 全树重算折行（宽度/字体变化、建树后调用）。行数只与宽度、字体有关，
// 展开/收起不影响，收起的项已按当前宽度算好，展开时直接生效。
void TreeApplyWrap() {
    if (!g_tree || !g_book) return;
    RECT cr{};
    GetClientRect(g_tree, &cr);
    int clientW = cr.right - cr.left;
    if (clientW <= 8) return;
    HDC dc = GetDC(g_tree);
    if (!dc) return;
    HFONT f = (HFONT)SendMessageW(g_tree, WM_GETFONT, 0, 0);
    HFONT old = f ? (HFONT)SelectObject(dc, f) : nullptr;
    HTREEITEM root = TreeView_GetRoot(g_tree);
    if (root) TreeApplyWrapH(dc, clientW, root, 0);
    if (old) SelectObject(dc, old);
    ReleaseDC(g_tree, dc);
}

// 面板宽或树字体变化时重算目录折行（平时 WM_SIZE 直接返回，不重复算）。
void TreeApplyWrapIfNeeded() {
    if (!g_tree) return;
    RECT cr{};
    GetClientRect(g_tree, &cr);
    int w = cr.right - cr.left;
    HFONT f = (HFONT)SendMessageW(g_tree, WM_GETFONT, 0, 0);
    static int s_lastW = -1;
    static HFONT s_lastFont = nullptr;
    if (w == s_lastW && f == s_lastFont) return;
    s_lastW = w;
    s_lastFont = f;
    TreeApplyWrap();
}

// 目录树自绘（NM_CUSTOMDRAW，CDDS_ITEMPREPAINT 里全项自绘，返回
// CDRF_SKIPDEFAULT）：选中底色、连接虚线、chevron 折叠符号、折行文本（预先按字符
// 宽度折行，逐行绘制）。
// 连接线与 chevron 的位置口径与系统一致（见 Wine comctl32 treeview.c
// 的 TREEVIEW_DrawItemLines），只是纵向中心从“整行居中”改为“首行
// 居中”，与 原版阅读器 的观感一致；命中测试本就是按列（x）判定，
// 按钮纵向位置不影响点击展开/收起。
LRESULT TreeDrawItem(LPNMTVCUSTOMDRAW cd) {
    HWND tree = g_tree;
    HDC hdc = cd->nmcd.hdc;
    HTREEITEM hItem = reinterpret_cast<HTREEITEM>(cd->nmcd.dwItemSpec);
    RECT rc = cd->nmcd.rc; // 整行矩形（含缩进区），高 = 行数×标准行高
    int level = cd->iLevel;

    wchar_t buf[1024];
    TVITEMW tv{};
    tv.mask = TVIF_TEXT | TVIF_HANDLE | TVIF_CHILDREN | TVIF_STATE;
    tv.hItem = hItem;
    tv.pszText = buf;
    tv.cchTextMax = 1024;
    tv.stateMask = TVIS_EXPANDED | TVIS_SELECTED;
    if (!TreeView_GetItem(tree, &tv)) return CDRF_SKIPDEFAULT;
    std::wstring label = buf;

    int lineH = TreeView_GetItemHeight(tree); // 标准行高
    if (lineH <= 0) lineH = TreeTextLineHeight(hdc);
    int indent = TreeView_GetIndent(tree);
    if (indent <= 0) indent = Scale(16);
    // 文本左偏移：实测优先，取不到按缩进推算。
    int textX = -1;
    RECT tr{};
    if (TreeView_GetItemRect(tree, hItem, &tr, TRUE)) textX = tr.left;
    if (textX < 0) textX = indent * (level + 1);
    int linesOffset = textX - indent;
    int stateOffset = textX;
    int centerx = linesOffset + indent / 2;
    int centery = rc.top + lineH / 2; // 首行居中（系统是整行居中）

    // 文本区：左 = 文本偏移 + 2，右 = 客户区右端 - 滚动条宽 - 2。
    RECT crc{};
    GetClientRect(tree, &crc);
    int availW = crc.right - textX - 2 - GetSystemMetrics(SM_CXVSCROLL);
    if (availW < 8) availW = 8;

    HFONT f = (HFONT)SendMessageW(tree, WM_GETFONT, 0, 0);
    HFONT oldF = f ? (HFONT)SelectObject(hdc, f) : nullptr;
    // 折行（与 TreeApplyWrap 同一口径）与最宽行（选中底色宽）。
    std::vector<std::wstring> wrapLines;
    int lines = TreeSplitLines(hdc, label, availW, &wrapLines);
    int maxLineW = 0;
    for (const auto& ln : wrapLines) {
        SIZE s{};
        GetTextExtentPoint32W(hdc, ln.c_str(), static_cast<int>(ln.size()), &s);
        if (s.cx > maxLineW) maxLineW = s.cx;
    }
    int bgRight = textX + maxLineW + 4;
    if (bgRight > crc.right - 2) bgRight = crc.right - 2;

    bool selected = (cd->nmcd.uItemState & CDIS_SELECTED) != 0;
    if (selected) {
        RECT rcSel{textX, rc.top, bgRight, rc.bottom};
        HBRUSH br = CreateSolidBrush(cd->clrTextBk);
        FillRect(hdc, &rcSel, br);
        DeleteObject(br);
    }

    // 连接虚线与 chevron 折叠符号（口径与系统一致，纵向中心取首行）。
    COLORREF lineClr = (COLORREF)TreeView_GetLineColor(tree);
    if (lineClr == CLR_DEFAULT) lineClr = GetSysColor(COLOR_GRAYTEXT);
    LOGBRUSH lb{};
    lb.lbStyle = BS_SOLID;
    lb.lbColor = lineClr;
    HPEN hPen = ExtCreatePen(PS_COSMETIC | PS_ALTERNATE, 1, &lb, 0, nullptr);
    HPEN hOldPen = (HPEN)SelectObject(hdc, hPen);
    // 横向短线：文本左端 -> 按钮中心。
    MoveToEx(hdc, stateOffset, centery, nullptr);
    LineTo(hdc, centerx - 1, centery);
    HTREEITEM parent = TreeView_GetParent(tree, hItem);
    HTREEITEM prev = TreeView_GetPrevSibling(tree, hItem);
    HTREEITEM next = TreeView_GetNextSibling(tree, hItem);
    // 纵向：上半段（有前兄弟，或有父项时从行顶画到中心）。
    if (prev || parent) {
        MoveToEx(hdc, centerx, rc.top, nullptr);
        LineTo(hdc, centerx, centery);
    }
    // 纵向：下半段（有后兄弟，或有已展开的子项时从中心画到行底）。
    // v3.1.4 修：旧条件只看后兄弟——末子/独生子即使展开有子项，下半段
    // 也不画，竖线在其符号正下方就断了（v3.1.3 真机截图红箭头所指）。
    if (next || (tv.cChildren && (tv.state & TVIS_EXPANDED))) {
        MoveToEx(hdc, centerx, centery, nullptr);
        LineTo(hdc, centerx, rc.bottom + 1);
    }
    // 祖先链纵向线：每个祖先在其中心 x 处画竖线；画的条件看“祖先的那
    // 个孩子（当前行所在分支）”——该孩子还有后兄弟时，竖线贯穿整行
    // （子树在本行之下还有内容）；该孩子是末子且当前行就是它时，竖线
    // 只画到本行中心（线在这里拐进该孩子）；该孩子是末子且当前行在
    // 其子树之下时，不画（线已在该孩子中心处结束）。
    // （旧条件“祖先本身有后兄弟”是错的：祖先是独生子/末子但子树展开
    // 时，本行之下仍有同子树内容，竖线会整段断开——v3.1.3 真机截图所见。）
    HTREEITEM childOnPath = hItem;
    int ancLevel = level - 1;
    for (HTREEITEM anc = parent; anc; anc = TreeView_GetParent(tree, anc), --ancLevel) {
        int ancCenterx = indent * ancLevel + indent / 2;
        if (TreeView_GetNextSibling(tree, childOnPath)) {
            MoveToEx(hdc, ancCenterx, rc.top, nullptr);
            LineTo(hdc, ancCenterx, rc.bottom + 1);
        } else if (childOnPath == hItem) {
            // 当前行就是该祖先的末子：竖线到本行中心为止。
            MoveToEx(hdc, ancCenterx, rc.top, nullptr);
            LineTo(hdc, ancCenterx, centery);
        }
        childOnPath = anc;
    }
    // 折叠符号：有子项才画，纵向居于首行。纯 chevron 线条，不要外框：
    // 展开画 ∨（左上 → 底中 → 右上），折叠画 >（左上 → 右中 → 左下）。
    // 主题 TVP_GLYPH 自带方框，不用；无主题回退的 Rectangle 也去掉。
    // 两条路径统一手绘笔画，颜色取文本色，1px 粗细。
    if (tv.cChildren) {
        bool expanded = (tv.state & TVIS_EXPANDED) != 0;
        // v3.1.4：箭头放大——v3.1.3 的臂半长只有约 5px、纵向半高约 2.5px，
        // 真机上又小又扁几乎看不清。尺寸按“首行可视高度”算：实测
        // TreeView_GetItemHeight 返回的是基准行高（96 DPI 下约 17px），
        // 而每行实际可视高度（含边距）约 20px；按基准行高算半长只有
        // 5px、∨ 仍偏窄。水平半长 h = max(7, 首行高*0.40)，纵向半高
        // v = max(6, 首行高*0.35)，∨ 夹角接近 90°、不再扁平；尺寸随
        // 行高缩放（96 DPI、首行高 17px 时约 14px 宽 × 12px 高）。
        // 上限：半长不得碰到文字（不超过缩进一半减 1）。
        int lineVisH = (rc.bottom - rc.top) / std::max(1, (int)wrapLines.size());
        if (lineVisH <= 0) lineVisH = lineH;
        int half = std::max(7, lineVisH * 40 / 100);
        int vhalf = std::max(6, lineVisH * 35 / 100);
        int halfMax = indent / 2 - 1;
        if (halfMax < 5) halfMax = 5;
        if (half > halfMax) half = halfMax;
        if (vhalf > half) vhalf = half;
        HPEN pen = CreatePen(PS_SOLID, 0, cd->clrText);
        HPEN op = (HPEN)SelectObject(hdc, pen);
        if (expanded) {
            // ∨：左上 -> 底中 -> 右上。
            MoveToEx(hdc, centerx - half, centery - vhalf, nullptr);
            LineTo(hdc, centerx, centery + vhalf);
            LineTo(hdc, centerx + half, centery - vhalf);
        } else {
            // >：左上 -> 右中 -> 左下。
            MoveToEx(hdc, centerx - vhalf, centery - half, nullptr);
            LineTo(hdc, centerx + vhalf, centery);
            LineTo(hdc, centerx - vhalf, centery + half);
        }
        SelectObject(hdc, op);
        DeleteObject(pen);
    }
    SelectObject(hdc, hOldPen);
    DeleteObject(hPen);

    // 文本：按已折好的行逐行绘制（行距 = 树标准行高，与行高一致）。
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, cd->clrText);
    for (size_t i = 0; i < wrapLines.size(); ++i) {
        RECT rcLine{textX + 2, rc.top + 1 + static_cast<int>(i) * lineH,
                    textX + 2 + availW, rc.bottom};
        DrawTextW(hdc, wrapLines[i].c_str(), static_cast<int>(wrapLines[i].size()), &rcLine,
                  DT_LEFT | DT_TOP | DT_NOPREFIX | DT_SINGLELINE);
    }
    if (oldF) SelectObject(hdc, oldF);
    // 焦点框：选中且树有焦点时，绕选中底色画。
    if (selected && GetFocus() == tree) {
        RECT rcFocus{textX, rc.top, bgRight, rc.bottom};
        DrawFocusRect(hdc, &rcFocus);
    }
    return CDRF_SKIPDEFAULT;
}

// ---------- 目录树 ----------
void ExpandTreeH(HWND tree, HTREEITEM item, bool expand) {
    while (item) {
        TreeView_Expand(tree, item, expand ? TVE_EXPAND : TVE_COLLAPSE);
        HTREEITEM child = TreeView_GetChild(tree, item);
        if (child) ExpandTreeH(tree, child, expand);
        item = TreeView_GetNextSibling(tree, item);
    }
}

void ExpandTree(HTREEITEM item, bool expand) { ExpandTreeH(g_tree, item, expand); }

void BuildTree() {
    TreeView_DeleteAllItems(g_tree);
    if (!g_book) return;
    // v1.6.6：原版按段结构在 dat 条目之前合成「封面/书名/版权/前言/目录」
    // 前置条目（dat 本身不含；纯显示，不入 g_book->toc、绝不写回 dat）。
    // lParam 用负数编码 -(seg+1) 与 dat 条目下标（>=0）区分；不带页码后缀。
    if (g_book->hasContentsDat) {
        std::set<std::wstring> topTitles;
        for (const auto& e : g_book->toc)
            if (e.depth <= 1) topTitles.insert(e.title);
        auto front = PlanFrontTocItems(SegmentFirstPages(g_book->pages), topTitles);
        for (const auto& fi : front) {
            TVINSERTSTRUCTW ins{};
            ins.hParent = TVI_ROOT;
            ins.hInsertAfter = TVI_LAST;
            ins.item.mask = TVIF_TEXT | TVIF_PARAM;
            ins.item.pszText = const_cast<LPWSTR>(fi.label.c_str());
            ins.item.lParam = static_cast<LPARAM>(-(fi.seg + 1));
            TreeView_InsertItem(g_tree, &ins);
        }
    }
    std::vector<HTREEITEM> stack;
    int prevDepth = 0;
    for (size_t i = 0; i < g_book->toc.size(); ++i) {
        const TocEntry& e = g_book->toc[i];
        int d = e.depth < 1 ? 1 : e.depth;
        if (d > prevDepth + 1) d = prevDepth + 1;
        HTREEITEM parent = d == 1 ? TVI_ROOT : stack[static_cast<size_t>(d) - 2];
        // 「目录中显示页码」：dat 书用 dat 的正文页码；无 dat 回退目录用页序。
        std::wstring label = e.title;
        if (g_set.tocShowPage) {
            int pg = 0;
            if (g_book->hasContentsDat) {
                pg = e.page;
            } else if (i < g_book->tocTarget.size() && g_book->tocTarget[i] >= 0) {
                pg = g_book->tocTarget[i] + 1;
            }
            if (pg > 0) label += L"（" + std::to_wstring(pg) + L"）";
        }
        TVINSERTSTRUCTW ins{};
        ins.hParent = parent;
        ins.hInsertAfter = TVI_LAST;
        ins.item.mask = TVIF_TEXT | TVIF_PARAM;
        ins.item.pszText = const_cast<LPWSTR>(label.c_str());
        ins.item.lParam = static_cast<LPARAM>(i);
        HTREEITEM item = TreeView_InsertItem(g_tree, &ins);
        if (static_cast<int>(stack.size()) < d) stack.resize(static_cast<size_t>(d));
        stack[static_cast<size_t>(d) - 1] = item;
        stack.resize(static_cast<size_t>(d));
        prevDepth = d;
    }
    HTREEITEM root = TreeView_GetRoot(g_tree);
    if (root) ExpandTree(root, true);
    TreeApplyWrap(); // 长标题按当前面板宽折行（iIntegral）
}

// ---------- 缩略图 ----------
void EnsureThumbMetrics() {
    if (!g_book) return;
    if (static_cast<int>(g_thumbItemH.size()) == DispCount()) return;
    g_thumbItemH.assign(static_cast<size_t>(DispCount()), 0);
    g_thumbTotalH = 0;
    const int tw = Scale(kThumbW); // 缩略图宽按当前 DPI（v1.2.0）
    for (size_t i = 0; i < static_cast<size_t>(DispCount()); ++i) {
        int w = 0, h = 0;
        int ih = Scale(140);
        if (GetPageDims(static_cast<int>(i), w, h) && w > 0)
            ih = std::clamp(tw * h / w, Scale(30), Scale(420));
        g_thumbItemH[i] = ih + Scale(24); // 图高 + 页名标签与留白
        g_thumbTotalH += g_thumbItemH[i];
    }
}

HBITMAP GetThumb(int idx) {
    auto it = g_thumbCache.find(idx);
    if (it != g_thumbCache.end()) {
        g_thumbLru.remove(idx);
        g_thumbLru.push_front(idx);
        return it->second;
    }
    HBITMAP page = nullptr;
    int pw = 0, ph = 0;
    if (!GetPageBitmap(idx, page, pw, ph) || pw <= 0 || ph <= 0) return nullptr;
    int tw = Scale(kThumbW);
    int th = std::clamp(tw * ph / pw, Scale(20), Scale(420));
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = tw;
    bi.bmiHeader.biHeight = -th;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP thumb = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!thumb) return nullptr;
    HDC dc = GetDC(g_thumbs);
    HDC src = CreateCompatibleDC(dc);
    HDC dst = CreateCompatibleDC(dc);
    HGDIOBJ o1 = SelectObject(src, page);
    HGDIOBJ o2 = SelectObject(dst, thumb);
    if (AlphaDisplay()) {
        // 强制透明：缩略图按白底合成（与导出/打印口径一致），不直拉预乘图。
        RECT full{0, 0, tw, th};
        HBRUSH wb = CreateSolidBrush(RGB(255, 255, 255));
        FillRect(dst, &full, wb);
        DeleteObject(wb);
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        AlphaBlend(dst, 0, 0, tw, th, src, 0, 0, pw, ph, bf);
    } else {
        SetStretchBltMode(dst, HALFTONE);
        SetBrushOrgEx(dst, 0, 0, nullptr);
        StretchBlt(dst, 0, 0, tw, th, src, 0, 0, pw, ph, SRCCOPY);
    }
    SelectObject(src, o1);
    SelectObject(dst, o2);
    DeleteDC(src);
    DeleteDC(dst);
    ReleaseDC(g_thumbs, dc);
    g_thumbCache[idx] = thumb;
    g_thumbLru.push_front(idx);
    while (g_thumbCache.size() > kThumbCacheMax && g_thumbLru.size() > 1) {
        int old = g_thumbLru.back();
        g_thumbLru.pop_back();
        auto oit = g_thumbCache.find(old);
        if (oit != g_thumbCache.end()) {
            DeleteObject(oit->second);
            g_thumbCache.erase(oit);
        }
    }
    return thumb;
}

void UpdateThumbScrollbar() {
    if (!g_thumbs) return;
    RECT rc;
    GetClientRect(g_thumbs, &rc);
    int vh = rc.bottom - rc.top;
    g_thumbScroll = std::clamp(g_thumbScroll, 0, std::max(0, g_thumbTotalH - vh));
    SCROLLINFO si{};
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = g_thumbTotalH > vh ? g_thumbTotalH - 1 : 0;
    si.nPage = g_thumbTotalH > vh ? static_cast<UINT>(vh) : 0;
    si.nPos = g_thumbScroll;
    SetScrollInfo(g_thumbs, SB_VERT, &si, TRUE);
}

void InvalidateThumbs() {
    // bErase=FALSE：WM_PAINT 在缓冲内整幅重填背景，系统擦除只会多闪一帧底色。
    if (g_thumbs && IsWindowVisible(g_thumbs)) InvalidateRect(g_thumbs, nullptr, FALSE);
}

// （离屏后备缓冲 BackBuffer 的定义已前移到 RefreshView 之前，视图滚动平移也要用。）

LRESULT CALLBACK ThumbsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
            if (cw > 0 && ch > 0) {
                // 双缓冲（同 ViewProc）：全部绘制先落离屏缓冲，最后一次 BitBlt
                // 上屏，避免直绘时底色与条目分步出现在屏幕上（滚动闪烁）。
                HDC buf = s_thumbBuf.Begin(dc, cw, ch);
                if (buf) {
                    IntersectClipRect(buf, ps.rcPaint.left, ps.rcPaint.top,
                                      ps.rcPaint.right, ps.rcPaint.bottom);
                    HBRUSH bg = CreateSolidBrush(RGB(0xF2, 0xF2, 0xF2));
                    FillRect(buf, &rc, bg);
                    DeleteObject(bg);
                    if (g_book) {
                        EnsureThumbMetrics();
                        HFONT font = g_uiFont ? g_uiFont
                                              : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
                        HGDIOBJ oldFont = SelectObject(buf, font);
                        SetBkMode(buf, TRANSPARENT);
                        int y = -g_thumbScroll;
                        const int twd = Scale(kThumbW);
                        int cx = (cw - twd) / 2;
                        for (size_t i = 0; i < static_cast<size_t>(DispCount()); ++i) {
                            int ih = g_thumbItemH[i];
                            if (y + ih >= 0 && y <= rc.bottom) {
                                bool cur = static_cast<int>(i) == g_cur;
                                int imgH = ih - Scale(24);
                                if (cur) {
                                    RECT hl{cx - Scale(4), y + Scale(2), cx + twd + Scale(4), y + ih - Scale(2)};
                                    HBRUSH hb = CreateSolidBrush(RGB(0xD6, 0xE8, 0xFA));
                                    FillRect(buf, &hl, hb);
                                    DeleteObject(hb);
                                }
                                HBITMAP thumb = GetThumb(static_cast<int>(i));
                                if (thumb) {
                                    BITMAP bm{};
                                    GetObjectW(thumb, sizeof(bm), &bm);
                                    HDC mem = CreateCompatibleDC(dc);
                                    HGDIOBJ o = SelectObject(mem, thumb);
                                    int ty = y + Scale(4) + (imgH - Scale(4) - bm.bmHeight) / 2;
                                    BitBlt(buf, cx, ty, bm.bmWidth, bm.bmHeight, mem, 0, 0, SRCCOPY);
                                    SelectObject(mem, o);
                                    DeleteDC(mem);
                                    RECT fr{cx - 1, ty - 1, cx + bm.bmWidth + 1, ty + bm.bmHeight + 1};
                                    FrameRect(buf, &fr, static_cast<HBRUSH>(GetStockObject(GRAY_BRUSH)));
                                }
                                RECT tr{cx - Scale(4), y + ih - Scale(18), cx + twd + Scale(4), y + ih - Scale(3)};
                                SetTextColor(buf, cur ? RGB(0x0B, 0x57, 0xA4) : RGB(0x33, 0x33, 0x33));
                                std::wstring tname = DispName(static_cast<int>(i));
                                DrawTextW(buf, tname.c_str(), -1, &tr,
                                          DT_CENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                            }
                            y += ih;
                            if (y > rc.bottom) break;
                        }
                        SelectObject(buf, oldFont);
                    }
                    BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top,
                           ps.rcPaint.right - ps.rcPaint.left,
                           ps.rcPaint.bottom - ps.rcPaint.top,
                           buf, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
                    s_thumbBuf.End(buf);
                }
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1; // 背景由 WM_PAINT 在缓冲内整幅填充，系统擦除只会多露一帧底色
        case WM_DESTROY:
            s_thumbBuf.Reset();
            return 0;
        case WM_SIZE:
            UpdateThumbScrollbar();
            InvalidateRect(hwnd, nullptr, FALSE); // 同 ViewProc：尺寸变更整窗失效防留影；不请求擦除（缓冲内全覆盖）
            return 0;
        case WM_LBUTTONDOWN: {
            if (!g_book) return 0;
            EnsureThumbMetrics();
            int y = -g_thumbScroll;
            int my = GET_Y_LPARAM(lp);
            for (size_t i = 0; i < static_cast<size_t>(DispCount()); ++i) {
                if (my >= y && my < y + g_thumbItemH[i]) {
                    GoToPage(static_cast<int>(i));
                    break;
                }
                y += g_thumbItemH[i];
            }
            SetFocus(g_view);
            return 0;
        }
        case WM_VSCROLL: {
            SCROLLINFO si{sizeof(SCROLLINFO), SIF_ALL};
            GetScrollInfo(hwnd, SB_VERT, &si);
            switch (LOWORD(wp)) {
                case SB_LINEUP: g_thumbScroll -= 40; break;
                case SB_LINEDOWN: g_thumbScroll += 40; break;
                case SB_PAGEUP: g_thumbScroll -= static_cast<int>(si.nPage); break;
                case SB_PAGEDOWN: g_thumbScroll += static_cast<int>(si.nPage); break;
                case SB_THUMBTRACK: case SB_THUMBPOSITION: g_thumbScroll = si.nTrackPos; break;
                default: break;
            }
            UpdateThumbScrollbar();
            // 缩略图条目都是缓存小图 BitBlt＋文字，全量重绘便宜且确定，不做
            // 平移优化（屏幕像素平移 ScrollWindowEx 在 Wine 下会搬错位，见
            // HandleScrollShift 的注释；主视图的平移是在缓冲内部做的）。
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            // 步长与主视图统一：一格由 240px 降到 80px（原值的 1/3）。
            g_thumbScroll -= GET_WHEEL_DELTA_WPARAM(wp) * 2 / 3;
            UpdateThumbScrollbar();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------- 左侧面板（目录 / 缩略图 / 书签三页签） ----------
void ShowPanelTab() {
    if (!g_tabs) return;
    int tab = TabCtrl_GetCurSel(g_tabs);
    if (tab < 0) tab = 0;
    g_set.panelTab = tab;
    ShowWindow(g_tree, tab == 0 ? SW_SHOW : SW_HIDE);
    ShowWindow(g_thumbs, tab == 1 ? SW_SHOW : SW_HIDE);
    ShowWindow(g_bmList, tab == 2 ? SW_SHOW : SW_HIDE);
    if (tab == 1) {
        EnsureThumbMetrics();
        UpdateThumbScrollbar();
        InvalidateRect(g_thumbs, nullptr, FALSE);
    }
}

void SelectPanelTab(int tab) {
    if (!g_tabs) return;
    TabCtrl_SetCurSel(g_tabs, tab);
    ShowPanelTab();
}

// ---------- 书签列表（面板页签） ----------
void RefreshBookmarkList() {
    if (!g_bmList) return;
    SendMessageW(g_bmList, LB_RESETCONTENT, 0, 0);
    if (!g_book) return;
    auto indices = BookmarkIndicesForBook(g_bookmarks, g_bookPath);
    for (size_t gi : indices) {
        const BookmarkItem& bm = g_bookmarks[gi];
        // v1.6.2 根治（同 FillManageList）：不用定长缓冲 swprintf_s 拼书签
        // 标签，避免真机 UCRT 约束违反处理与 Wine 分歧的一类风险。
        std::wstring name = bm.name;
        if (name.size() > 200) name = name.substr(0, 200) + L"…";
        std::wstring label = name + L"（第 " + std::to_wstring(bm.page + 1) + L" 页）";
        LRESULT row = SendMessageW(g_bmList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        SendMessageW(g_bmList, LB_SETITEMDATA, static_cast<WPARAM>(row),
                     static_cast<LPARAM>(gi));
    }
}

// INI 持久化失败提示（定义在 SaveAllState 前；此处前向声明供靠前的
// 调用点使用，v1.6.4 B1）。
void PersistWarn(bool ok);

LRESULT CALLBACK BmListSubProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_KEYDOWN && wp == VK_DELETE) {
        LRESULT sel = SendMessageW(hwnd, LB_GETCURSEL, 0, 0);
        if (sel != LB_ERR) {
            size_t gi = static_cast<size_t>(SendMessageW(hwnd, LB_GETITEMDATA, sel, 0));
            if (RemoveBookmarkAt(g_bookmarks, gi)) {
                PersistWarn(SaveBookmarks(g_iniPath, g_bookmarks));
                RefreshBookmarkList();
            }
        }
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// 页码输入框子类：回车 = 跳转，Esc = 还原并把焦点还给视图。聚焦时
// 把显示串「N /总」还原为纯页码并全选（键入即覆盖，提交口径不变）。
LRESULT CALLBACK PageEditSubProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_SETFOCUS) {
        LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
        wchar_t buf[16];
        swprintf_s(buf, L"%d", g_cur >= 0 ? g_cur + 1 : 0);
        SetWindowTextW(hwnd, buf);
        SendMessageW(hwnd, EM_SETSEL, 0, -1);
        return r;
    }
    if (msg == WM_KEYDOWN && wp == VK_RETURN) {
        SendMessageW(g_main, WM_COMMAND, MAKEWPARAM(IDT_GOBTN, BN_CLICKED),
                     reinterpret_cast<LPARAM>(g_goBtn));
        return 0;
    }
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
        SyncToolbarPageBox();
        SetFocus(g_view);
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// ---------- 工具栏缩放组合框（Acrobat 式：嵌在缩小/放大两枚放大镜之间） ----------
// 常态显示当前有效倍数（适系模式显示按窗口算出的有效值，不显示模式名）；
// 下拉 = 预设档（%）+ 模式项（走既有菜单命令）；可键入数字回车提交。
#ifdef UVZ_ZOOM_PROBE
// 【调试专用探针，不进正式产物】缩放框选区状态采样：焦点归属 + 编辑部
// EM_GETSEL + 组合框可见性 + 文本，写 exe 同目录 zoomprobe.log。配合
// MainProc 的 100 ms 变化采样定时器（状态一变就落盘）抓「选区被置上」
// 的确切时刻与前因；生命周期打点标出各阶段状态。v1.4.1 第三次处理
// 蓝选区问题时用它定案，禁止再凭推测修。
static FILE* g_probeLog = nullptr;
static void ZoomProbeSample(const char* tag) {
    if (!g_probeLog) {
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring p(path);
        size_t sl = p.find_last_of(L"\\/");
        p = (sl == std::wstring::npos ? std::wstring() : p.substr(0, sl + 1)) +
            L"zoomprobe.log";
        g_probeLog = _wfopen(p.c_str(), L"a");
        if (!g_probeLog) return;
    }
    HWND f = GetFocus();
    const char* fn = f == g_zoomEdit    ? "zoomEdit"
                     : f == g_zoomCombo ? "zoomCombo"
                     : f == g_view      ? "view"
                     : f == g_main      ? "main"
                     : f                ? "other"
                                        : "none";
    DWORD s = 0, e = 0;
    if (g_zoomEdit) SendMessageW(g_zoomEdit, EM_GETSEL, reinterpret_cast<WPARAM>(&s),
                                 reinterpret_cast<LPARAM>(&e));
    wchar_t txt[40] = L"";
    if (g_zoomCombo) GetWindowTextW(g_zoomCombo, txt, 40);
    fprintf(g_probeLog, "[%08u] %-26s focus=%-9s comboVis=%d sel=(%u,%u) text=%ls\n",
            static_cast<unsigned>(GetTickCount()), tag, fn,
            (g_zoomCombo && IsWindowVisible(g_zoomCombo)) ? 1 : 0,
            static_cast<unsigned>(s), static_cast<unsigned>(e), txt);
    fflush(g_probeLog);
}
#endif
void SyncZoomCombo() {
    if (!g_zoomCombo) return;
#ifdef UVZ_ZOOM_PROBE
    ZoomProbeSample("SyncZoom enter");
#endif
    wchar_t buf[32];
    swprintf_s(buf, L"%d%%", ZoomDisplayPct(g_scale));
    if (g_zoomDispText != buf) { // 显示态文本同步（编辑中也要跟，退出即准）
        g_zoomDispText = buf;
        if (g_zoomDisp) InvalidateRect(g_zoomDisp, nullptr, FALSE);
    }
    if (g_zoomEdit && GetFocus() == g_zoomEdit) return; // 正在键入，不抢文本
    wchar_t cur[32] = L"";
    GetWindowTextW(g_zoomCombo, cur, 32);
    if (wcscmp(cur, buf) != 0) {
        SetWindowTextW(g_zoomCombo, buf);
#ifdef UVZ_ZOOM_PROBE
        ZoomProbeSample("SyncZoom after SetText");
#endif
        // 程序同步文本会把编辑区置成全选——同步后先清掉选区（光标置
        // 末尾）。这只管同步时刻；事后由焦点到达引发的全选（启动指派/
        // 模态框关闭后焦点恢复）由 ZoomEditSubProc 的焦点复查兜底根治
        // （v1.3.0）。用户点进去编辑时上方守卫已先行返回，不受影响。
        if (g_zoomEdit) {
            int len = static_cast<int>(wcslen(buf));
            SendMessageW(g_zoomEdit, EM_SETSEL, len, len);
        }
#ifdef UVZ_ZOOM_PROBE
        ZoomProbeSample("SyncZoom after clear");
#endif
    }
}

// 预设档/键入百分比的提交落点（与自定义缩放对话框同一口径）：
// 切自定义模式 + scale = pct/100（ZoomScaleForPct 内夹到 25–400）。
void ApplyZoomPct(int pct) {
    g_zoom = ZoomMode::Custom;
    g_customScale = ZoomScaleForPct(pct);
    RefreshView();
}

void ExitZoomInteract(); // 定义在下方（回显示态收口；Esc/提交/失焦共用）

void CommitZoomComboEdit() {
    wchar_t buf[64] = L"";
    GetWindowTextW(g_zoomCombo, buf, 64);
    int pct = 0;
    if (ParseZoomPctInput(buf, pct)) ApplyZoomPct(pct);
    SetFocus(g_view);
    SyncZoomCombo(); // 合法：规整回「N%」；非法：恢复当前有效值
    ExitZoomInteract(); // 提交后回显示态（v1.4.1）
}

// ---------- 缩放框兜底形态（v1.4.1）：自绘只读显示 + 按需亮出真组合框 ----------
// 证据链（smoke-v141 探针存档）：全程序唯一会动缩放组合框选区的应用
// 调用是 SyncZoomCombo 的清选区；Wine 下独立语义探针 + 真应用全生命
// 周期采样（创建/显示/激活/关于框/开书/翻页/改尺寸）选区恒为空——
// Wine 的 comctl 不实现真机 comctl32 的内部置选区行为，而真机上
// v1.2.0（同步清）、v1.3.0（焦点延迟清）两版外部修法都未守住。故走
// 机制无关兜底：常态是自绘只读显示（无编辑部、无选区概念），真组合
// 框只在用户点击进入编辑/下拉期间亮出，提交/取消/失焦立即收起。
// 状态机见 viewlogic::ZoomBoxTransition；不变量 = Display 态组合框
// 必隐藏。用户口径逐项对齐旧行为：点入全选可键入覆盖（编辑态即原
// 组合框）、回车提交（ParseZoomPctInput 夹 25–400）、Esc 恢复、
// 下拉预设/模式项、适系模式显示有效百分比（显示文本 = SyncZoomCombo
// 的有效值，与旧回显同一来源）。
void EnterZoomInteract(ZoomBoxEvent ev) {
    if (!g_zoomCombo) return;
    g_zoomState = ZoomBoxTransition(g_zoomState, ev);
    g_zoomDropSel = false;
    if (g_zoomDisp) ShowWindow(g_zoomDisp, SW_HIDE);
    ShowWindow(g_zoomCombo, SW_SHOW);
    if (ev == ZoomBoxEvent::ClickChevron)
        SendMessageW(g_zoomCombo, CB_SHOWDROPDOWN, TRUE, 0);
    else if (g_zoomEdit)
        SetFocus(g_zoomEdit);
#ifdef UVZ_ZOOM_PROBE
    ZoomProbeSample("EnterZoomInteract");
#endif
}

void ExitZoomInteract() {
    if (!g_zoomCombo) return;
    g_zoomState = ZoomBoxState::Display;
    ShowWindow(g_zoomCombo, SW_HIDE);
    if (g_zoomDisp) ShowWindow(g_zoomDisp, SW_SHOW);
    // 回显示态时焦点必已离开编辑部（提交/取消先行移焦、失焦路径焦点
    // 已走），SyncZoomCombo 的清选区在此生效；组合框随即隐藏，此后
    // 没有任何路径能再把选区显示出来。
    SyncZoomCombo();
#ifdef UVZ_ZOOM_PROBE
    ZoomProbeSample("ExitZoomInteract");
#endif
}

// 显示态控件（子类化静态控件，与页码单元同一视觉语言：扁平 1px
// 边框、白底、左文本右箭头）。禁用时灰字浅底，与组合框禁用观感一致。
LRESULT CALLBACK ZoomDispProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        bool en = IsWindowEnabled(hwnd) != FALSE;
        COLORREF tc = GetSysColor(en ? COLOR_WINDOWTEXT : COLOR_GRAYTEXT);
        FillRect(dc, &rc, GetSysColorBrush(en ? COLOR_WINDOW : COLOR_BTNFACE));
        static HBRUSH s_border = nullptr;
        if (!s_border) s_border = CreateSolidBrush(RGB(0xAB, 0xAB, 0xB3));
        FrameRect(dc, &rc, s_border);
        HFONT old = nullptr;
        if (g_uiFont) old = static_cast<HFONT>(SelectObject(dc, g_uiFont));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, tc);
        RECT tr{Scale(6), 0, rc.right - Scale(17), rc.bottom};
        DrawTextW(dc, g_zoomDispText.c_str(), -1, &tr,
                  DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        int cx = rc.right - Scale(9), cy = rc.bottom / 2;
        int ax = std::max(2, Scale(4)), ay = std::max(1, Scale(2));
        POINT tri[3] = {{cx - ax, cy - ay}, {cx + ax, cy - ay}, {cx, cy + ay + 1}};
        HBRUSH tb = CreateSolidBrush(tc);
        HPEN tp = CreatePen(PS_SOLID, 1, tc);
        HGDIOBJ ob = SelectObject(dc, tb), op = SelectObject(dc, tp);
        Polygon(dc, tri, 3);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(tb);
        DeleteObject(tp);
        if (old) SelectObject(dc, old);
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK) {
        if (IsWindowEnabled(hwnd)) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            int x = static_cast<short>(LOWORD(lp));
            EnterZoomInteract(x >= rc.right - Scale(17) ? ZoomBoxEvent::ClickChevron
                                                         : ZoomBoxEvent::ClickText);
        }
        return 0;
    }
    if (msg == WM_SETFOCUS) { // 显示态不留键盘焦点（保险；正常路径点击即转编辑态）
        if (g_zoomState == ZoomBoxState::Display && g_view) SetFocus(g_view);
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// 组合框编辑子窗子类：回车 = 提交，Esc = 还原并把焦点还给视图
// （与页码输入框 PageEditSubProc 同一口径，别让焦点滞留挡住翻页键）。
// 页码单元外框（v1.4.1 改原版阅读器 式样）：一个扁平 1px 边
// 框的紧凑单框，白底；框内由无边框页码编辑控件满幅盖住，文本是
// 「当前页 /总页数」同字同色一串（斜杠前一空格、后不留空格，如
// 「2 /417」）——不再分「页码编辑＋灰字总数」两段。
LRESULT CALLBACK PageUnitProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_ERASEBKGND) return 1; // 背景由 WM_PAINT 整幅绘出
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect(dc, &rc, GetSysColorBrush(COLOR_WINDOW));
        static HBRUSH s_border = nullptr;
        if (!s_border) s_border = CreateSolidBrush(RGB(0xAB, 0xAB, 0xB3));
        FrameRect(dc, &rc, s_border);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// 焦点选区根治（v1.3.0，真机复验 v1.2.0 失败后重做）：组合框在编辑部
// 获得焦点时由类自身自动全选文本，而焦点可由程序性路径到达——启动时
// 系统指派、模态框（MessageBox 等）关闭后的焦点恢复——这些都发生在
// SyncZoomCombo 同步清选区「之后」，旧修法拦不住。审计结论：全程序无
// 任何 SetFocus 指向组合框/编辑部（焦点只显式给视图与各对话框控件），
// 主窗口消息循环无 IsDialogMessage、组合框无 WS_TABSTOP，Tab 进不来；
// 焦点到达编辑部只剩「用户点入」与「系统指派/恢复」两类。处置：子类在
// WM_SETFOCUS 默认处理走完后 PostMessage 延迟复查（等组合框自身的
// 全选动作落地），复查时焦点仍在编辑部且本轮焦点内用户未曾交互，才
// 清选区；用户点入时鼠标按下/按键会先置交互标志，全选保留（点入即可
// 键入覆盖，Acrobat 口径）。判据在 viewlogic::ZoomFocusClearSel。
const UINT WM_ZOOMEDIT_FOCUSFIX = WM_APP + 23;
bool g_zoomEditTouched = false; // 本轮焦点内编辑部收到过用户交互

LRESULT CALLBACK ZoomEditSubProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
#ifdef UVZ_ZOOM_PROBE
    if (msg == EM_SETSEL) { // 任何人给编辑部发选区设置都留痕（发送方看上下文行）
        char tag[64];
        std::snprintf(tag, sizeof(tag), "edit recv EM_SETSEL(%d,%d)",
                      static_cast<int>(wp), static_cast<int>(lp));
        ZoomProbeSample(tag);
    }
#endif
    switch (msg) {
        case WM_SETFOCUS: {
            // 焦点到达瞬间 Tab/鼠标键仍处于物理按下态 = 用户导航/点入，
            // 与点入同口径保留全选（Tab 实际进不来，此为口径保险）。
            if ((GetAsyncKeyState(VK_TAB) & 0x8000) ||
                (GetAsyncKeyState(VK_LBUTTON) & 0x8000) ||
                (GetAsyncKeyState(VK_RBUTTON) & 0x8000))
                g_zoomEditTouched = true;
            LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
#ifdef UVZ_ZOOM_PROBE
            ZoomProbeSample("edit WM_SETFOCUS post-default");
#endif
            PostMessageW(hwnd, WM_ZOOMEDIT_FOCUSFIX, 0, 0);
            return r;
        }
        case WM_ZOOMEDIT_FOCUSFIX:
            if (ZoomFocusClearSel(GetFocus() == hwnd, g_zoomEditTouched)) {
                int len = GetWindowTextLengthW(hwnd);
                SendMessageW(hwnd, EM_SETSEL, len, len); // 光标置末尾 = 清选区
            }
#ifdef UVZ_ZOOM_PROBE
            ZoomProbeSample("edit FOCUSFIX done");
#endif
            return 0;
        case WM_LBUTTONDOWN:
        case WM_MBUTTONDOWN:
        case WM_KEYDOWN:
        case WM_CHAR:
            g_zoomEditTouched = true;
            break;
        case WM_KILLFOCUS:
            g_zoomEditTouched = false;
            break;
        default:
            break;
    }
    if (msg == WM_KEYDOWN && wp == VK_RETURN) {
        CommitZoomComboEdit();
        return 0;
    }
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
        SyncZoomCombo();
        SetFocus(g_view);
        ExitZoomInteract(); // 取消后回显示态（v1.4.1）
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// ---------- 工具栏图标（第三轮生产方式：离线矢量稿 → 高清渲染 → 高质量
// 缩放的位图资源，不再运行时用 GDI+ 图元绘制。稿源 src/icons/*.svg，
// 管线 render_icons.cjs + downscale.py，产物 src/icons_png/tb{NN}_{档}.png
// 以 RCDATA 嵌入；资源 ID = 300 + 档位序（16→0、24→1、32→2）*TI_COUNT + 图标序。
// 左/右旋为一对（原单钮 TI_ROTATE 拆分，居原旋转位、相邻排列）。 ----------
enum TbIcon {
    TI_OPEN = 0, TI_CLOSE, TI_FIRST, TI_PREV, TI_NEXT, TI_LAST,
    TI_ZOOMIN, TI_ZOOMOUT, TI_FITPAGE, TI_ROT_LEFT, TI_ROT_RIGHT,
    TI_SINGLE, TI_DUAL, TI_CONT, TI_THUMBS, TI_PDF, TI_HEALTH, TI_COUNT
};

HIMAGELIST g_imgLists[3] = {nullptr, nullptr, nullptr}; // 16 / 24 / 32

// 从资源加载一枚预渲染 PNG 图标为 GDI+ 位图（调用方负责 delete）。
static Gdiplus::Bitmap* LoadTbIconGdip(int sizeIdx, int kind) {
    const int id = 300 + sizeIdx * TI_COUNT + kind;
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    if (!res) return nullptr;
    HGLOBAL h = LoadResource(nullptr, res);
    if (!h) return nullptr;
    const void* data = LockResource(h);
    const DWORD bytes = SizeofResource(nullptr, res);
    if (!data || !bytes) return nullptr;
    IStream* stream = SHCreateMemStream(static_cast<const BYTE*>(data),
                                        static_cast<UINT>(bytes));
    if (!stream) return nullptr;
    Gdiplus::Bitmap* bmp = Gdiplus::Bitmap::FromStream(stream);
    stream->Release();
    return bmp;
}

// 从资源加载一枚预渲染 PNG 图标并解码为 HBITMAP（调用方负责 DeleteObject）。
static HBITMAP LoadTbIconBitmap(int sizeIdx, int kind) {
    Gdiplus::Bitmap* bmp = LoadTbIconGdip(sizeIdx, kind);
    if (!bmp) return nullptr;
    HBITMAP hbmp = nullptr;
    bmp->GetHBITMAP(Gdiplus::Color(0, 0, 0, 0), &hbmp);
    delete bmp;
    return hbmp;
}

// 按目标物理尺寸取图标（高 DPI 选档口径）：资源只有 16/24/32 三档原图，
// 选不小于目标的最小档经 GDI+ 高质量双三次降采样（宁可降采样大图，
// 不许把小图拉大）；目标大于 32 时只能用 32 档上采（资源上限）。
static HBITMAP LoadTbIconBitmapSized(int kind, int targetPx) {
    const int tier = targetPx <= 16 ? 16 : targetPx <= 24 ? 24 : 32;
    const int tierIdx = tier == 16 ? 0 : tier == 32 ? 2 : 1;
    if (tier == targetPx) return LoadTbIconBitmap(tierIdx, kind);
    Gdiplus::Bitmap* src = LoadTbIconGdip(tierIdx, kind);
    if (!src) return nullptr;
    Gdiplus::Bitmap dst(static_cast<UINT>(targetPx), static_cast<UINT>(targetPx),
                        PixelFormat32bppARGB);
    {
        Gdiplus::Graphics g(&dst);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        g.DrawImage(src, 0, 0, targetPx, targetPx);
    }
    delete src;
    HBITMAP hbmp = nullptr;
    dst.GetHBITMAP(Gdiplus::Color(0, 0, 0, 0), &hbmp);
    return hbmp;
}

// logicalSize = 用户选定档（16/24/32 逻辑像素）；图列表按当前 DPI 的
// 物理尺寸建（Scale 换算），DPI 变化时由 WM_DPICHANGED 整表销毁重建。
HIMAGELIST BuildIconList(int logicalSize) {
    const int phys = Scale(logicalSize);
    HIMAGELIST list = ImageList_Create(phys, phys, ILC_COLOR32, TI_COUNT, 0);
    for (int k = 0; k < TI_COUNT; ++k) {
        HBITMAP hbmp = LoadTbIconBitmapSized(k, phys);
        if (hbmp) {
            ImageList_Add(list, hbmp, nullptr);
            DeleteObject(hbmp);
        }
    }
    return list;
}

int IconSizeIndex(int px) { return px == 16 ? 0 : px == 32 ? 2 : 1; }

void SetToolbarIconSize(int px) {
    if (px != 16 && px != 24 && px != 32) px = 24;
    g_set.toolbarIconSize = px;
    if (!g_toolbar) return;
    int idx = IconSizeIndex(px);
    if (!g_imgLists[idx]) g_imgLists[idx] = BuildIconList(px);
    SendMessageW(g_toolbar, TB_SETIMAGELIST, 0, reinterpret_cast<LPARAM>(g_imgLists[idx]));
    const int phys = Scale(px); // 按钮与位图按物理像素（DPI 缩放），档位本身是逻辑尺寸
    SendMessageW(g_toolbar, TB_SETBITMAPSIZE, 0, MAKELPARAM(phys, phys));
    SendMessageW(g_toolbar, TB_SETBUTTONSIZE, 0, MAKELPARAM(phys + Scale(8), phys + Scale(8)));
    SendMessageW(g_toolbar, TB_AUTOSIZE, 0, 0);
}

// 工具栏按钮是否被设置隐藏（hiddenTbCmds = 逗号分隔的命令 ID）。
bool TbCmdHidden(int cmd) {
    if (g_set.hiddenTbCmds.empty()) return false;
    std::wstring wrapped = L"," + g_set.hiddenTbCmds + L",";
    return wrapped.find(L"," + std::to_wstring(cmd) + L",") != std::wstring::npos;
}

const wchar_t* ToolbarTip(int cmd) {
    switch (cmd) {
        case IDM_OPEN: return L"打开";
        case IDM_CLOSE: return L"关闭";
        case IDM_FIRST: return L"第一页";
        case IDM_PREV: return L"上一页";
        case IDM_NEXT: return L"下一页";
        case IDM_LAST: return L"最末页";
        case IDM_ZOOMIN: return L"放大";
        case IDM_ZOOMOUT: return L"缩小";
        case IDM_FITPAGE: return L"适合页面";
        case IDM_ROT_LEFT: return L"左旋 90°";
        case IDM_ROT_RIGHT: return L"右旋 90°";
        case IDM_DISP_SINGLE: return L"单页显示";
        case IDM_DISP_DUAL: return L"双页并排";
        case IDM_DISP_CONT: return L"连续显示";
        case IDM_VIEW_PANEL: return L"缩略图（左侧面板）";
        case IDM_EXPORTPDF: return L"转 PDF";
        case IDM_HEALTH: return L"包体检与修复";
        default: return L"";
    }
}

void BuildToolbar() {
    g_toolbar = CreateWindowExW(0, TOOLBARCLASSNAMEW, nullptr,
                                WS_CHILD | WS_VISIBLE | TBSTYLE_FLAT | TBSTYLE_TOOLTIPS | CCS_TOP,
                                0, 0, 0, 0, g_main, reinterpret_cast<HMENU>(950), g_inst, nullptr);
    SendMessageW(g_toolbar, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);
    struct Btn { int icon; int cmd; BYTE style; };
    // 排列顺序对齐原版工具栏：文件 → 目录窗 → 圆形翻页钮 → 显示模式（叠页/双页/单页/适合）
    // → 缩放（先缩小后放大，原版中间是缩放下拉） → 旋转 → 转 PDF / 体检。
    // 只含已实现功能；打印/OCR/图像处理等未实现项不占位。
    const Btn btns[] = {
        {TI_OPEN, IDM_OPEN, BTNS_BUTTON},
        {TI_CLOSE, IDM_CLOSE, BTNS_BUTTON},
        {-1, 0, BTNS_SEP},
        {TI_THUMBS, IDM_VIEW_PANEL, BTNS_CHECK},
        {-1, 0, BTNS_SEP},
        {TI_FIRST, IDM_FIRST, BTNS_BUTTON},
        {TI_PREV, IDM_PREV, BTNS_BUTTON},
        {TI_NEXT, IDM_NEXT, BTNS_BUTTON},
        {TI_LAST, IDM_LAST, BTNS_BUTTON},
        {-1, 0, BTNS_SEP},
        {TI_CONT, IDM_DISP_CONT, BTNS_CHECK},
        {TI_DUAL, IDM_DISP_DUAL, BTNS_CHECK},
        {TI_SINGLE, IDM_DISP_SINGLE, BTNS_CHECK},
        {TI_FITPAGE, IDM_FITPAGE, BTNS_BUTTON},
        {-1, 0, BTNS_SEP},
        {TI_ZOOMOUT, IDM_ZOOMOUT, BTNS_BUTTON},
        // 缩放组合框占位（常驻，宽度由 PositionZoomCombo 维护）。样式用
        // BTNS_BUTTON 而非 BTNS_SEP：分隔符样式会在槽位处再画一条竖线，
        // 与前面的组分隔线凑成双线（真机观感反馈）；按钮样式的禁用空位
        // 只占位、不绘制，缩放簇（缩小/框/放大）内里不再有线。
        {-1, IDT_ZOOMCOMBO, BTNS_BUTTON},
        {TI_ZOOMIN, IDM_ZOOMIN, BTNS_BUTTON},
        {-1, 0, BTNS_SEP},
        {TI_ROT_LEFT, IDM_ROT_LEFT, BTNS_BUTTON},
        {TI_ROT_RIGHT, IDM_ROT_RIGHT, BTNS_BUTTON},
        {-1, 0, BTNS_SEP},
        {TI_PDF, IDM_EXPORTPDF, BTNS_BUTTON},
        {TI_HEALTH, IDM_HEALTH, BTNS_BUTTON},
    };
    // 设置里隐藏的按钮不装配；分隔符随之折叠（不出现首尾/连续分隔符）。
    std::vector<Btn> vis;
    for (const auto& b : btns) {
        if (b.cmd == IDT_ZOOMCOMBO) { // 占位常驻：不参与分隔符折叠，也不进按钮显隐名单
            vis.push_back(b);
            continue;
        }
        if (b.style == BTNS_SEP) {
            if (!vis.empty() && vis.back().style != BTNS_SEP) vis.push_back(b);
            continue;
        }
        if (TbCmdHidden(b.cmd)) continue;
        vis.push_back(b);
    }
    if (!vis.empty() && vis.back().style == BTNS_SEP) vis.pop_back();
    for (const auto& b : vis) {
        TBBUTTON tb{};
        tb.iBitmap = b.icon;
        tb.idCommand = b.cmd;
        // 缩放框占位钮禁用（只占位、不绘制、不可点，防误触与悬停描边）。
        tb.fsState = b.cmd == IDT_ZOOMCOMBO ? 0 : TBSTATE_ENABLED;
        tb.fsStyle = b.style;
        SendMessageW(g_toolbar, TB_ADDBUTTONSW, 1, reinterpret_cast<LPARAM>(&tb));
    }
    SetToolbarIconSize(g_set.toolbarIconSize);

    // 中部：缩放组合框（嵌在缩小/放大之间，占位分隔符预留了位置，
    // 实际坐标由 PositionZoomCombo 按占位矩形对齐）。列表 = 预设档
    // （itemData = 百分比）在前、模式项（itemData = 负数编码）在后。
    g_zoomCombo = CreateWindowExW(0, WC_COMBOBOXW, nullptr,
                                  WS_CHILD | WS_VISIBLE | CBS_DROPDOWN | CBS_AUTOHSCROLL | WS_VSCROLL,
                                  0, 0, 70, 240, g_toolbar, reinterpret_cast<HMENU>(IDT_ZOOMCOMBO),
                                  g_inst, nullptr);
    for (int i = 0; i < kZoomComboPresetCount; ++i) {
        wchar_t label[16];
        swprintf_s(label, L"%d%%", kZoomComboPresets[i]);
        LRESULT row = SendMessageW(g_zoomCombo, CB_ADDSTRING, 0,
                                   reinterpret_cast<LPARAM>(label));
        SendMessageW(g_zoomCombo, CB_SETITEMDATA, row, kZoomComboPresets[i]);
    }
    {
        const struct { const wchar_t* label; int data; } modes[] = {
            {L"实际大小", -1}, {L"适合页面", -2}, {L"适合宽度", -3}, {L"适合高度", -4},
        };
        for (const auto& m : modes) {
            LRESULT row = SendMessageW(g_zoomCombo, CB_ADDSTRING, 0,
                                       reinterpret_cast<LPARAM>(m.label));
            SendMessageW(g_zoomCombo, CB_SETITEMDATA, row, m.data);
        }
    }

    // 缩放显示态（v1.4.1）：与组合框同槽位的自绘只读控件。常态它
    // 可见、组合框隐藏；仅编辑/下拉期间反过来。工具栏重建即回显示态。
    g_zoomState = ZoomBoxState::Display;
    g_zoomDisp = CreateWindowExW(0, WC_STATICW, nullptr,
                                 WS_CHILD | WS_VISIBLE | SS_NOTIFY,
                                 0, 0, 70, 23, g_toolbar,
                                 reinterpret_cast<HMENU>(IDT_ZOOMCOMBO), g_inst, nullptr);
    SetWindowSubclass(g_zoomDisp, ZoomDispProc, 1, 0);
    ShowWindow(g_zoomCombo, SW_HIDE);

    // 右侧：分段下拉 + 页码单元（编辑+总数合并）+ 跳转按钮（工具栏子窗口，右对齐）
    g_segCombo = CreateWindowExW(0, WC_COMBOBOXW, nullptr,
                                 WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                                 0, 0, 130, 200, g_toolbar, reinterpret_cast<HMENU>(IDT_SEGCOMBO),
                                 g_inst, nullptr);
    // 页码单元先建（垫底），页码编辑随后建（盖在单元左半，无自有边框）。
    g_pageUnit = CreateWindowExW(0, WC_STATICW, nullptr,
                                 WS_CHILD | WS_VISIBLE,
                                 0, 0, 76, 23, g_toolbar, reinterpret_cast<HMENU>(IDT_PAGETOTAL),
                                 g_inst, nullptr);
    SetWindowSubclass(g_pageUnit, PageUnitProc, 1, 0);
    g_pageEdit = CreateWindowExW(0, WC_EDITW, nullptr,
                                 WS_CHILD | WS_VISIBLE | ES_NUMBER | ES_AUTOHSCROLL | ES_CENTER,
                                 0, 0, 74, 21, g_toolbar, reinterpret_cast<HMENU>(IDT_PAGEEDIT),
                                 g_inst, nullptr);
    g_goBtn = CreateWindowExW(0, WC_BUTTONW, L"跳转",
                              WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                              0, 0, 48, 23, g_toolbar, reinterpret_cast<HMENU>(IDT_GOBTN),
                              g_inst, nullptr);
    HFONT font = g_uiFont ? g_uiFont
                          : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    for (HWND c : {g_segCombo, g_pageEdit, g_pageUnit, g_goBtn, g_zoomCombo})
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    SetWindowSubclass(g_pageEdit, PageEditSubProc, 1, 0);
    COMBOBOXINFO cbi{};
    cbi.cbSize = sizeof(cbi);
    if (GetComboBoxInfo(g_zoomCombo, &cbi) && cbi.hwndItem) {
        g_zoomEdit = cbi.hwndItem;
        SetWindowSubclass(g_zoomEdit, ZoomEditSubProc, 1, 0);
    }
    SyncZoomCombo();
}

// 工具栏按钮区右界（工具栏客户坐标）：末钮右界。取不到（工具栏未建/
// 尚无按钮）时用保守估计（24 档全钮量级），供最小窗口宽度与段下拉
// 缩窄共用。
static int ToolbarButtonsRight() {
    if (g_toolbar) {
        int n = static_cast<int>(SendMessageW(g_toolbar, TB_BUTTONCOUNT, 0, 0));
        if (n > 0) {
            TBBUTTON btn{};
            if (SendMessageW(g_toolbar, TB_GETBUTTON, n - 1,
                             reinterpret_cast<LPARAM>(&btn))) {
                RECT r{};
                if (SendMessageW(g_toolbar, TB_GETRECT, btn.idCommand,
                                 reinterpret_cast<LPARAM>(&r)))
                    return static_cast<int>(r.right);
            }
        }
    }
    return Scale(690);
}

void PositionToolbarRightControls() {
    if (!g_toolbar) return;
    RECT tr;
    GetClientRect(g_toolbar, &tr);
    int W = tr.right - tr.left, H = tr.bottom - tr.top;
    // 右侧控件统一 23px 高（与缩放组合框同一带高），纵向居中于工具栏；
    // 全部度量按当前 DPI 缩放（v1.2.0 高 DPI）。
    const int ctlH = Scale(23);
    int y = std::max(1, (H - ctlH) / 2);
    int x = W - Scale(48) - Scale(6);
    MoveWindow(g_goBtn, x, y, Scale(48), ctlH, TRUE);
    x -= Scale(kPageUnitW96) + Scale(6);
    MoveWindow(g_pageUnit, x, y, Scale(kPageUnitW96), ctlH, TRUE);
    MoveWindow(g_pageEdit, x + Scale(1), y + Scale(1), Scale(kPageUnitW96) - Scale(2),
               Scale(21), TRUE); // 编辑满幅盖住框内（内缩 1px 让出边框）
    // 段下拉：自然宽 130；可用空间（页码单元左界 − 8 间距 − 按钮区
    // 右界）不足时优先缩窄（下限 76），各控件间距口径不变——窄窗口
    // 下右侧簇不与按钮区相撞（v1.4.1；窗口最小尺寸另在
    // WM_GETMINMAXINFO 保证段下拉至少保住下限宽）。
    int segW = Scale(130);
    int avail = (x - Scale(8)) - ToolbarButtonsRight();
    if (avail < segW) segW = std::max(Scale(76), avail);
    x -= segW + Scale(8);
    MoveWindow(g_segCombo, x, y, segW, 200, TRUE);
}

// 缩放组合框定位：贴工具栏上占位分隔符（IDT_ZOOMCOMBO）的矩形放。
// 占位宽带自愈：图标档切换/工具栏重建后 autosize 可能把分隔符宽复位，
// 每次布局时核对并校正（只改分隔符宽，不影响工具栏高度）。
const int kZoomSlotW96 = 74; // 占位宽 96 DPI 基线（组合框 70 + 两侧各 2 留白）；实际宽 = Scale(74)
void PositionZoomCombo() {
    if (!g_toolbar || !g_zoomCombo) return;
    const int kZoomSlotW = Scale(kZoomSlotW96);
    RECT r{};
    if (!SendMessageW(g_toolbar, TB_GETRECT, IDT_ZOOMCOMBO, reinterpret_cast<LPARAM>(&r))) {
        ShowWindow(g_zoomCombo, SW_HIDE);
        if (g_zoomDisp) ShowWindow(g_zoomDisp, SW_HIDE);
        return;
    }
    if (r.right - r.left != kZoomSlotW) {
        TBBUTTONINFO bi{};
        bi.cbSize = sizeof(bi);
        bi.dwMask = TBIF_SIZE;
        bi.cx = static_cast<WORD>(kZoomSlotW);
        SendMessageW(g_toolbar, TB_SETBUTTONINFOW, IDT_ZOOMCOMBO,
                     reinterpret_cast<LPARAM>(&bi));
        SendMessageW(g_toolbar, TB_AUTOSIZE, 0, 0);
        if (!SendMessageW(g_toolbar, TB_GETRECT, IDT_ZOOMCOMBO,
                          reinterpret_cast<LPARAM>(&r))) {
            ShowWindow(g_zoomCombo, SW_HIDE);
            if (g_zoomDisp) ShowWindow(g_zoomDisp, SW_HIDE);
            return;
        }
    }
    int y = r.top + std::max(0, static_cast<int>((r.bottom - r.top - Scale(23)) / 2));
    MoveWindow(g_zoomCombo, r.left + Scale(2), y, Scale(70), 240, TRUE);
    if (g_zoomDisp) MoveWindow(g_zoomDisp, r.left + Scale(2), y, Scale(70), Scale(23), TRUE);
    // 可见性按状态机（v1.4.1）：Display 显示自绘控件、隐藏真组合框；
    // 编辑/下拉期间反过来。布局刷新不得把隐藏的组合框强行亮出。
    ShowWindow(g_zoomCombo, g_zoomState != ZoomBoxState::Display ? SW_SHOW : SW_HIDE);
    if (g_zoomDisp)
        ShowWindow(g_zoomDisp, g_zoomState == ZoomBoxState::Display ? SW_SHOW : SW_HIDE);
}

// 工具栏右侧控件随页同步：分段下拉选中当前段、页码框刷新。页码框
// 文本 = 「当前页 /总页数」单串（原版式样，v1.4.1）；编辑聚焦时不
// 抢文本（聚焦瞬间已由 PageEditSubProc 还原为纯页码供键入）。
void SyncToolbarPageBox() {
    if (!g_toolbar) return;
    int total = DispCount();
    wchar_t buf[32];
    if (GetFocus() != g_pageEdit) {
        swprintf_s(buf, L"%d /%d", g_cur >= 0 ? g_cur + 1 : 0, total);
        SetWindowTextW(g_pageEdit, buf);
    }
    if (g_book && g_cur >= 0) {
        int curSrc = DispSrc(g_cur);
        if (curSrc < 0) return;
        int curSeg = static_cast<int>(g_book->pages[static_cast<size_t>(curSrc)].seg);
        LRESULT n = SendMessageW(g_segCombo, CB_GETCOUNT, 0, 0);
        for (LRESULT i = 0; i < n; ++i) {
            int first = static_cast<int>(SendMessageW(g_segCombo, CB_GETITEMDATA, i, 0));
            int firstSrc = DispSrc(first);
            if (first >= 0 && first < total && firstSrc >= 0 &&
                static_cast<int>(g_book->pages[static_cast<size_t>(firstSrc)].seg) == curSeg) {
                SendMessageW(g_segCombo, CB_SETCURSEL, i, 0);
                break;
            }
        }
    }
}

void RebuildSegmentCombo() {
    if (!g_segCombo) return;
    SendMessageW(g_segCombo, CB_RESETCONTENT, 0, 0);
    if (g_book) {
        auto first = SegmentFirstPages(g_book->pages);
        for (int s = 0; s < 8; ++s) {
            if (first[static_cast<size_t>(s)] < 0) continue;
            int firstDisp = SrcToDisp(first[static_cast<size_t>(s)]); // 条目数据存显示页下标
            wchar_t label[64];
            swprintf_s(label, L"%s（第 %d 页）", SegmentName(s), firstDisp + 1);
            LRESULT row = SendMessageW(g_segCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
            SendMessageW(g_segCombo, CB_SETITEMDATA, row, firstDisp);
        }
    }
    SyncToolbarPageBox();
}

// 工具栏按钮勾选/启停随状态同步。
void RefreshToolbarChecks() {
    if (!g_toolbar) return;
    auto setCheck = [&](int cmd, bool on) {
        SendMessageW(g_toolbar, TB_CHECKBUTTON, cmd, MAKELPARAM(on ? TRUE : FALSE, 0));
    };
    auto setEnable = [&](int cmd, bool on) {
        SendMessageW(g_toolbar, TB_ENABLEBUTTON, cmd, MAKELPARAM(on ? TRUE : FALSE, 0));
    };
    setCheck(IDM_DISP_SINGLE, !DualLayout());
    setCheck(IDM_DISP_DUAL, DualLayout());
    setCheck(IDM_DISP_CONT, ContScroll());
    setCheck(IDM_VIEW_PANEL, g_set.showPanel && g_set.panelTab == 1);
    bool has = g_book != nullptr;
    for (int cmd : {IDM_CLOSE, IDM_FIRST, IDM_PREV, IDM_NEXT, IDM_LAST, IDM_ZOOMIN, IDM_ZOOMOUT,
                    IDM_FITPAGE, IDM_ROT_LEFT, IDM_ROT_RIGHT, IDM_DISP_SINGLE, IDM_DISP_DUAL, IDM_DISP_CONT,
                    IDM_EXPORTPDF, IDM_HEALTH})
        setEnable(cmd, has);
    EnableWindow(g_segCombo, has);
    EnableWindow(g_pageEdit, has);
    EnableWindow(g_goBtn, has);
    if (g_zoomCombo) EnableWindow(g_zoomCombo, has);
    if (g_zoomDisp) EnableWindow(g_zoomDisp, has);
}

// 工具栏重建（按钮显隐变更后）：销毁整条工具栏连同其右侧子控件再重建。
void RebuildToolbar() {
    if (g_toolbar) {
        DestroyWindow(g_toolbar);
        g_toolbar = nullptr;
        g_segCombo = g_pageEdit = g_pageUnit = g_goBtn = nullptr;
        g_zoomCombo = g_zoomEdit = g_zoomDisp = nullptr;
    }
    BuildToolbar();
    RebuildSegmentCombo();
    RefreshToolbarChecks();
    LayoutMain();
}

// 管线参数/开关变化后的统一收尾：清处理链缓存（源图缓存的 ClearBitmapCache
// 连带 ClearPipeCaches）、重建显示页序（分割开关会改页数）、回到同一源页。
void OnPipeParamsChanged() {
    int src = (g_book && g_cur >= 0) ? DispSrc(g_cur) : -1;
    ClearBitmapCache();
    ClearThumbCache();
    RebuildDisp();
    if (g_book && DispCount() > 0) {
        int d = src >= 0 ? SrcToDisp(src) : -1;
        GoToPage(d >= 0 ? d : 0);
    } else {
        RefreshView();
    }
    RefreshToolbarChecks();
}

void DoPipeToggle() {
    g_pipeOn = !g_pipeOn;
    g_set.pipeOn = g_pipeOn;
    PersistWarn(SaveSettings(g_iniPath, g_set));
    OnPipeParamsChanged();
}

// ---------- 打开/关闭 ----------
// INI 持久化失败提示（v1.6.4 B1）：保存失败时弹一次警告；连续失败不
// 刷屏，任一次成功后复位（下次失败再提示）。此前 Save* 返回值全被丢弃，
// INI 不可写时设置/书签静默丢失，用户无从知晓。
void PersistWarn(bool ok) {
    static bool warned = false;
    if (ok) {
        warned = false;
        return;
    }
    if (warned) return;
    warned = true;
    MsgBox(g_main,
           L"设置保存失败：uvzreader.ini 不可写（程序目录只读或文件被占用），"
           L"本次更改（设置/书签/进度）可能不会被保留。",
           kAppTitle, MB_ICONWARNING);
}

void SaveAllState() {
    bool ok = SaveSettings(g_iniPath, g_set);
    ok &= SaveMru(g_iniPath, g_mru);
    ok &= SaveBookmarks(g_iniPath, g_bookmarks);
    PersistWarn(ok);
}

void RebuildMruMenu() {
    if (!g_mruMenu) return;
    while (GetMenuItemCount(g_mruMenu) > 0) DeleteMenu(g_mruMenu, 0, MF_BYPOSITION);
    if (g_mru.items.empty()) {
        AppendMenuW(g_mruMenu, MF_STRING | MF_GRAYED, 0, L"（无）");
        return;
    }
    for (size_t i = 0; i < g_mru.items.size(); ++i) {
        std::wstring text = g_mru.items[i];
        if (text.size() > 64) text = text.substr(0, 30) + L"…" + text.substr(text.size() - 30);
        wchar_t label[96];
        swprintf_s(label, L"&%zu %s", (i + 1) % 10, text.c_str());
        AppendMenuW(g_mruMenu, MF_STRING, IDM_MRU_FIRST + static_cast<UINT>(i), label);
    }
    AppendMenuW(g_mruMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(g_mruMenu, MF_STRING, IDM_MRU_CLEAR, L"清空列表");
}

// ---------- 多书：活动书状态的捕获/清场/挂接 ----------
// 活动书的持久化（切书/关书/退出共用）：每书页码 + 管线参数按书保存。
void PersistActiveBook() {
    if (!g_book) return;
    bool ok = true;
    if (g_cur >= 0) ok &= SaveBookLastPage(g_iniPath, g_bookPath, g_cur);
    ok &= SavePipePresetForBook(g_iniPath, g_bookPath, g_pipe.Signature());
    PersistWarn(ok);
}

void CollectTreeExpanded(HTREEITEM item, std::set<int>& out) {
    while (item) {
        HTREEITEM child = TreeView_GetChild(g_tree, item);
        if (child) {
            TVITEMW tv{};
            tv.mask = TVIF_STATE | TVIF_PARAM;
            tv.hItem = item;
            tv.stateMask = TVIS_EXPANDED;
            if (TreeView_GetItem(g_tree, &tv) && (tv.state & TVIS_EXPANDED))
                out.insert(static_cast<int>(tv.lParam));
            CollectTreeExpanded(child, out);
        }
        item = TreeView_GetNextSibling(g_tree, item);
    }
}

// BuildTree 缺省全展开；恢复某书展开态 = 把不在其集合里的父节点收起。
void ApplyTreeExpanded(HTREEITEM item, const std::set<int>& keep) {
    while (item) {
        HTREEITEM child = TreeView_GetChild(g_tree, item);
        if (child) {
            TVITEMW tv{};
            tv.mask = TVIF_PARAM;
            tv.hItem = item;
            TreeView_GetItem(g_tree, &tv);
            if (!keep.count(static_cast<int>(tv.lParam)))
                TreeView_Expand(g_tree, item, TVE_COLLAPSE);
            ApplyTreeExpanded(child, keep);
        }
        item = TreeView_GetNextSibling(g_tree, item);
    }
}

// 把活动书的全部视图状态捕获进它的标签快照（必须在清场之前调用）。
void CaptureTabState(BookTabState& t) {
    t.path = g_bookPath;
    t.password = g_bookPassword;
    if (g_book) t.title = g_book->title;
    t.cur = g_cur;
    t.zoom = g_zoom;
    t.customScale = g_customScale;
    t.dispMode = g_dispMode;
    t.flipRTL = g_flipRTL;
    t.firstAlone = g_firstAlone;
    t.rot = g_rot;
    t.sx = g_sx;
    t.sy = g_sy;
    t.pipe = g_pipe;
    t.thumbScroll = g_thumbScroll;
    t.treeExpanded.clear();
    HTREEITEM root = TreeView_GetRoot(g_tree);
    if (root) CollectTreeExpanded(root, t.treeExpanded);
    t.treeFresh = false;
}

// 把工作区清到无书态（缓存全清、UI 复位）；不碰 g_book 本体与标签表，
// 调用方负责 g_book 的去向（收进快照 / 析构）。
void ClearActiveBookUI() {
    // PDF 异步渲染：在途请求作废（代次递增），队列里未开始的视图请求丢弃。
    ++g_pdfBookGen;
    g_pdfPending.clear();
    g_pdfByCookie.clear();
    g_pdfFailed.clear();
    PdfAsyncCancelPending();
    g_bookPath.clear();
    g_bookPassword.clear();
    g_cur = -1;
    g_disp.clear();
    ClearBitmapCache();
    ClearThumbCache();
    g_dimsCache.clear();
    g_dpiCache.clear();
    g_layout.clear();
    g_contentW = g_contentH = 0;
    TreeView_DeleteAllItems(g_tree);
    SetWindowTextW(g_main, kAppTitle);
    RebuildSegmentCombo();
    RefreshBookmarkList();
    RefreshToolbarChecks();
    RefreshView();
}

// 把活动书收进它的快照（切书/开新书前调用）。
void DetachActiveBook() {
    if (!g_book || g_activeTab < 0) return;
    PersistActiveBook();
    BookTabState& t = *g_bookTabs[static_cast<size_t>(g_activeTab)];
    CaptureTabState(t);
    t.book = std::move(g_book);
    ClearActiveBookUI();
    g_activeTab = -1;
}

// 把第 idx 个标签挂接为活动书（其 Book 必须在快照里）。
void AttachTab(int idx) {
    if (idx < 0 || idx >= static_cast<int>(g_bookTabs.size())) return;
    BookTabState& t = *g_bookTabs[static_cast<size_t>(idx)];
    if (!t.book) return;
    g_activeTab = idx;
    g_book = std::move(t.book);
    g_bookPath = t.path;
    g_bookPassword = t.password;
    g_zoom = t.zoom;
    g_customScale = t.customScale;
    g_dispMode = t.dispMode;
    g_flipRTL = t.flipRTL;
    g_firstAlone = t.firstAlone;
    g_rot = t.rot;
    g_pipe = t.pipe;
    g_pipeOn = g_set.pipeOn;
    RebuildDisp();
    SetWindowTextW(g_main, g_book->title.c_str());
    BuildTree();
    if (!t.treeFresh) {
        HTREEITEM root = TreeView_GetRoot(g_tree);
        if (root) ApplyTreeExpanded(root, t.treeExpanded);
    }
    RebuildSegmentCombo();
    RefreshBookmarkList();
    if (DispCount() > 0) {
        int target = std::clamp(t.cur, 0, DispCount() - 1);
        GoToPage(target);
        // 恢复离开时的滚动偏移（GoToPage 在翻页模式清零、连续模式定位页首）。
        g_sx = t.sx;
        g_sy = t.sy;
        UpdateScrollbars();
        RefreshView();
    }
    g_thumbScroll = t.thumbScroll;
    UpdateThumbScrollbar();
    InvalidateThumbs();
    RefreshToolbarChecks();
    UpdateBookTabBar();
    LayoutMain();
}

void SwitchBookTab(int idx) {
    if (idx == g_activeTab || idx < 0 || idx >= static_cast<int>(g_bookTabs.size())) return;
    DetachActiveBook();
    AttachTab(idx);
    SetFocus(g_view);
}

void CloseBookTab(int idx) {
    if (idx < 0 || idx >= static_cast<int>(g_bookTabs.size())) return;
    if (idx != g_activeTab) {
        // 非活动书：快照（连 Book 本体）直接析构，活动书不受扰。
        g_bookTabs.erase(g_bookTabs.begin() + idx);
        if (idx < g_activeTab) --g_activeTab;
        UpdateBookTabBar();
        return;
    }
    PersistActiveBook();
    g_book.reset(); // 关闭即弃其视图状态（页码/预设已在 Persist 落盘）
    ClearActiveBookUI();
    g_bookTabs.erase(g_bookTabs.begin() + idx);
    g_activeTab = -1;
    if (!g_bookTabs.empty()) {
        int next = std::min(idx, static_cast<int>(g_bookTabs.size()) - 1);
        AttachTab(next);
    }
    UpdateBookTabBar();
    LayoutMain();
}

// 兼容旧调用点（菜单/快捷键 Ctrl+W）：关闭活动书。
void CloseBook() {
    if (g_activeTab >= 0) {
        CloseBookTab(g_activeTab);
        return;
    }
    if (g_book) { // 无标签的遗留路径（防御）
        PersistActiveBook();
        g_book.reset();
        ClearActiveBookUI();
    }
}

// 按归一化路径找已打开的标签（判重）；没有返回 -1。
int FindBookTab(const std::wstring& path) {
    std::wstring key = NormalizePathKey(path);
    for (size_t i = 0; i < g_bookTabs.size(); ++i)
        if (NormalizePathKey(g_bookTabs[i]->path) == key) return static_cast<int>(i);
    return -1;
}

// 退出时保存多书会话：全部标签路径（按标签序）+ 活动下标，并顺手把
// 每本书的页码/管线参数落盘（与切书/关书同一口径）。
void SaveSessionState() {
    std::vector<std::wstring> paths;
    bool persistOk = true;
    for (size_t i = 0; i < g_bookTabs.size(); ++i) {
        const BookTabState& t = *g_bookTabs[i];
        if (static_cast<int>(i) == g_activeTab && g_book) {
            paths.push_back(g_bookPath);
            if (g_cur >= 0) persistOk &= SaveBookLastPage(g_iniPath, g_bookPath, g_cur);
            persistOk &= SavePipePresetForBook(g_iniPath, g_bookPath, g_pipe.Signature());
        } else {
            paths.push_back(t.path);
            if (t.cur >= 0) persistOk &= SaveBookLastPage(g_iniPath, t.path, t.cur);
            persistOk &= SavePipePresetForBook(g_iniPath, t.path, t.pipe.Signature());
        }
    }
    persistOk &= SaveSessionBooks(g_iniPath, paths, g_activeTab < 0 ? 0 : g_activeTab);
    PersistWarn(persistOk);
}

// initialPage >= 0 时跳到该页；-1 = 按设置恢复本书上次页码（无则首页）。
// quiet=true（会话恢复批量打开）：不弹窗、不问密码（只试密码表），失败静默跳过。
// forceReload=true（体检修复/目录与书目编辑后重开同一路径）：先关掉已开的
// 同名标签再全新载入（磁盘文件已变，切过去看旧内容是错的）。
// ★path 必须按值传（v1.4.1 缺陷八定案）：编辑器调用点传的正是全局 g_bookPath，
// forceReload 内部 CloseBookTab→ClearActiveBookUI 会 clear 掉 g_bookPath——若按
// const& 传，形参即该全局的别名，关书顺手把待开路径清空，OpenBook("") 必失败、
// 书关掉回不来（真机 v1.4.0 保存 BookInfo 后标签消失即此病）。按值拷贝断别名。
void OpenBookFromPath(std::wstring path, int initialPage = -1, bool quiet = false,
                      bool forceReload = false) {
    if (forceReload) {
        int ex = FindBookTab(path);
        if (ex >= 0) CloseBookTab(ex);
    } else {
        int ex = FindBookTab(path);
        if (ex >= 0) { // 同路径已打开：切到那个标签，不重复开
            SwitchBookTab(ex);
            if (initialPage >= 0) GoToPage(initialPage);
            SetFocus(g_view);
            return;
        }
    }
    std::wstring err;
    // 加密包：先拿密码表里的已存密码依次试；全落空再弹窗要密码（错了重问）。
    OpenBookOptions opt;
    for (const auto& w : g_passwords) opt.passwords.push_back(WideToAcp(w));
    auto book = OpenBook(path, err, &opt);
    while (!book && opt.passwordRequired && !quiet) {
        std::wstring label =
            opt.passwordFailed
                ? L"密码不正确，请重新输入本书的打开密码（ZipCrypto）："
                : L"本书已加密（ZipCrypto），请输入打开密码：";
        std::wstring pw;
        bool save = false;
        if (!PromptPassword(g_main, label, pw, save)) return; // 取消 = 不打开
        opt.passwords = {WideToAcp(pw)};
        opt.passwordRequired = false;
        opt.passwordFailed = false;
        opt.usedPassword.clear();
        book = OpenBook(path, err, &opt);
        if (book && save && !opt.usedPassword.empty() &&
            AddPassword(g_passwords, AcpToWide(opt.usedPassword))) {
            PersistWarn(SavePasswords(g_iniPath, g_passwords));
        }
        if (!book && !opt.passwordRequired) break; // 非密码类错误，出去统一报错
    }
    if (!book) {
        if (!quiet) MsgBox(g_main, err.c_str(), L"打开失败", MB_ICONERROR);
        return;
    }
    // 新书入标签：先把活动书收进它的快照，再挂接新书。
    if (g_book) DetachActiveBook();
    auto tab = std::make_unique<BookTabState>();
    tab->path = path;
    tab->password = opt.usedPassword;
    tab->title = book->title;
    // 视图状态继承当前全局（与旧版开书行为一致：显示模式/缩放不因换书而变）；
    // 该书被切走/关闭时捕获自己的快照，此后以快照为准。
    tab->zoom = g_zoom;
    tab->customScale = g_customScale;
    tab->dispMode = g_dispMode;
    tab->flipRTL = g_flipRTL;
    tab->firstAlone = g_firstAlone;
    tab->rot = g_rot;
    g_bookTabs.push_back(std::move(tab));
    g_activeTab = static_cast<int>(g_bookTabs.size()) - 1;
    g_book = std::move(book);
    g_bookPath = path;
    g_bookPassword = opt.usedPassword;
    // 二期：载入本书的管线参数（按书预设 -> 缺省预设 -> 空参数），开关取全局设置。
    {
        std::string sig = LoadPipePresetForBook(g_iniPath, path);
        if (sig.empty()) sig = LoadPipeDefault(g_iniPath);
        PipeParams pp;
        g_pipe = PipeParams::Parse(sig, pp) ? pp : PipeParams();
        g_pipeOn = g_set.pipeOn;
    }
    g_bookTabs[static_cast<size_t>(g_activeTab)]->pipe = g_pipe;
    RebuildDisp();
    SetWindowTextW(g_main, g_book->title.c_str());
    BuildTree();
    RebuildSegmentCombo();
    RefreshBookmarkList();
    g_mru.Add(path);
    PersistWarn(SaveMru(g_iniPath, g_mru));
    RebuildMruMenu();
    int target = 0;
    if (initialPage >= 0) {
        target = initialPage;
    } else if (g_set.restoreLastPage) {
        int p = LoadBookLastPage(g_iniPath, path);
        if (p >= 0) target = p;
    }
    if (!g_book->pages.empty()) GoToPage(target);
    RefreshToolbarChecks();
    UpdateBookTabBar();
    LayoutMain();
    SetFocus(g_view);
}

// ---------- 底部书标签栏（自绘控件） ----------
// 一书一签（签文 = 书名），按打开顺序排，活动签高亮；放不下时左端出
// ◀▶ 滚动箭头（照原版阅读器 底部切换条）。关闭三路：签上 ✕、
// 中键、右键菜单。几何在 ComputeTabGeom 里一次算清，绘制与命中共用。
void ComputeTabGeom(int clientW) {
    g_tabGeom.clear();
    g_tabArrows = false;
    int total = 0;
    std::vector<int> widths;
    HDC dc = GetDC(g_bookBar);
    HFONT old = nullptr;
    if (dc && g_uiFont) old = reinterpret_cast<HFONT>(SelectObject(dc, g_uiFont));
    for (const auto& t : g_bookTabs) {
        int w = Scale(180);
        if (dc) {
            SIZE sz{};
            GetTextExtentPoint32W(dc, t->title.c_str(), static_cast<int>(t->title.size()), &sz);
            w = std::clamp(static_cast<int>(sz.cx) + Scale(42), Scale(96), Scale(232));
        }
        widths.push_back(w);
        total += w + Scale(2);
    }
    if (dc) {
        if (old) SelectObject(dc, old);
        ReleaseDC(g_bookBar, dc);
    }
    int arrowsW = 0;
    if (total > clientW - Scale(4) && clientW > Scale(80)) {
        g_tabArrows = true;
        arrowsW = Scale(46);
    }
    int avail = std::max(0, clientW - arrowsW - Scale(4));
    g_tabScrollPx = std::clamp(g_tabScrollPx, 0, std::max(0, total - avail));
    int x = Scale(2) + arrowsW - g_tabScrollPx;
    for (size_t i = 0; i < widths.size(); ++i) {
        TabGeom g;
        // 活动签贴顶（盖住顶边线、与内容区融合）并落到栏底；非活动签是
        // 略矮的浮片。
        bool active = static_cast<int>(i) == g_activeTab;
        g.tab = RECT{x, active ? 1 : Scale(4), x + widths[i],
                     active ? BookBarH() : BookBarH() - 1};
        // 关闭叉落位（v1.3.0 修正，Judy 真机指正）：旧落位让叉压在签片
        // 右端圆角上、视觉上探进相邻签。新口径：叉字形整体收进签内平
        // 直区——字形右尖距签右界 ≥ 圆角半径（Scale(6)）＋Scale(3) 安
        // 全间隙，字形包围盒（含 LineTo 过冲与笔宽）在其纵向跨度内与
        // 右上圆角弧保持 ≥3px 净距；命中区以字形中心为准（宽 16 与旧
        // 版同、高居中于签），右界恒在签内，点相邻签左缘只会命中相
        // 邻签。文本矩形右界随 close.left 走（见绘制段），窄签时宁可
        // 多截断一字也保证叉与文本的间距。
        {
            int gs = std::max(10, Scale(11)); // 叉字形边长（与绘制段同口径）
            int ge = gs / 2 + 2;              // 字形半包围（过冲＋笔宽余量）
            int inset = Scale(6) + Scale(3); // 圆角半径＋安全间隙
            int ccx = x + widths[i] - inset - ge;
            int ccy = (g.tab.top + g.tab.bottom) / 2;
            int hw = Scale(8), hh2 = Scale(10);
            g.close = RECT{ccx - hw, std::max(0, ccy - hh2), ccx + hw,
                           std::min(BookBarH(), ccy + hh2)};
        }
        g_tabGeom.push_back(g);
        x += widths[i] + Scale(2);
    }
    if (g_tabArrows) {
        g_tabArrowL = RECT{Scale(2), Scale(3), Scale(23), BookBarH() - 1};
        g_tabArrowR = RECT{Scale(25), Scale(3), Scale(46), BookBarH() - 1};
    }
}

void EnsureActiveTabVisible() {
    if (!g_bookBar || g_activeTab < 0) return;
    RECT rc;
    GetClientRect(g_bookBar, &rc);
    int W = rc.right - rc.left;
    ComputeTabGeom(W);
    if (g_activeTab >= static_cast<int>(g_tabGeom.size())) return;
    const RECT& tr = g_tabGeom[static_cast<size_t>(g_activeTab)].tab;
    int leftBound = g_tabArrows ? Scale(50) : Scale(2);
    if (tr.left < leftBound) {
        g_tabScrollPx -= (leftBound - tr.left);
    } else if (tr.right > W - Scale(2)) {
        g_tabScrollPx += (tr.right - (W - Scale(2)));
    }
    if (g_tabScrollPx < 0) g_tabScrollPx = 0;
    ComputeTabGeom(W);
}

void UpdateBookTabBar() {
    if (!g_bookBar) return;
    EnsureActiveTabVisible();
    InvalidateRect(g_bookBar, nullptr, FALSE);
}

void LayoutBookTabBar() {
    if (!g_bookBar) return;
    RECT rc;
    GetClientRect(g_bookBar, &rc);
    ComputeTabGeom(rc.right - rc.left);
    InvalidateRect(g_bookBar, nullptr, FALSE);
}

// 命中测试：返回标签下标（-1 = 无）；onClose 非空时回填是否落在 ✕ 上。
int TabHitTest(POINT pt, bool* onClose) {
    if (onClose) *onClose = false;
    for (size_t i = 0; i < g_tabGeom.size(); ++i) {
        if (PtInRect(&g_tabGeom[i].close, pt)) {
            if (onClose) *onClose = true;
            return static_cast<int>(i);
        }
        if (PtInRect(&g_tabGeom[i].tab, pt)) return static_cast<int>(i);
    }
    return -1;
}

void DrawTabTriangle(HDC dc, const RECT& r, bool left) {
    int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    POINT pts[3];
    if (left) {
        pts[0] = {cx + 3, cy - 5};
        pts[1] = {cx + 3, cy + 5};
        pts[2] = {cx - 4, cy};
    } else {
        pts[0] = {cx - 3, cy - 5};
        pts[1] = {cx - 3, cy + 5};
        pts[2] = {cx + 4, cy};
    }
    HBRUSH br = CreateSolidBrush(GetSysColor(COLOR_BTNTEXT));
    HPEN pen = CreatePen(PS_SOLID, 1, GetSysColor(COLOR_BTNTEXT));
    HGDIOBJ ob = SelectObject(dc, br);
    HGDIOBJ op = SelectObject(dc, pen);
    Polygon(dc, pts, 3);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(br);
    DeleteObject(pen);
}

LRESULT CALLBACK BookTabsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g_tabTip = CreateWindowExW(0, TOOLTIPS_CLASSW, nullptr,
                                       WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT,
                                       CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, hwnd,
                                       nullptr, g_inst, nullptr);
            if (g_tabTip) {
                TOOLINFOW ti{};
                ti.cbSize = sizeof(ti);
                ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
                ti.hwnd = hwnd;
                ti.uId = reinterpret_cast<UINT_PTR>(hwnd);
                ti.lpszText = LPSTR_TEXTCALLBACKW;
                SendMessageW(g_tabTip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
                if (g_uiFont) SendMessageW(g_tabTip, WM_SETFONT, reinterpret_cast<WPARAM>(g_uiFont), TRUE);
            }
            return 0;
        }
        case WM_SIZE:
            LayoutBookTabBar();
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            int W = rc.right - rc.left;
            ComputeTabGeom(W);
            // 栏底压暗一档托住签片（v1.2.0 视觉升级：现代浏览器式标签）。
            HBRUSH bg = CreateSolidBrush(RGB(0xE1, 0xE1, 0xE1));
            FillRect(dc, &rc, bg);
            DeleteObject(bg);
            // 顶边分隔线（与页码单元同灰 #ABABB3 家族）先全宽画；活动签
            // 贴顶绘制、自身亮填充盖住其跨度内的线段，与内容区融为一体。
            HBRUSH lineBr = CreateSolidBrush(RGB(0xAB, 0xAB, 0xB3));
            RECT top{0, 0, W, 1};
            FillRect(dc, &top, lineBr);
            HFONT old = nullptr;
            if (g_uiFont) old = reinterpret_cast<HFONT>(SelectObject(dc, g_uiFont));
            SetBkMode(dc, TRANSPARENT);
            if (g_tabArrows) {
                // 溢出箭头：无边框、只画三角（行为/命中不变）。
                DrawTabTriangle(dc, g_tabArrowL, true);
                DrawTabTriangle(dc, g_tabArrowR, false);
            }
            const int rad = Scale(6); // 签片顶部圆角半径
            for (size_t i = 0; i < g_tabGeom.size(); ++i) {
                const TabGeom& g = g_tabGeom[i];
                if (g.tab.right < 0 || g.tab.left > W) continue;
                bool active = static_cast<int>(i) == g_activeTab;
                bool hover = static_cast<int>(i) == g_tabHover;
                COLORREF fillC = active ? GetSysColor(COLOR_WINDOW)
                                        : (hover ? RGB(0xEC, 0xEC, 0xEC) : RGB(0xD8, 0xD8, 0xD8));
                // 签片路径：顶部两角圆角、底部平直（活动签落到栏底）。
                // 圆角用 6 段折线逼近，禁用 ArcTo（v1.4.1 缺陷五定案）：
                // 真机 GDI 的 ArcTo 按当前弧向（默认逆时针）从起点角度
                // 扫到终点角度——右上角的起点（正上）到终点（正右）逆
                // 时针要绕 270° 远路，路径里多出一整圈近全圆的弧段，
                // StrokeAndFillPath 的 ALTERNATE 填充把角圆盘整块翻转
                // 成未填充：活动签右上出现一个与圆角同心同半径的栏底
                // 色圆斑（Judy 真机截图＋像素拟合：圆心 (right−rad,
                // top+rad)、半径 rad，正压在 ✕ 右上方）。Wine 的
                // ArcTo 取近路 90°，故 v1.2.0/v1.3.0 两轮 Wine 截图
                // 都验不出；v1.3.0 删掉的只是 v1.2.0 的淡红叉底，圆
                // 斑本体是这条弧，与叉无关。折线路径在两种 GDI 下逐
                // 像素一致，简单多边形亦与填充模式无关。
                const double kPi = 3.141592653589793;
                auto arcSeg = [&](int ccx, int ccy, double a0, double a1) {
                    const int kSegs = 6;
                    for (int k = 1; k <= kSegs; ++k) {
                        double a = a0 + (a1 - a0) * k / kSegs;
                        LineTo(dc,
                               ccx + static_cast<int>(std::lround(rad * std::cos(a))),
                               ccy + static_cast<int>(std::lround(rad * std::sin(a))));
                    }
                };
                BeginPath(dc);
                MoveToEx(dc, g.tab.left, g.tab.bottom, nullptr);
                LineTo(dc, g.tab.left, g.tab.top + rad);
                arcSeg(g.tab.left + rad, g.tab.top + rad, kPi, kPi * 1.5);
                LineTo(dc, g.tab.right - rad, g.tab.top);
                arcSeg(g.tab.right - rad, g.tab.top + rad, kPi * 1.5, kPi * 2.0);
                LineTo(dc, g.tab.right, g.tab.bottom);
                EndPath(dc);
                HBRUSH fill = CreateSolidBrush(fillC);
                HPEN edge = CreatePen(PS_SOLID, 1, RGB(0xAB, 0xAB, 0xB3));
                HGDIOBJ ob = SelectObject(dc, fill);
                HGDIOBJ op = SelectObject(dc, edge);
                StrokeAndFillPath(dc);
                SelectObject(dc, ob);
                SelectObject(dc, op);
                DeleteObject(fill);
                DeleteObject(edge);
                SetTextColor(dc, active ? GetSysColor(COLOR_BTNTEXT) : RGB(0x55, 0x55, 0x55));
                RECT tr = g.tab;
                tr.left += Scale(8);
                tr.right = g.close.left - Scale(2);
                DrawTextW(dc, g_bookTabs[i]->title.c_str(), -1, &tr,
                          DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_LEFT);
                // 关闭叉（轻量化）：无边框细线 ✕、中性灰、约 11px，
                // 以命中区中心为准绘制（落位口径见 ComputeTabGeom）。
                // 悬停反馈只变色（转深红），不垫任何底——v1.2.0 的淡红
                // 圆角底在小尺寸下读成一个圆点，Judy 指正怪异，v1.3.0
                // 已去除；但她真机上圆点仍在——那是签片右上圆角的
                // ArcTo 弧盘伪影（见上方路径注释，v1.4.1 折线化根治），
                // 与叉本身无关。标签栏内无其他圆形点状装饰（溢出箭头
                // 为三角、签片圆角是签形本身）。
                bool closeHover = static_cast<int>(i) == g_tabHoverClose;
                COLORREF xCol = closeHover ? RGB(0xC4, 0x2B, 0x2B)
                                            : (active ? RGB(0x59, 0x59, 0x59) : RGB(0xA6, 0xA6, 0xA6));
                HPEN pen = CreatePen(PS_SOLID, g_dpi >= 144 ? 2 : 1, xCol);
                HGDIOBJ op3 = SelectObject(dc, pen);
                int gs = std::max(10, Scale(11)); // 叉字形边长 ~11px
                int cx = (g.close.left + g.close.right) / 2, cy = (g.close.top + g.close.bottom) / 2;
                int hh = gs / 2;
                MoveToEx(dc, cx - hh, cy - hh, nullptr);
                LineTo(dc, cx + hh + 1, cy + hh + 1);
                MoveToEx(dc, cx + hh, cy - hh, nullptr);
                LineTo(dc, cx - hh - 1, cy + hh + 1);
                SelectObject(dc, op3);
                DeleteObject(pen);
            }
            DeleteObject(lineBr);
            if (old) SelectObject(dc, old);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (g_tabArrows && PtInRect(&g_tabArrowL, pt)) {
                g_tabScrollPx = std::max(0, g_tabScrollPx - Scale(160));
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (g_tabArrows && PtInRect(&g_tabArrowR, pt)) {
                g_tabScrollPx += Scale(160); // ComputeTabGeom 里钳到上限
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            bool onClose = false;
            int hit = TabHitTest(pt, &onClose);
            if (hit >= 0) {
                if (onClose) CloseBookTab(hit);
                else SwitchBookTab(hit);
            }
            return 0;
        }
        case WM_MBUTTONDOWN: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            int hit = TabHitTest(pt, nullptr);
            if (hit >= 0) CloseBookTab(hit);
            return 0;
        }
        case WM_RBUTTONUP: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            int hit = TabHitTest(pt, nullptr);
            if (hit < 0) return 0;
            if (hit != g_activeTab) SwitchBookTab(hit);
            HMENU pop = CreatePopupMenu();
            AppendMenuW(pop, MF_STRING, 1, L"关闭本书");
            AppendMenuW(pop, MF_STRING, 2, L"关闭其他书");
            AppendMenuW(pop, MF_STRING, 3, L"关闭全部书");
            POINT sp = pt;
            ClientToScreen(hwnd, &sp);
            int cmd = static_cast<int>(TrackPopupMenu(pop, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                                      sp.x, sp.y, 0, hwnd, nullptr));
            DestroyMenu(pop);
            if (cmd == 1) {
                CloseBookTab(hit);
            } else if (cmd == 2) {
                // 从后往前关掉除 hit 外的全部（下标稳定性）
                for (int i = static_cast<int>(g_bookTabs.size()) - 1; i >= 0; --i)
                    if (i != hit) CloseBookTab(i);
            } else if (cmd == 3) {
                while (!g_bookTabs.empty()) CloseBookTab(static_cast<int>(g_bookTabs.size()) - 1);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            bool onClose = false;
            int hit = TabHitTest(pt, &onClose);
            int newClose = onClose ? hit : -1;
            if (hit != g_tabHover || newClose != g_tabHoverClose) {
                g_tabHover = hit;
                g_tabHoverClose = newClose;
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                InvalidateRect(hwnd, nullptr, FALSE); // 悬停提亮/叉悬停态跟随
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            if (g_tabHover != -1 || g_tabHoverClose != -1) {
                g_tabHover = -1;
                g_tabHoverClose = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            g_tabScrollPx = std::max(0, g_tabScrollPx - delta / 2);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_NOTIFY: {
            auto* hdr = reinterpret_cast<LPNMHDR>(lp);
            if (hdr->hwndFrom == g_tabTip && hdr->code == TTN_GETDISPINFOW) {
                auto* di = reinterpret_cast<NMTTDISPINFOW*>(lp);
                static wchar_t tipBuf[1024];
                if (g_tabHover >= 0 && g_tabHover < static_cast<int>(g_bookTabs.size())) {
                    const BookTabState& t = *g_bookTabs[static_cast<size_t>(g_tabHover)];
                    // 书名 + 换行 + 全路径（原版悬停同式样）。文案走
                    // viewlogic 纯函数：书名来自书文件、无长度约束，定长
                    // 缓冲直接 swprintf_s 拼会触发 UCRT 约束违反（v1.6.4
                    // A3，与 v1.6.2 书签两处同一类隐患）；纯函数已显式
                    // 截断（结果恒 <= 604 字），拷入 1024 缓冲有界。
                    std::wstring tip = BuildTabTooltip(t.title, t.path);
                    size_t n = std::min(tip.size(), std::size(tipBuf) - 1);
                    std::copy(tip.begin(), tip.begin() + static_cast<long>(n), tipBuf);
                    tipBuf[n] = L'\0';
                } else {
                    tipBuf[0] = L'\0';
                }
                di->lpszText = tipBuf;
                return 0;
            }
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void DoOpenFile() {
    wchar_t file[1024] = L"";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_main;
    ofn.lpstrFilter = L"可打开的图书 (*.uvz;*.zip;*.tif;*.tiff;*.pdf;*.djvu;*.djv)\0"
                      L"*.uvz;*.zip;*.tif;*.tiff;*.pdf;*.djvu;*.djv\0"
                      L"UVZ/ZIP 图书包 (*.uvz;*.zip)\0*.uvz;*.zip\0"
                      L"多页 TIFF (*.tif;*.tiff)\0*.tif;*.tiff\0"
                      L"PDF 文档 (*.pdf)\0*.pdf\0"
                      L"所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = static_cast<DWORD>(std::size(file));
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_ENABLEHOOK | OFN_EXPLORER;
    ofn.lpfnHook = CenterOfnHookProc; // v1.4.2：弹窗居中通则
    if (GetOpenFileNameW(&ofn)) OpenBookFromPath(file);
}

void DoOpenFolder() {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IFileOpenDialog, reinterpret_cast<void**>(&dlg)))) return;
    FILEOPENDIALOGOPTIONS opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    if (SUCCEEDED(dlg->Show(g_main))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                OpenBookFromPath(path);
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dlg->Release();
}

// ---------- 指定页对话框（沿用第一块） ----------
INT_PTR CALLBACK GotoDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd); {
            wchar_t label[64];
            int total = DispCount();
            swprintf_s(label, L"页码（1 - %d）：", total);
            SetDlgItemTextW(hwnd, 1000, label);
            SetDlgItemInt(hwnd, 1001, g_cur >= 0 ? g_cur + 1 : 1, FALSE);
            SetFocus(GetDlgItem(hwnd, 1001));
            return FALSE;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK) {
                BOOL ok = FALSE;
                UINT v = GetDlgItemInt(hwnd, 1001, &ok, FALSE);
                int total = DispCount();
                if (!ok || v < 1 || static_cast<int>(v) > total) {
                    MsgBox(hwnd, L"页码超出范围", kAppTitle, MB_ICONWARNING);
                    return TRUE;
                }
                EndDialog(hwnd, static_cast<INT_PTR>(v));
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) { EndDialog(hwnd, 0); return TRUE; }
            break;
    }
    return FALSE;
}

void DoGotoPage() {
    if (!g_book || g_book->pages.empty()) return;
    TemplateBuilder t;
    BeginDlgTemplate(t, L"跳至指定页", 190, 64, 4);
    t.Item(WS_CHILD | WS_VISIBLE, 8, 8, 120, 10, 1000, 0x0082, L"页码：");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER | ES_AUTOHSCROLL,
           8, 22, 60, 13, 1001, 0x0081, L"");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 76, 42, 50, 14, IDOK, 0x0080, L"确定");
    t.Item(WS_CHILD | WS_VISIBLE, 132, 42, 50, 14, IDCANCEL, 0x0080, L"取消");
    INT_PTR r = DialogBoxIndirectParamW(g_inst,
                                        reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                        g_main, GotoDlgProc, 0);
    if (r > 0) GoToPage(static_cast<int>(r) - 1);
}

// ---------- 自定义缩放对话框（预设档位 + 自定义百分比） ----------
const int kZoomPresets[] = {25, 50, 75, 100, 150, 200, 400};

INT_PTR CALLBACK ZoomDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd); {
            int cur = static_cast<int>(g_scale * 100 + 0.5);
            int match = -1;
            for (int i = 0; i < 7; ++i)
                if (kZoomPresets[i] == cur) match = i;
            if (match >= 0) {
                CheckDlgButton(hwnd, 1700 + match, BST_CHECKED);
            } else {
                CheckDlgButton(hwnd, 1710, BST_CHECKED);
            }
            SetDlgItemInt(hwnd, 1711, static_cast<UINT>(cur), FALSE);
            return TRUE;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK) {
                int pct = -1;
                for (int i = 0; i < 7; ++i)
                    if (IsDlgButtonChecked(hwnd, 1700 + i) == BST_CHECKED) pct = kZoomPresets[i];
                if (IsDlgButtonChecked(hwnd, 1710) == BST_CHECKED) {
                    BOOL ok = FALSE;
                    UINT v = GetDlgItemInt(hwnd, 1711, &ok, FALSE);
                    if (!ok || v < 5 || v > 800) {
                        MsgBox(hwnd, L"百分比须在 5–800 之间", kAppTitle, MB_ICONWARNING);
                        return TRUE;
                    }
                    pct = static_cast<int>(v);
                }
                if (pct > 0) {
                    g_zoom = ZoomMode::Custom;
                    g_customScale = pct / 100.0;
                    RefreshView();
                }
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) { EndDialog(hwnd, 0); return TRUE; }
            break;
    }
    return FALSE;
}

void DoZoomCustom() {
    if (!g_book) return;
    TemplateBuilder t;
    BeginDlgTemplate(t, L"缩放", 210, 150, 12); // v1.6.1 修：实际追加 12 控件（7 预设单选＋自定义/编辑/%/确定/取消），原声明 11 致末位「取消」按钮被模板截断不创建（同整理书签一类计数差）
    for (int i = 0; i < 7; ++i) {
        wchar_t label[16];
        swprintf_s(label, L"%d%%", kZoomPresets[i]);
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | (i == 0 ? WS_GROUP : 0),
               12, static_cast<short>(10 + i * 15), 60, 12, static_cast<WORD>(1700 + i), 0x0080, label);
    }
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON, 96, 10, 60, 12, 1710, 0x0080, L"自定义：");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 96, 26, 46, 13, 1711, 0x0081, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 146, 28, 16, 10, 1712, 0x0082, L"%");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 56, 124, 64, 16, IDOK, 0x0080, L"确定");
    t.Item(WS_CHILD | WS_VISIBLE, 130, 124, 64, 16, IDCANCEL, 0x0080, L"取消");
    DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                            g_main, ZoomDlgProc, 0);
}

// ---------- 密码表管理 ----------
void FillPasswordList(HWND hwnd) {
    HWND list = GetDlgItem(hwnd, 2400);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (const auto& pw : g_passwords) {
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(pw.c_str()));
    }
}

INT_PTR CALLBACK PasswordsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd);
            FillPasswordList(hwnd);
            return TRUE;
        case WM_COMMAND:
            if (LOWORD(wp) == 2401) { // 删除选中
                HWND list = GetDlgItem(hwnd, 2400);
                LRESULT sel = SendMessageW(list, LB_GETCURSEL, 0, 0);
                if (sel != LB_ERR && sel < static_cast<LRESULT>(g_passwords.size())) {
                    g_passwords.erase(g_passwords.begin() + sel);
                    PersistWarn(SavePasswords(g_iniPath, g_passwords));
                    FillPasswordList(hwnd);
                }
                return TRUE;
            }
            if (LOWORD(wp) == 2402) { // 清空全部
                if (!g_passwords.empty() &&
                    MsgBox(hwnd, L"确定要清空全部已保存密码吗？", kAppTitle,
                                MB_YESNO | MB_ICONWARNING) == IDYES) {
                    g_passwords.clear();
                    PersistWarn(SavePasswords(g_iniPath, g_passwords));
                    FillPasswordList(hwnd);
                }
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) { EndDialog(hwnd, 0); return TRUE; }
            break;
    }
    return FALSE;
}

void DoPasswords() {
    TemplateBuilder t;
    BeginDlgTemplate(t, L"密码表（ZipCrypto 加密包）", 280, 168, 5);
    t.Item(WS_CHILD | WS_VISIBLE, 8, 6, 264, 10, 2403, 0x0082,
           L"打开加密包时会先依次试这些已存密码：");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | WS_VSCROLL,
           8, 20, 264, 108, 2400, 0x0083, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 8, 134, 84, 16, 2401, 0x0080, L"删除选中");
    t.Item(WS_CHILD | WS_VISIBLE, 98, 134, 84, 16, 2402, 0x0080, L"清空全部");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 196, 134, 76, 16, IDCANCEL, 0x0080, L"关闭");
    DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                            g_main, PasswordsDlgProc, 0);
}

// ---------- 设置对话框 ----------
// 工具栏按钮显隐清单（与 BuildToolbar 的按钮集合一致，顺序即设置里的排列）。
const int kTbSettingCmds[] = {IDM_OPEN,     IDM_CLOSE,    IDM_VIEW_PANEL, IDM_FIRST,
                              IDM_PREV,     IDM_NEXT,     IDM_LAST,       IDM_DISP_CONT,
                              IDM_DISP_DUAL, IDM_DISP_SINGLE, IDM_FITPAGE, IDM_ZOOMOUT,
                              IDM_ZOOMIN,   IDM_ROT_LEFT, IDM_ROT_RIGHT,  IDM_EXPORTPDF,
                              IDM_HEALTH};
const wchar_t* kTbSettingNames[] = {L"打开",   L"关闭",     L"左侧面板", L"第一页",
                                    L"上一页", L"下一页",   L"最末页",   L"连续显示",
                                    L"双页并排", L"单页显示", L"适合页面", L"缩小",
                                    L"放大",   L"左旋 90°", L"右旋 90°", L"转 PDF",
                                    L"包体检"};

INT_PTR CALLBACK SettingsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd);
            CheckDlgButton(hwnd, 1800, g_set.restoreSession ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 1801, g_set.restoreLastPage ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 1830, g_set.tocShowPage ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(hwnd, 1832, g_set.explorerShell ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 1833, g_set.fileAssoc ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 1810, g_set.toolbarIconSize == 32 ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 1811, g_set.toolbarIconSize == 24 ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 1812, g_set.toolbarIconSize == 16 ? BST_CHECKED : BST_UNCHECKED);
            for (size_t i = 0; i < std::size(kTbSettingCmds); ++i)
                CheckDlgButton(hwnd, static_cast<UINT>(1900 + i),
                               TbCmdHidden(kTbSettingCmds[i]) ? BST_UNCHECKED : BST_CHECKED);
            RefreshOcrStatus();
            SetDlgItemTextW(hwnd, 1840, g_ocrStatus.statusLine.c_str());
            SetDlgItemTextW(hwnd, 1841,
                            g_ocrStatus.pack.present
                                ? (L"组件包：已检测到 ocrpack " + g_ocrStatus.pack.version +
                                   (g_ocrStatus.pack.v5Present ? L"（含 v4+v5 模型）"
                                                               : L"（仅 v4 模型）"))
                                      .c_str()
                            : g_ocrStatus.pack.dirExists
                                ? L"组件包：目录存在，但版本文件缺失或主版本不匹配"
                                : L"组件包：未安装（程序目录下无 ocrpack）");
            {
                HWND combo = GetDlgItem(hwnd, 1843);
                const wchar_t* opts[4] = {L"自动（组件包 v4 优先）", L"组件包 v4",
                                          L"组件包 v5", L"系统 OCR"};
                for (const wchar_t* o : opts)
                    SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(o));
                SendMessageW(combo, CB_SETCURSEL,
                             static_cast<WPARAM>(std::clamp(g_set.ocrVariant, 0, 3)), 0);
            }
            return TRUE;
        case WM_COMMAND:
            if (LOWORD(wp) == 1831) { // 密码表管理…
                DoPasswords();
                return TRUE;
            }
            if (LOWORD(wp) == IDOK) {
                g_set.restoreSession = IsDlgButtonChecked(hwnd, 1800) == BST_CHECKED;
                g_set.restoreLastPage = IsDlgButtonChecked(hwnd, 1801) == BST_CHECKED;
                bool tocPg = IsDlgButtonChecked(hwnd, 1830) == BST_CHECKED;
                bool tocChanged = tocPg != g_set.tocShowPage;
                g_set.tocShowPage = tocPg;
                int px = IsDlgButtonChecked(hwnd, 1810) == BST_CHECKED ? 32
                       : IsDlgButtonChecked(hwnd, 1812) == BST_CHECKED ? 16 : 24;
                if (px != g_set.toolbarIconSize) {
                    SetToolbarIconSize(px);
                    SendMessageW(g_main, WM_SIZE, 0, 0); // 工具栏高度变了，触发重排
                }
                std::wstring hidden;
                for (size_t i = 0; i < std::size(kTbSettingCmds); ++i) {
                    if (IsDlgButtonChecked(hwnd, static_cast<UINT>(1900 + i)) != BST_CHECKED) {
                        if (!hidden.empty()) hidden += L",";
                        hidden += std::to_wstring(kTbSettingCmds[i]);
                    }
                }
                bool tbChanged = hidden != g_set.hiddenTbCmds;
                g_set.hiddenTbCmds = hidden;
                {
                    LRESULT sel = SendDlgItemMessageW(hwnd, 1843, CB_GETCURSEL, 0, 0);
                    g_set.ocrVariant = (sel == CB_ERR) ? 0 : std::clamp(static_cast<int>(sel), 0, 3);
                }
                // 资源管理器集成：状态变了才动注册表；注册/注销失败时弹提示，
                // 设置里保持旧值（下次打开对话框仍显示旧状态）。
                bool shellNew = IsDlgButtonChecked(hwnd, 1832) == BST_CHECKED;
                if (shellNew != g_set.explorerShell) {
                    std::wstring shellErr;
                    if (SetExplorerShellEnabled(shellNew, shellErr)) {
                        g_set.explorerShell = shellNew;
                    } else {
                        MsgBox(hwnd, (L"资源管理器集成切换失败：" + shellErr).c_str(),
                               kAppTitle, MB_ICONWARNING);
                    }
                }
                // 文件关联：与上面同口径，状态变了才动注册表；失败弹提示，设置保持旧值。
                bool assocNew = IsDlgButtonChecked(hwnd, 1833) == BST_CHECKED;
                if (assocNew != g_set.fileAssoc) {
                    std::wstring assocErr;
                    if (SetFileAssocEnabled(assocNew, assocErr)) {
                        g_set.fileAssoc = assocNew;
                    } else {
                        MsgBox(hwnd, (L"文件关联切换失败：" + assocErr).c_str(),
                               kAppTitle, MB_ICONWARNING);
                    }
                }
                PersistWarn(SaveSettings(g_iniPath, g_set));
                EndDialog(hwnd, IDOK);
                RefreshOcrStatus(); // 变体偏好可能已变，菜单状态行随之更新
                if (tbChanged) RebuildToolbar();
                if (tocChanged) BuildTree();
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) { EndDialog(hwnd, 0); return TRUE; }
            break;
    }
    return FALSE;
}

void DoSettings() {
    TemplateBuilder t;
    BeginDlgTemplate(t, L"设置", 300, 346, 35); // cdit=35：控件数须与下面 t.Item 数一致（v1.6.5 时 34，加 1833 后 35；写少了最后一个控件建不出来）
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 12, 8, 276, 12, 1800, 0x0080,
           L"启动时恢复上次打开的书与页码");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 12, 24, 276, 12, 1801, 0x0080,
           L"打开书时回到该书上次读到的页");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 12, 40, 276, 12, 1830, 0x0080,
           L"在目录中显示页码");
    t.Item(WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 12, 56, 276, 30, 1809, 0x0080, L"工具栏图标大小");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | WS_GROUP, 24, 68, 64, 12, 1810, 0x0080, L"大 32×32");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON, 94, 68, 64, 12, 1811, 0x0080, L"中 24×24");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON, 164, 68, 64, 12, 1812, 0x0080, L"小 16×16");
    // 注意：分组框 ID 不得与下方复选框段 1900..1916 相撞——v1.2.0 时此
    // 框误用 1909，正好等于 i=9「单页显示」的复选框 ID（1900+9），
    // GetDlgItem(1909) 命中的是分组框：WM_INITDIALOG 的 CheckDlgButton
    // 与确定时的 IsDlgButtonChecked 双双落在分组框上（对分组框皆为无
    // 声无效），单页显示恒显示未勾、勾上也不保存（点确定反而把该按钮
    // 写进隐藏表）。v1.3.0 改 1899 并全查其余对话框无同类相撞。
    t.Item(WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 12, 92, 276, 128, 1899, 0x0080,
           L"工具栏按钮（勾选 = 显示）");
    for (size_t i = 0; i < std::size(kTbSettingCmds); ++i) {
        short x = i < 9 ? static_cast<short>(22) : static_cast<short>(158);
        short y = static_cast<short>(106 + (i % 9) * 12);
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, x, y, 128, 12,
               static_cast<WORD>(1900 + i), 0x0080, kTbSettingNames[i]);
    }
    // OCR 分组：当前引擎 + 引擎变体选择 + 组件包状态，内容在
    // SettingsDlgProc 的 WM_INITDIALOG 里按 RefreshOcrStatus 填。
    t.Item(WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 12, 224, 276, 54, 1842, 0x0080, L"OCR");
    t.Item(WS_CHILD | WS_VISIBLE, 22, 235, 256, 10, 1840, 0x0082, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 22, 247, 52, 10, 1844, 0x0082, L"引擎变体：");
    t.Item(WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 76, 246, 202,
           60, 1843, 0x0085, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 22, 263, 256, 10, 1841, 0x0082, L"");
    // 资源管理器集成：一个开关同时控制缩略图与悬停书目信息（两个处理程序
    // 共用 FolioZThumb.dll，注册/注销一起做；默认关）。
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 12, 282, 276, 12, 1832, 0x0080,
           L"在 Windows 资源管理器中显示 UVZ 封面与书目信息");
    // 文件关联：勾选后 .uvz 双击用 FolioZ 打开（与上一个开关同口径：默认关、
    // HKCU 注册、失败保持旧值）；须与主程序单实例配合才不重复开窗口。
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 12, 298, 276, 12, 1833, 0x0080,
           L"将 UVZ 文件关联到 FolioZ（双击用 FolioZ 打开）");
    t.Item(WS_CHILD | WS_VISIBLE, 12, 320, 100, 16, 1831, 0x0080, L"密码表管理…");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 168, 320, 56, 16, IDOK, 0x0080, L"确定");
    t.Item(WS_CHILD | WS_VISIBLE, 232, 320, 56, 16, IDCANCEL, 0x0080, L"取消");
    DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                            g_main, SettingsDlgProc, 0);
}

// ---------- 手动书签 ----------
std::wstring DefaultBookmarkName() {
    if (!g_book || g_cur < 0) return L"书签";
    // 取不晚于当前页的最近一条目录标题作默认名
    std::wstring best;
    for (size_t i = 0; i < g_book->toc.size(); ++i) {
        int target = i < g_book->tocTarget.size() ? g_book->tocTarget[i] : -1;
        int targetDisp = target >= 0 ? SrcToDisp(target) : -1; // 目录目标是源页口径，转显示页再比
        if (targetDisp >= 0 && targetDisp <= g_cur) best = g_book->toc[i].title;
    }
    if (!best.empty()) return best;
    return L"第 " + std::to_wstring(g_cur + 1) + L" 页";
}

void DoAddBookmark() {
    if (!g_book || g_cur < 0) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    std::wstring name = DefaultBookmarkName();
    if (!PromptInput(g_main, L"加入书签", L"书签名称：", name)) return;
    if (TrimW(name).empty()) name = DefaultBookmarkName();
    BookmarkItem bm;
    bm.bookPath = g_bookPath;
    bm.page = g_cur;
    bm.name = name;
    bool added = UpsertBookmark(g_bookmarks, bm);
    bool saved = SaveBookmarks(g_iniPath, g_bookmarks);
    RefreshBookmarkList();
    if (!saved) { // 保存失败不得再报「已添加」（v1.6.4 B1）
        PersistWarn(false);
        return;
    }
    MsgBox(g_main, added ? L"书签已添加" : L"该页已有书签，名称已更新",
                kAppTitle, MB_ICONINFORMATION);
}


// 整理书签对话框：全部书签列表，跳转/改名/删除。
void FillManageList(HWND hwnd) {
    HWND list = GetDlgItem(hwnd, 1950);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < g_bookmarks.size(); ++i) {
        const BookmarkItem& bm = g_bookmarks[i];
        std::wstring file = bm.bookPath;
        size_t slash = file.find_last_of(L"\\/");
        if (slash != std::wstring::npos) file = file.substr(slash + 1);
        // v1.6.2 根治：不用定长缓冲 swprintf_s 拼标签。真机 UCRT 对 _s 系列
        // 的约束违反（超长截断）会走无效参数处理直至进程终止，而 Wine 的
        // CRT 仅返回 -1——这是 Wine 测不出、真机才爆的一类分歧。改为
        // std::wstring 拼接 + 显式截断，任何书签数据都不会让 WM_INITDIALOG
        // 里的填充动作失败。
        if (file.size() > 120) file = file.substr(0, 120) + L"…";
        std::wstring name = bm.name;
        if (name.size() > 200) name = name.substr(0, 200) + L"…";
        std::wstring label = L"[" + file + L"] " + name + L"（第 " +
                             std::to_wstring(bm.page + 1) + L" 页）";
        LRESULT row = SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        SendMessageW(list, LB_SETITEMDATA, row, static_cast<LPARAM>(i));
    }
}

INT_PTR CALLBACK ManageBmDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd);
            FillManageList(hwnd);
            return TRUE;
        case WM_COMMAND: {
            HWND list = GetDlgItem(hwnd, 1950);
            LRESULT sel = SendMessageW(list, LB_GETCURSEL, 0, 0);
            auto selected = [&]() -> size_t {
                if (sel == LB_ERR) return static_cast<size_t>(-1);
                return static_cast<size_t>(SendMessageW(list, LB_GETITEMDATA, sel, 0));
            };
            if (LOWORD(wp) == 1950 && HIWORD(wp) == LBN_DBLCLK) wp = 1951; // 双击 = 跳转
            if (LOWORD(wp) == 1951) { // 跳转
                size_t gi = selected();
                if (gi == static_cast<size_t>(-1) || gi >= g_bookmarks.size()) return TRUE;
                BookmarkItem bm = g_bookmarks[gi];
                EndDialog(hwnd, IDOK);
                if (g_book && g_bookPath == bm.bookPath) GoToPage(bm.page);
                else OpenBookFromPath(bm.bookPath, bm.page);
                return TRUE;
            }
            if (LOWORD(wp) == 1952) { // 改名
                size_t gi = selected();
                if (gi == static_cast<size_t>(-1) || gi >= g_bookmarks.size()) return TRUE;
                std::wstring name = g_bookmarks[gi].name;
                if (PromptInput(hwnd, L"书签改名", L"新名称：", name) && !TrimW(name).empty()) {
                    g_bookmarks[gi].name = name;
                    PersistWarn(SaveBookmarks(g_iniPath, g_bookmarks));
                    FillManageList(hwnd);
                    RefreshBookmarkList();
                }
                return TRUE;
            }
            if (LOWORD(wp) == 1953) { // 删除
                size_t gi = selected();
                if (gi == static_cast<size_t>(-1)) return TRUE;
                if (RemoveBookmarkAt(g_bookmarks, gi)) {
                    PersistWarn(SaveBookmarks(g_iniPath, g_bookmarks));
                    FillManageList(hwnd);
                    RefreshBookmarkList();
                }
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) { EndDialog(hwnd, 0); return TRUE; }
            break;
        }
    }
    return FALSE;
}

void DoManageBookmarks() {
    TemplateBuilder t;
    BeginDlgTemplate(t, L"整理书签", 380, 220, 5); // v1.6.1 修：声明须与下方 Item 数一致（原误写 6，模板 cdit 不符致对话框创建失败、点击无反应）
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | WS_VSCROLL,
           8, 8, 364, 176, 1950, 0x0083, L"");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 8, 194, 70, 16, 1951, 0x0080, L"跳转");
    t.Item(WS_CHILD | WS_VISIBLE, 86, 194, 70, 16, 1952, 0x0080, L"改名");
    t.Item(WS_CHILD | WS_VISIBLE, 164, 194, 70, 16, 1953, 0x0080, L"删除");
    t.Item(WS_CHILD | WS_VISIBLE, 302, 194, 70, 16, IDCANCEL, 0x0080, L"关闭");
    SetLastError(0);
    INT_PTR r = DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                        g_main, ManageBmDlgProc, 0);
    DWORD gle = GetLastError();
    // v1.6.2 根治：创建失败绝不静默。v1.6.1 真机仍报无反应而 Wine 三种
    // 前置状态都正常，说明失败面在 Wine 不可见的真机因素上；无论将来
    // 何种原因让创建失败，用户都必须看到明确报错（含错误码便于回报），
    // 不再是「点了没反应」。
    if (r == -1) {
        wchar_t msg[256];
        swprintf_s(msg, L"整理书签对话框打开失败（系统错误码 %lu）。\n请把此错误码告诉维护者。", gle);
        MsgBox(g_main, msg, kAppTitle, MB_ICONERROR);
    }
}

// ---------- 工具：WIC 转码（PdfExport 的非 JPEG 页转码回调，第二块原样） ----------
bool WicTranscodeToJpeg(const std::vector<uint8_t>& in, std::vector<uint8_t>& outJpeg,
                        PdfImageInfo& info) {
    info = PdfImageInfo{};
    if (!g_wic || in.empty()) return false;
    IStream* stream = SHCreateMemStream(in.data(), static_cast<UINT>(in.size()));
    if (!stream) return false;
    IWICBitmapDecoder* decoder = nullptr;
    HRESULT hr = g_wic->CreateDecoderFromStream(stream, nullptr,
                                                WICDecodeMetadataCacheOnDemand, &decoder);
    stream->Release();
    if (FAILED(hr) || !decoder) return false;
    IWICBitmapFrameDecode* frame = nullptr;
    hr = decoder->GetFrame(0, &frame);
    decoder->Release();
    if (FAILED(hr) || !frame) return false;
    UINT w = 0, h = 0;
    frame->GetSize(&w, &h);
    double dx = 300.0, dy = 300.0;
    frame->GetResolution(&dx, &dy);
    if (dx <= 0) dx = 300.0;
    if (dy <= 0) dy = 300.0;
    GUID fmt{};
    frame->GetPixelFormat(&fmt);
    bool gray = fmt == GUID_WICPixelFormat8bppGray || fmt == GUID_WICPixelFormat16bppGray ||
                fmt == GUID_WICPixelFormatBlackWhite;
    IWICFormatConverter* conv = nullptr;
    hr = g_wic->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr) && conv)
        hr = conv->Initialize(frame, gray ? GUID_WICPixelFormat8bppGray
                                          : GUID_WICPixelFormat24bppBGR,
                              WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    frame->Release();
    if (FAILED(hr) || !conv) {
        if (conv) conv->Release();
        return false;
    }
    bool ok = false;
    IStream* outStream = nullptr;
    CreateStreamOnHGlobal(nullptr, TRUE, &outStream);
    IWICBitmapEncoder* encoder = nullptr;
    if (outStream && SUCCEEDED(g_wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder)) &&
        encoder && SUCCEEDED(encoder->Initialize(outStream, WICBitmapEncoderNoCache))) {
        IWICBitmapFrameEncode* fe = nullptr;
        IPropertyBag2* props = nullptr;
        if (SUCCEEDED(encoder->CreateNewFrame(&fe, &props)) && fe) {
            if (props) {
                PROPBAG2 pb{};
                pb.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
                VARIANT v;
                VariantInit(&v);
                v.vt = VT_R4;
                v.fltVal = 0.9f;
                props->Write(1, &pb, &v);
            }
            HRESULT ihr = fe->Initialize(props);
            if (props) props->Release();
            if (SUCCEEDED(ihr) && SUCCEEDED(fe->SetSize(w, h)) &&
                SUCCEEDED(fe->SetResolution(dx, dy)) &&
                SUCCEEDED(fe->WriteSource(conv, nullptr)) && SUCCEEDED(fe->Commit()) &&
                SUCCEEDED(encoder->Commit()))
                ok = true;
            fe->Release();
        }
    }
    if (encoder) encoder->Release();
    conv->Release();
    if (ok && outStream) {
        STATSTG st{};
        if (SUCCEEDED(outStream->Stat(&st, STATFLAG_NONAME)) && st.cbSize.QuadPart > 0) {
            outJpeg.assign(static_cast<size_t>(st.cbSize.QuadPart), 0);
            LARGE_INTEGER zero{};
            outStream->Seek(zero, STREAM_SEEK_SET, nullptr);
            ULONG got = 0;
            ok = SUCCEEDED(outStream->Read(outJpeg.data(),
                                           static_cast<ULONG>(outJpeg.size()), &got)) &&
                 got == outJpeg.size();
        } else {
            ok = false;
        }
    }
    if (outStream) outStream->Release();
    if (!ok) return false;
    info.width = static_cast<int>(w);
    info.height = static_cast<int>(h);
    info.dpiX = dx;
    info.dpiY = dy;
    info.components = gray ? 1 : 3;
    info.isJpeg = true;
    return true;
}

// ---------- 工具：包体检与修复（第二块原样） ----------
HealthReport g_healthRep;
std::wstring g_healthPath;

void FillHealthList(HWND hwnd) {
    HWND list = GetDlgItem(hwnd, 1210);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    auto addLine = [&](const std::wstring& s) {
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s.c_str()));
    };
    wchar_t head[256];
    swprintf_s(head, L"来源：%s　页图 %d 页　问题 %d 项（可修复 %s）",
               g_healthRep.isZip ? L"UVZ/ZIP 包" : L"PDG 文件夹", g_healthRep.pageCount,
               g_healthRep.SeriousCount(), g_healthRep.HasFixable() ? L"有" : L"无");
    addLine(head);
    for (const auto& issue : g_healthRep.issues) {
        std::wstring prefix = issue.informational ? L"［信息］"
                              : issue.fixable     ? L"［可修复］"
                                                  : L"［仅报告］";
        addLine(prefix + issue.detail);
    }
    for (const auto& rp : g_healthRep.renames) {
        addLine(L"［重命名预览］" + rp.from + L" → " + rp.to +
                (rp.conflict ? L"（冲突，修复时跳过）" : L""));
    }
    if (g_healthRep.issues.empty() && g_healthRep.renames.empty())
        addLine(L"未发现问题。");
    EnableWindow(GetDlgItem(hwnd, 1212), g_healthRep.HasFixable());
}

INT_PTR CALLBACK HealthDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd);
            FillHealthList(hwnd);
            return TRUE;
        case WM_COMMAND:
            if (LOWORD(wp) == 1212) {
                RepairOptions opt;
                std::wstring outPath, err;
                if (!RepairSource(g_healthPath, g_healthRep, opt, outPath, err,
                                  g_bookPassword)) {
                    MsgBox(hwnd, (L"修复失败：" + err).c_str(), kAppTitle, MB_ICONERROR);
                    return TRUE;
                }
                bool wasOpenBook = g_book && g_bookPath == g_healthPath;
                if (g_healthRep.isZip) {
                    MsgBox(hwnd,
                                (L"修复完成：新包已生成，原包已备份为 " + g_healthPath + L".bak").c_str(),
                                kAppTitle, MB_ICONINFORMATION);
                } else {
                    MsgBox(hwnd, (L"修复完成：已生成新包 " + outPath + L"（原文件夹未改动）").c_str(),
                                kAppTitle, MB_ICONINFORMATION);
                    g_healthPath = outPath;
                }
                g_healthRep = RunHealthCheck(g_healthPath, g_bookPassword);
                FillHealthList(hwnd);
                if (wasOpenBook && g_healthRep.isZip) OpenBookFromPath(g_healthPath, -1, false, true); // 修复后文件已变：强制重载
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) {
                EndDialog(hwnd, 0);
                return TRUE;
            }
            break;
    }
    return FALSE;
}

void DoHealth() {
    if (!g_book) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    g_healthPath = g_bookPath;
    g_healthRep = RunHealthCheck(g_healthPath, g_bookPassword);
    TemplateBuilder t;
    BeginDlgTemplate(t, L"包体检报告", 460, 260, 4);
    t.Item(WS_CHILD | WS_VISIBLE, 8, 6, 444, 10, 1211, 0x0082, L"体检结果（逐项判定与证据）：");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | WS_VSCROLL,
           8, 20, 444, 205, 1210, 0x0083, L"");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 262, 234, 90, 16, 1212, 0x0080, L"一键修复");
    t.Item(WS_CHILD | WS_VISIBLE, 362, 234, 90, 16, IDCANCEL, 0x0080, L"关闭");
    DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()), g_main,
                            HealthDlgProc, 0);
}

// ---------- 工具：编辑 BookInfo.dat（表单 + 原始文本双模式） ----------
// 表单模式：16 个已知键逐项填写；原始文本模式：整段 GBK 文本编辑。
// 两种模式共用同一份 BookInfoData（ParseBookInfo 全量解析，未知键与
// 注释行原样保留），切换时互相转换，不丢既有「书名为空」校验。
BookInfoData g_infoData;
bool g_infoFormMode = true;

void HarvestInfoForm(HWND hwnd) {
    auto keys = KnownInfoKeys();
    for (size_t i = 0; i < keys.size(); ++i) {
        std::wstring v = GetDlgEditText(hwnd, static_cast<int>(2330 + i));
        // v3.1.6：内容提要是多行框；BookInfo.dat 每行 `键=值\r\n` 且值内不得含
        // CR/LF，写回前把换行折成空格，其他单行框不受影响。
        if (i == 10) v = FlattenBookInfoValue(v);
        bool present = g_infoData.Has(keys[i]);
        if (!present && TrimW(v).empty()) continue; // 原本没有且留空 → 不凭空加键
        InfoSetKey(g_infoData, keys[i], v);
    }
}

void FillInfoForm(HWND hwnd) {
    auto keys = KnownInfoKeys();
    for (size_t i = 0; i < keys.size(); ++i)
        SetDlgItemTextW(hwnd, static_cast<int>(2330 + i), g_infoData.Get(keys[i]).c_str());
}

void SetInfoMode(HWND hwnd, bool form) {
    g_infoFormMode = form;
    int formShow = form ? SW_SHOW : SW_HIDE;
    for (size_t i = 0; i < KnownInfoKeys().size(); ++i) {
        ShowWindow(GetDlgItem(hwnd, static_cast<int>(2310 + i)), formShow);
        ShowWindow(GetDlgItem(hwnd, static_cast<int>(2330 + i)), formShow);
    }
    ShowWindow(GetDlgItem(hwnd, 1310), form ? SW_HIDE : SW_SHOW);
    SetDlgItemTextW(hwnd, 2300, form ? L"切换到原始文本" : L"切换到表单");
}

void ParseInfoRawText(HWND hwnd) {
    std::wstring text = GetDlgEditText(hwnd, 1310);
    std::string gbk = EncodeGbk(text);
    g_infoData = ParseBookInfo(reinterpret_cast<const uint8_t*>(gbk.data()), gbk.size());
}

INT_PTR CALLBACK InfoEditDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd);
            FillInfoForm(hwnd);
            SetDlgItemTextW(hwnd, 1310, DecodeText(WriteBookInfo(g_infoData)).c_str());
            SetInfoMode(hwnd, true);
            return TRUE;
        case WM_COMMAND:
            if (LOWORD(wp) == 2300) { // 模式切换：先把当前模式内容收回再切换
                if (g_infoFormMode) {
                    HarvestInfoForm(hwnd);
                    SetDlgItemTextW(hwnd, 1310, DecodeText(WriteBookInfo(g_infoData)).c_str());
                    SetInfoMode(hwnd, false);
                } else {
                    ParseInfoRawText(hwnd);
                    FillInfoForm(hwnd);
                    SetInfoMode(hwnd, true);
                }
                return TRUE;
            }
            if (LOWORD(wp) == 2301) { // 从剪贴板导入（v3.1.6）：显SS v6.0.3 完整信息格式
                std::wstring clip;
                if (OpenClipboard(hwnd)) {
                    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
                    if (hData) {
                        const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(hData));
                        if (p) {
                            clip = p; // 剪贴板块以 NUL 结尾
                            GlobalUnlock(hData);
                        }
                    }
                    CloseClipboard();
                }
                if (clip.empty()) {
                    MsgBox(hwnd, L"剪贴板为空或无法读取", kAppTitle, MB_ICONWARNING);
                    return TRUE;
                }
                if (g_infoFormMode) HarvestInfoForm(hwnd); // 先收回表单上未保存的编辑
                else { // 原始文本模式：先收回文本，再切回表单填
                    ParseInfoRawText(hwnd);
                    FillInfoForm(hwnd);
                    SetInfoMode(hwnd, true);
                }
                auto imported = ParseClipboardBookInfo(clip, g_infoData);
                FillInfoForm(hwnd);
                SetDlgItemTextW(hwnd, 1310, DecodeText(WriteBookInfo(g_infoData)).c_str());
                if (imported.empty()) {
                    MsgBox(hwnd, L"剪贴板里没有识别到字段", kAppTitle, MB_ICONWARNING);
                } else {
                    std::wstring msg = L"已导入 ";
                    msg += std::to_wstring(imported.size());
                    msg += L" 个字段：";
                    for (size_t i = 0; i < imported.size(); ++i) {
                        if (i) msg += L"、";
                        msg += imported[i];
                    }
                    MsgBox(hwnd, msg.c_str(), kAppTitle, MB_ICONINFORMATION);
                }
                return TRUE;
            }
            if (LOWORD(wp) == IDOK) {
                if (g_infoFormMode) HarvestInfoForm(hwnd);
                else ParseInfoRawText(hwnd);
                if (TrimW(g_infoData.Get(L"书名")).empty() &&
                    MsgBox(hwnd, L"BookInfo 里「书名」为空，仍要保存吗？", kAppTitle,
                                MB_YESNO | MB_ICONWARNING) != IDYES)
                    return TRUE;
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) {
                EndDialog(hwnd, 0);
                return TRUE;
            }
            break;
    }
    return FALSE;
}

// 带 .bak 的整文件写（文件夹源的 dat 编辑保存统一走这里）。
// 备份失败即中止保存并返回 false（v1.6.4 B2，与 ZIP 路径 RotateIntoPlace
// 口径一致）：绝不出现「没备份成却报已备份」。
bool WriteFileWithBak(const std::wstring& path, const std::vector<uint8_t>& bytes) {
    return WriteFileWithOptionalBak(path, bytes, true);
}

void DoEditInfo() {
    if (!g_book) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    bool isZip = false;
    std::wstring err;
    auto src = OpenMemberSourceEx(g_bookPath, isZip, err, g_bookPassword);
    if (!src) {
        MsgBox(g_main, err.c_str(), kAppTitle, MB_ICONERROR);
        return;
    }
    bool found = false;
    MemberItem item;
    while (src->Next(item)) {
        if (ClassifyDatName(MemberBaseName(item.name)) == DatNameKind::Info) {
            g_infoData = ParseBookInfo(item.bytes.data(), item.bytes.size());
            found = true;
            break;
        }
    }
    if (!found) {
        g_infoData = BookInfoData{};
        InfoSetKey(g_infoData, L"书名", FallbackTitle(g_bookPath));
    }
    auto keys = KnownInfoKeys();
    TemplateBuilder t;
    BeginDlgTemplate(t, L"编辑 BookInfo.dat", 460, 316, 38);
    t.Item(WS_CHILD | WS_VISIBLE, 8, 6, 320, 10, 1311, 0x0082,
           L"16 个已知键用表单填写；未知键与注释行自动保留。");
    t.Item(WS_CHILD | WS_VISIBLE, 340, 4, 112, 14, 2300, 0x0080, L"切换到原始文本");
    // v3.1.6：内容提要单独放大到底部通栏多行框；其余 15 个短字段按去掉内容提要
    // 后的顺序排两列×8 行（左 8 右 7）。控件 ID 仍按 KnownInfoKeys 原下标，
    // Fill/Harvest/SetInfoMode 按 ID 工作，不用动。
    const size_t kSummaryIdx = 10; // 内容提要 in KnownInfoKeys
    size_t pos = 0;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (i == kSummaryIdx) continue;
        short x = pos < 8 ? static_cast<short>(8) : static_cast<short>(236);
        short y = static_cast<short>(22 + (pos % 8) * 15);
        t.Item(WS_CHILD | WS_VISIBLE, x, static_cast<short>(y + 2), 54, 10,
               static_cast<WORD>(2310 + i), 0x0082, keys[i].c_str());
        t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL,
               static_cast<short>(x + 56), y, 168, 12, static_cast<WORD>(2330 + i), 0x0081, L"");
        ++pos;
    }
    // 内容提要：标签 + 通栏多行框（自动换行、纵向滚动；底边 274，按钮 y=290 不重叠）
    t.Item(WS_CHILD | WS_VISIBLE, 8, 148, 100, 10, static_cast<WORD>(2310 + kSummaryIdx), 0x0082,
           keys[kSummaryIdx].c_str());
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_MULTILINE | ES_WANTRETURN | WS_VSCROLL | ES_AUTOVSCROLL,
           8, 162, 444, 112, static_cast<WORD>(2330 + kSummaryIdx), 0x0081, L"");
    t.Item(WS_CHILD | WS_BORDER | ES_MULTILINE | ES_WANTRETURN | ES_AUTOHSCROLL | WS_VSCROLL,
           8, 20, 444, 262, 1310, 0x0081, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 8, 290, 110, 16, 2301, 0x0080, L"从剪贴板导入"); // v3.1.6
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 262, 290, 90, 16, IDOK, 0x0080, L"保存");
    t.Item(WS_CHILD | WS_VISIBLE, 362, 290, 90, 16, IDCANCEL, 0x0080, L"取消");
    if (DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()), g_main,
                                InfoEditDlgProc, 0) != IDOK)
        return;
    std::vector<uint8_t> bytes = WriteBookInfo(g_infoData); // 已是 GBK 字节
    bool ok = false;
    if (isZip) {
        ok = ReplaceMemberInPackageEx(g_bookPath, L"BookInfo.dat", bytes, err, g_bookPassword);
    } else {
        std::wstring dir = g_bookPath;
        while (dir.size() > 1 && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
        ok = WriteFileWithBak(dir + L"\\BookInfo.dat", bytes);
        if (!ok) err = L"无法写入 BookInfo.dat（写入失败或 .bak 备份失败）";
    }
    if (!ok) {
        MsgBox(g_main, (L"保存失败：" + err).c_str(), kAppTitle, MB_ICONERROR);
        return;
    }
    MsgBox(g_main,
                isZip ? (g_bookPassword.empty()
                             ? L"已保存（原包已备份为 .bak）"
                             : L"已保存（原包已备份为 .bak；注意：新包未加密）")
                      : L"已保存 BookInfo.dat（原文件已备份为 .bak）",
                kAppTitle, MB_ICONINFORMATION);
    OpenBookFromPath(g_bookPath, g_cur, false, true); // 编辑已写回磁盘：强制重载
}

// ---------- 工具：目录编辑器（编辑 BookContents.dat） ----------
// 模型 = toc 的扁平副本（depth 序列），结构操作走 datcodec 的 Toc* 函数；
// 树只是模型的投影，每次结构变更后整树重建、按扁平下标恢复选中。
std::vector<TocEntry> g_tocEdit;
HWND g_tocTree = nullptr;
bool g_tocIsZip = false;

HTREEITEM TocEditFindItem(HTREEITEM item, LPARAM want) {
    while (item) {
        TVITEMW it{};
        it.mask = TVIF_PARAM;
        it.hItem = item;
        if (TreeView_GetItem(g_tocTree, &it) && it.lParam == want) return item;
        HTREEITEM child = TreeView_GetChild(g_tocTree, item);
        if (child) {
            HTREEITEM hit = TocEditFindItem(child, want);
            if (hit) return hit;
        }
        item = TreeView_GetNextSibling(g_tocTree, item);
    }
    return nullptr;
}

void RebuildTocEditTree(int selIdx) {
    TreeView_DeleteAllItems(g_tocTree);
    std::vector<HTREEITEM> stack;
    int prevDepth = 0;
    for (size_t i = 0; i < g_tocEdit.size(); ++i) {
        const TocEntry& e = g_tocEdit[i];
        int d = e.depth < 1 ? 1 : e.depth;
        if (d > prevDepth + 1) d = prevDepth + 1;
        HTREEITEM parent = d == 1 ? TVI_ROOT : stack[static_cast<size_t>(d) - 2];
        TVINSERTSTRUCTW ins{};
        ins.hParent = parent;
        ins.hInsertAfter = TVI_LAST;
        ins.item.mask = TVIF_TEXT | TVIF_PARAM;
        ins.item.pszText = const_cast<LPWSTR>(e.title.c_str());
        ins.item.lParam = static_cast<LPARAM>(i);
        HTREEITEM item = TreeView_InsertItem(g_tocTree, &ins);
        if (static_cast<int>(stack.size()) < d) stack.resize(static_cast<size_t>(d));
        stack[static_cast<size_t>(d) - 1] = item;
        stack.resize(static_cast<size_t>(d));
        prevDepth = d;
    }
    HTREEITEM root = TreeView_GetRoot(g_tocTree);
    if (root) ExpandTreeH(g_tocTree, root, true);
    if (selIdx >= 0 && !g_tocEdit.empty()) {
        HTREEITEM hit = TocEditFindItem(TreeView_GetRoot(g_tocTree), selIdx);
        if (hit) TreeView_SelectItem(g_tocTree, hit);
    }
}

int TocEditSelIdx(HWND hwnd) {
    HTREEITEM sel = TreeView_GetSelection(g_tocTree);
    if (!sel) return -1;
    TVITEMW it{};
    it.mask = TVIF_PARAM;
    it.hItem = sel;
    if (!TreeView_GetItem(g_tocTree, &it)) return -1;
    int idx = static_cast<int>(it.lParam);
    (void)hwnd;
    return idx >= 0 && idx < static_cast<int>(g_tocEdit.size()) ? idx : -1;
}

void TocEditSyncPageBox(HWND hwnd) {
    int idx = TocEditSelIdx(hwnd);
    if (idx >= 0) SetDlgItemInt(hwnd, 2201, static_cast<UINT>(g_tocEdit[idx].page), FALSE);
}

INT_PTR CALLBACK TocEditDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd); {
            RECT rc{8, 20, 304, 262};
            MapDialogRect(hwnd, &rc);
            g_tocTree = CreateWindowExW(
                WS_EX_CLIENTEDGE, WC_TREEVIEWW, nullptr,
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | TVS_HASLINES | TVS_LINESATROOT |
                    TVS_SHOWSELALWAYS | TVS_EDITLABELS,
                rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, hwnd,
                reinterpret_cast<HMENU>(2200), g_inst, nullptr);
            SendMessageW(g_tocTree, WM_SETFONT,
                         reinterpret_cast<WPARAM>(g_uiFont ? g_uiFont
                             : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT))),
                         TRUE);
            RebuildTocEditTree(g_tocEdit.empty() ? -1 : 0);
            TocEditSyncPageBox(hwnd);
            return TRUE;
        }
        case WM_NOTIFY: {
            auto* nm = reinterpret_cast<NMHDR*>(lp);
            if (nm->hwndFrom == g_tocTree && nm->code == TVN_SELCHANGEDW) {
                TocEditSyncPageBox(hwnd);
                return TRUE;
            }
            if (nm->hwndFrom == g_tocTree && nm->code == TVN_ENDLABELEDITW) {
                auto* di = reinterpret_cast<NMTVDISPINFOW*>(lp);
                int idx = static_cast<int>(di->item.lParam);
                if (di->item.pszText && di->item.pszText[0] &&
                    idx >= 0 && idx < static_cast<int>(g_tocEdit.size())) {
                    g_tocEdit[idx].title = di->item.pszText;
                    return TRUE; // 接受新标签
                }
                return FALSE;
            }
            break;
        }
        case WM_COMMAND: {
            int idx = TocEditSelIdx(hwnd);
            auto needSel = [&]() {
                if (idx < 0) MsgBox(hwnd, L"请先在目录树里选中一个条目", kAppTitle,
                                         MB_ICONINFORMATION);
                return idx >= 0;
            };
            switch (LOWORD(wp)) {
                case 2210: { // 应用页码
                    if (!needSel()) return TRUE;
                    BOOL ok = FALSE;
                    UINT v = GetDlgItemInt(hwnd, 2201, &ok, FALSE);
                    if (!ok) {
                        MsgBox(hwnd, L"页码必须是 0 或正整数", kAppTitle, MB_ICONWARNING);
                        return TRUE;
                    }
                    g_tocEdit[idx].page = static_cast<int>(v);
                    return TRUE;
                }
                case 2211: // 改名（行内编辑）
                    if (needSel()) TreeView_EditLabel(g_tocTree, TreeView_GetSelection(g_tocTree));
                    return TRUE;
                case 2212: { // 新增同级
                    TocEntry e;
                    e.title = L"新条目";
                    e.field5 = 5;
                    int pos;
                    if (idx >= 0) {
                        e.depth = g_tocEdit[idx].depth;
                        e.page = g_tocEdit[idx].page;
                        pos = static_cast<int>(TocSubtreeEnd(g_tocEdit, static_cast<size_t>(idx)));
                    } else {
                        e.depth = 1;
                        e.page = 0;
                        pos = static_cast<int>(g_tocEdit.size());
                    }
                    g_tocEdit.insert(g_tocEdit.begin() + pos, e);
                    RebuildTocEditTree(pos);
                    TreeView_EditLabel(g_tocTree, TreeView_GetSelection(g_tocTree));
                    return TRUE;
                }
                case 2213: { // 新增子项
                    if (!needSel()) return TRUE;
                    TocEntry e;
                    e.title = L"新条目";
                    e.field5 = 5;
                    e.depth = g_tocEdit[idx].depth + 1;
                    e.page = g_tocEdit[idx].page;
                    int pos = idx + 1;
                    g_tocEdit.insert(g_tocEdit.begin() + pos, e);
                    RebuildTocEditTree(pos);
                    TreeView_EditLabel(g_tocTree, TreeView_GetSelection(g_tocTree));
                    return TRUE;
                }
                case 2214: // 删除（连同子树）
                    if (!needSel()) return TRUE;
                    if (MsgBox(hwnd, L"删除该条目及其全部子条目？", kAppTitle,
                                    MB_YESNO | MB_ICONWARNING) == IDYES) {
                        TocDeleteSubtree(g_tocEdit, static_cast<size_t>(idx));
                        RebuildTocEditTree(std::min(idx, static_cast<int>(g_tocEdit.size()) - 1));
                        TocEditSyncPageBox(hwnd);
                    }
                    return TRUE;
                case 2215:
                    if (needSel() && TocMoveUp(g_tocEdit, static_cast<size_t>(idx)))
                        RebuildTocEditTree(idx - 1);
                    return TRUE;
                case 2216:
                    if (needSel() && TocMoveDown(g_tocEdit, static_cast<size_t>(idx)))
                        RebuildTocEditTree(idx + 1);
                    return TRUE;
                case 2217:
                    if (needSel() && TocPromote(g_tocEdit, static_cast<size_t>(idx)))
                        RebuildTocEditTree(idx);
                    return TRUE;
                case 2218:
                    if (needSel() && TocDemote(g_tocEdit, static_cast<size_t>(idx)))
                        RebuildTocEditTree(idx);
                    return TRUE;
                case IDOK: { // 保存写回
                    std::vector<uint8_t> bytes = WriteBookContents(g_tocEdit);
                    std::wstring err;
                    bool ok = false;
                    if (g_tocIsZip) {
                        ok = ReplaceMemberInPackageEx(g_bookPath, L"BookContents.dat", bytes,
                                                      err, g_bookPassword);
                    } else {
                        std::wstring dir = g_bookPath;
                        while (dir.size() > 1 && (dir.back() == L'\\' || dir.back() == L'/'))
                            dir.pop_back();
                        ok = WriteFileWithBak(dir + L"\\BookContents.dat", bytes);
                        if (!ok) err = L"无法写入 BookContents.dat（写入失败或 .bak 备份失败）";
                    }
                    if (!ok) {
                        MsgBox(hwnd, (L"保存失败：" + err).c_str(), kAppTitle, MB_ICONERROR);
                        return TRUE;
                    }
                    MsgBox(hwnd,
                                g_tocIsZip
                                    ? (g_bookPassword.empty()
                                           ? L"目录已保存（原包已备份为 .bak）"
                                           : L"目录已保存（原包已备份为 .bak；注意：新包未加密）")
                                    : L"目录已保存（原 BookContents.dat 已备份为 .bak）",
                                kAppTitle, MB_ICONINFORMATION);
                    EndDialog(hwnd, IDOK);
                    return TRUE;
                }
                case IDCANCEL:
                    EndDialog(hwnd, 0);
                    return TRUE;
            }
            break;
        }
    }
    return FALSE;
}

void DoEditToc() {
    if (!g_book) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    DWORD attr = GetFileAttributesW(g_bookPath.c_str());
    bool isDir = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
    if (!isDir) {
        std::wstring ext = g_bookPath.size() >= 4
                               ? g_bookPath.substr(g_bookPath.size() - 4)
                               : L"";
        for (auto& c : ext) c = towlower(c);
        if (ext == L".tif" || ext == L"iff" || ext == L".pdf" || ext == L"jvu") {
            MsgBox(g_main, L"TIFF/PDF/DjVu 单文件来源没有 BookContents.dat，不能编辑目录",
                        kAppTitle, MB_ICONINFORMATION);
            return;
        }
    }
    g_tocIsZip = !isDir;
    g_tocEdit = g_book->toc;
    TemplateBuilder t;
    BeginDlgTemplate(t, L"编辑目录（BookContents.dat）", 440, 300, 14);
    t.Item(WS_CHILD | WS_VISIBLE, 8, 6, 424, 10, 2205, 0x0082,
           L"页码 = 正文页码；改名可双击条目或点「改名」。保存后目录立即刷新。");
    t.Item(WS_CHILD | WS_VISIBLE, 312, 22, 120, 10, 2206, 0x0082, L"目标页码：");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER | ES_AUTOHSCROLL, 312, 34, 120, 13,
           2201, 0x0081, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 312, 52, 120, 15, 2210, 0x0080, L"应用页码");
    t.Item(WS_CHILD | WS_VISIBLE, 312, 76, 120, 15, 2211, 0x0080, L"改名");
    t.Item(WS_CHILD | WS_VISIBLE, 312, 96, 120, 15, 2212, 0x0080, L"新增同级");
    t.Item(WS_CHILD | WS_VISIBLE, 312, 116, 120, 15, 2213, 0x0080, L"新增子项");
    t.Item(WS_CHILD | WS_VISIBLE, 312, 136, 120, 15, 2214, 0x0080, L"删除（含子项）");
    t.Item(WS_CHILD | WS_VISIBLE, 312, 164, 120, 15, 2215, 0x0080, L"上移");
    t.Item(WS_CHILD | WS_VISIBLE, 312, 184, 120, 15, 2216, 0x0080, L"下移");
    t.Item(WS_CHILD | WS_VISIBLE, 312, 204, 120, 15, 2217, 0x0080, L"升级");
    t.Item(WS_CHILD | WS_VISIBLE, 312, 224, 120, 15, 2218, 0x0080, L"降级");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 240, 272, 90, 16, IDOK, 0x0080, L"保存");
    t.Item(WS_CHILD | WS_VISIBLE, 340, 272, 90, 16, IDCANCEL, 0x0080, L"取消");
    if (DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                g_main, TocEditDlgProc, 0) == IDOK) {
        OpenBookFromPath(g_bookPath, g_cur, false, true); // 重开以刷新目录树与页序（强制重载）
    }
}

// ---------- 文件：另存当前页（全分辨率，见下方 RenderPageFullRes） ----------
// ---------- 二期：全分辨率渲染与 PixImage 编码（导出/打印/另存共用） ----------
// 直线 alpha 按白底合成（JPEG 无 alpha 通道；转 PDF、存 JPG、打印的统一口径）。
void CompositeOnWhite(PixImage& img) {
    for (uint32_t& c : img.px) {
        int a = static_cast<int>(c >> 24);
        if (a == 255) continue;
        int r = (static_cast<int>((c >> 16) & 0xFF) * a + 255 * (255 - a) + 127) / 255;
        int g = (static_cast<int>((c >> 8) & 0xFF) * a + 255 * (255 - a) + 127) / 255;
        int b = (static_cast<int>(c & 0xFF) * a + 255 * (255 - a) + 127) / 255;
        c = MakeRGB(r, g, b, 255);
    }
}

// 全分辨率渲染一个显示页：解码 -> 旋转 -> [管线（usePipe 时）] -> 分割取半页。
// usePipe=false 时 disp 按源页下标解（调用方在源页口径下传源页号），不经管线。
// dpi 取源页内嵌值（ProbeImageInfo；取不到回落 300）。
// xformOut（OCR 用，可空）：与渲染同源记录「输出图坐标 -> 原始源页图
// 坐标」的换算（旋转角、旋转后尺寸、管线裁边偏移、分割偏移），口径见
// ocr.h 的 OcrCoordXform。纠斜/展平的亚度级重映射不进换算（近似说明
// 在 ocr.h 文件头）。
bool RenderPageFullRes(int disp, bool usePipe, PixImage& out, double& dpiX, double& dpiY,
                       OcrCoordXform* xformOut = nullptr) {
    dpiX = dpiY = 300.0;
    if (xformOut) *xformOut = OcrCoordXform();
    if (!g_book) return false;
    int src = usePipe ? DispSrc(disp) : disp;
    if (src < 0) src = disp;
    std::vector<uint8_t> bytes;
    if (!g_book->ReadPage(static_cast<size_t>(src), bytes) || bytes.empty()) return false;
    PdfImageInfo info;
    if (ProbeImageInfo(bytes, info)) {
        if (info.dpiX > 0) dpiX = info.dpiX;
        if (info.dpiY > 0) dpiY = info.dpiY;
    }
    HBITMAP bmp = nullptr;
    int w = 0, h = 0;
    if (!DecodePageImage(bytes, bmp, w, h) || !bmp) return false;
    const int srcW = w, srcH = h;
    if (g_rot != 0) {
        int rw = 0, rh = 0;
        HBITMAP rb = RotateBitmapPixels(bmp, w, h, g_rot, rw, rh);
        DeleteObject(bmp);
        if (!rb) return false;
        bmp = rb;
        w = rw;
        h = rh;
    }
    if (xformOut) {
        xformOut->srcW = srcW;
        xformOut->srcH = srcH;
        xformOut->rotDeg = g_rot * 90;
        xformOut->rotW = w;
        xformOut->rotH = h;
    }
    PixImage img = BitmapToPix(bmp, w, h);
    DeleteObject(bmp);
    if (img.Empty()) return false;
    if (usePipe && PipeOn()) {
        PageAnalysis ana;
        const PageAnalysis* pa = GetAnalysis(src, ana) ? &ana : nullptr;
        if (xformOut && pa) {
            // 裁边偏移与 ApplyPipe 共用 ComputePipeCropRect（单一出处）：
            // 须在 ApplyPipe 改图之前按同尺寸同分析取一次。
            int cx = 0, cy = 0, cw = 0, ch = 0;
            if (ComputePipeCropRect(img.w, img.h, g_pipe, pa, cx, cy, cw, ch)) {
                xformOut->offX = cx;
                xformOut->offY = cy;
            }
        }
        ApplyPipe(img, g_pipe, pa);
        int half = (disp >= 0 && disp < DispCount()) ? g_disp[static_cast<size_t>(disp)].half : 0;
        if (g_pipe.split && half != 0) {
            std::vector<uint8_t> gray;
            ToGray(img, gray);
            int sp = DetectSpineX(gray, img.w, img.h);
            if (sp < 0 && pa && pa->spineX >= 0 && pa->anaW > 0)
                sp = static_cast<int>(pa->spineX * (static_cast<double>(img.w) / pa->anaW) + 0.5);
            if (sp < 0) sp = img.w / 2;
            sp += g_pipe.splitOffset * img.w / 1000;
            sp = std::clamp(sp, 1, img.w - 1);
            if (xformOut && half == 2) xformOut->offX += sp; // 右半页原点 = 中缝
            img = SplitHalf(img, sp, half == 1);
        }
    }
    out = std::move(img);
    return !out.Empty();
}

// ---------- 三期：OCR 运行与结果窗 ----------
// 识别入口统一走活动引擎：Pack 走组件包实体引擎（按活动变体），
// 否则走 Windows 系统 OCR 适配；无可用引擎时把状态行原文示给用户。
bool g_ocrBusy = false;
OcrPageResult g_ocrResult;
std::wstring g_ocrResultTitle;

bool RunActiveOcrEngine(const PixImage& img, OcrPageResult& out, std::wstring& err) {
    if (!g_ocrStatusReady) RefreshOcrStatus();
    if (g_ocrStatus.active == OcrEngineKind::Pack) {
        PackOcrEngine* eng = GetPackEngine(g_ocrStatus.activeVariant);
        if (!eng) {
            err = L"组件包引擎创建失败";
            return false;
        }
        return eng->Recognize(img, out, err);
    }
    if (g_ocrStatus.active == OcrEngineKind::System) {
#ifndef UVZ_NO_PDFWINRT
        if (g_systemOcrEngine) return g_systemOcrEngine->Recognize(img, out, err);
#endif
        err = L"系统 OCR 服务未随本构建启用";
        return false;
    }
    err = g_ocrStatus.statusLine;
    return false;
}

// OCR 输入准备：alpha 合成白底（系统 OCR 以 Ignore 口径读 BGRA，透明
// 像素的 RGB 不可靠）+ 按引擎上限等比缩小。返回实际缩放比（输出边长 /
// 输入边长，未缩小时 1.0），调用方据此回填 xform.inScale。
double PrepareOcrInput(PixImage& img) {
    bool hasAlpha = false;
    for (uint32_t c : img.px)
        if ((c >> 24) != 0xFF) { hasAlpha = true; break; }
    if (hasAlpha) CompositeOnWhite(img);
    int cap = 4096;
#ifndef UVZ_NO_PDFWINRT
    if (!g_ocrStatusReady || g_ocrStatus.active == OcrEngineKind::System) {
        WinOcrProbe probe;
        if (ProbeWinOcr(probe) && probe.maxDim > 0)
            cap = std::min(cap, static_cast<int>(probe.maxDim));
    }
#endif
    const int beforeW = img.w, beforeH = img.h;
    int ow = 0, oh = 0;
    double scale = 1.0;
    CalcOcrDownscale(beforeW, beforeH, cap, ow, oh, scale);
    if (scale >= 1.0) return 1.0;
    img = DownscaleTo(img, cap);
    if (beforeW > 0 && img.w > 0) return static_cast<double>(img.w) / beforeW;
    return scale;
}

void ShowOcrResultDialog(); // 前置声明（定义在本节末尾）

// 一次识别的公共流程：忙碌守卫 -> 状态栏提示 -> 引擎识别 -> 忽略区域
// 过滤 -> 阅读序与段落合并（纯逻辑与批量/目录生成共用）-> 结果窗
// （showResult=false 时只把结果留在 g_ocrResult，供目录页生成目录等
// 后续流程消费）。img 必须是已准备好的 OCR 输入图；disp/src/xf 由
// 调用方按渲染同源数据提供。返回识别是否成功。
bool RunOcrOnImage(PixImage img, int disp, const OcrCoordXform& xf,
                   const std::wstring& title, bool showResult = true) {
    if (g_ocrBusy) return false;
    if (img.Empty()) {
        MsgBox(g_main, L"页面图像读取失败，无法识别", kAppTitle, MB_ICONERROR);
        return false;
    }
    RefreshOcrStatus();
    g_ocrBusy = true;
    if (g_status)
        SendMessageW(g_status, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(L"正在识别…"));
    OcrPageResult res;
    res.dispPage = disp;
    res.srcPage = DispSrc(disp);
    res.imgW = img.w;
    res.imgH = img.h;
    res.xform = xf;
    std::wstring err;
    bool ok = RunActiveOcrEngine(img, res, err);
    g_ocrBusy = false;
    UpdateStatus();
    if (!ok) {
        MsgBox(g_main, (L"识别失败：" + err).c_str(), kAppTitle, MB_ICONERROR);
        return false;
    }
    res.dispPage = disp;
    res.srcPage = DispSrc(disp);
    res.imgW = img.w;
    res.imgH = img.h;
    res.xform = xf;
    if (res.engineName.empty() && g_ocrStatusReady) res.engineName = g_ocrStatus.activeName;
    // 忽略区域过滤（按书持久化；结果与全部输出同一口径）。
    std::vector<IgnoreRect> regs = LoadCurrentIgnoreRects();
    if (!regs.empty()) FilterIgnoredLines(res, regs);
    SortReadingOrder(res.lines, res.vertical);
    MergeParagraphs(res);
    g_ocrResult = std::move(res);
    g_ocrResultTitle = title;
    if (showResult) ShowOcrResultDialog();
    return true;
}

// 本页 OCR：当前显示页全分辨率渲染（显示页口径，管线按当前开关套用）。
void DoOcrPage() {
    if (!g_book || g_cur < 0) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    PixImage img;
    double dpiX = 300.0, dpiY = 300.0;
    OcrCoordXform xf;
    if (!RenderPageFullRes(g_cur, true, img, dpiX, dpiY, &xf)) {
        MsgBox(g_main, L"当前页图像读取失败", kAppTitle, MB_ICONERROR);
        return;
    }
    xf.inScale = PrepareOcrInput(img);
    wchar_t title[96];
    swprintf_s(title, L"OCR 结果（第 %d 页）", g_cur + 1);
    RunOcrOnImage(std::move(img), g_cur, xf, title);
}

// 结果窗：按行列出识别文本（低置信行灰字，系统 OCR 无置信度时全黑），
// 顶部示引擎名，「复制全文」把段落合并后的纯文本送剪贴板。
const int kOcrListId = 2600;
const int kOcrCopyId = 2601;
const int kOcrEngineId = 2602;

INT_PTR CALLBACK OcrResultDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_INITDIALOG: {
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd);
            std::wstring eng = L"当前引擎：" +
                (g_ocrResult.engineName.empty() ? std::wstring(L"未知") : g_ocrResult.engineName);
            SetDlgItemTextW(hwnd, kOcrEngineId, eng.c_str());
            HWND list = GetDlgItem(hwnd, kOcrListId);
            for (const auto& line : g_ocrResult.lines) {
                LRESULT row = SendMessageW(list, LB_ADDSTRING, 0,
                                           reinterpret_cast<LPARAM>(line.text.c_str()));
                SendMessageW(list, LB_SETITEMDATA, row,
                             static_cast<LPARAM>(static_cast<intptr_t>(line.order)));
            }
            if (g_ocrResult.lines.empty())
                SendMessageW(list, LB_ADDSTRING, 0,
                             reinterpret_cast<LPARAM>(L"（本页未识别出文字）"));
            SetFocus(GetDlgItem(hwnd, IDOK));
            return FALSE;
        }
        case WM_MEASUREITEM: {
            auto* mi = reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
            if (mi->CtlID == kOcrListId) {
                mi->itemHeight = static_cast<UINT>(Scale(15));
                return TRUE;
            }
            break;
        }
        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lp);
            if (dis->CtlID != kOcrListId) break;
            HDC dc = dis->hDC;
            RECT rc = dis->rcItem;
            COLORREF bg = (dis->itemState & ODS_SELECTED) ? GetSysColor(COLOR_HIGHLIGHT)
                                                          : GetSysColor(COLOR_WINDOW);
            HBRUSH br = CreateSolidBrush(bg);
            FillRect(dc, &rc, br);
            DeleteObject(br);
            int idx = static_cast<int>(dis->itemData);
            std::wstring text;
            float conf = -1.0f;
            if (idx >= 0 && idx < static_cast<int>(g_ocrResult.lines.size())) {
                text = g_ocrResult.lines[static_cast<size_t>(idx)].text;
                conf = g_ocrResult.lines[static_cast<size_t>(idx)].conf;
            } else if (g_ocrResult.lines.empty()) {
                text = L"（本页未识别出文字）";
            }
            COLORREF fg;
            if (dis->itemState & ODS_SELECTED) fg = GetSysColor(COLOR_HIGHLIGHTTEXT);
            else if (conf >= 0.0f && conf < 0.6f) fg = RGB(0x90, 0x90, 0x90); // 低置信低亮
            else fg = GetSysColor(COLOR_WINDOWTEXT);
            SetTextColor(dc, fg);
            SetBkMode(dc, TRANSPARENT);
            HFONT old = nullptr;
            if (g_uiFont) old = static_cast<HFONT>(SelectObject(dc, g_uiFont));
            rc.left += Scale(4);
            DrawTextW(dc, text.c_str(), -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            if (old) SelectObject(dc, old);
            if (dis->itemState & ODS_FOCUS) DrawFocusRect(dc, &dis->rcItem);
            return TRUE;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == kOcrCopyId) {
                std::wstring text = BuildPlainText(g_ocrResult);
                if (OpenClipboard(hwnd)) {
                    EmptyClipboard();
                    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE,
                                             (text.size() + 1) * sizeof(wchar_t));
                    if (hg) {
                        auto* dst = static_cast<wchar_t*>(GlobalLock(hg));
                        if (dst) {
                            std::memcpy(dst, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
                            GlobalUnlock(hg);
                            SetClipboardData(CF_UNICODETEXT, hg);
                        } else {
                            GlobalFree(hg);
                        }
                    }
                    CloseClipboard();
                }
                return TRUE;
            }
            if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) {
                EndDialog(hwnd, 0);
                return TRUE;
            }
            break;
    }
    return FALSE;
}

void ShowOcrResultDialog() {
    TemplateBuilder t;
    BeginDlgTemplate(t, g_ocrResultTitle.c_str(), 420, 300, 4);
    t.Item(WS_CHILD | WS_VISIBLE, 10, 8, 400, 12, kOcrEngineId, 0x0082, L"");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | LBS_NOTIFY | LBS_OWNERDRAWFIXED |
               LBS_NOINTEGRALHEIGHT | WS_VSCROLL,
           10, 24, 400, 240, kOcrListId, 0x0083, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 10, 272, 90, 16, kOcrCopyId, 0x0080, L"复制全文");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 340, 272, 70, 16, IDOK, 0x0080, L"关闭");
    DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                            g_main, OcrResultDlgProc, 0);
}

// 前置声明（定义在后文）：页图编码与忽略区域框选入口。
bool EncodePixToMemory(const PixImage& img, const GUID& format, float jpegQuality,
                       double dpiX, double dpiY, std::vector<uint8_t>& out);
void StartIgnoreRegionMode();

// ---------- 三期第二块：整本批量 OCR ----------
// 调度口径：对话框内同步推进 + 消息泵（与既有导出进度框同一形态），
// 暂停 = 泵内等待、取消 = 置旗后收尾。进度按书落盘到 ocrdata 缓存
// （见 ocrbatch.h），中断后重开同书同引擎变体即断点续跑，已识别页
// 直接读缓存不重跑。输出三件（可搜索 PDF / jsonl / txt / md）在识别
// 完成（或取消时已有完成页）后统一生成。
struct OcrBatchJob {
    bool running = false;
    bool paused = false;
    bool cancel = false;
    bool finished = false;
    int from = 1, to = 1; // 1 起显示页
    bool outPdf = true, outJsonl = true, outTxt = true, outMd = false;
    std::wstring outDir, baseName;
    std::wstring cacheDir;
    int variant = 0; // 0 = 系统 OCR，4/5 = 组件包变体
    std::wstring packVersion;
    bool cacheUsable = false;
    std::vector<OcrBatchPage> pages; // 已完成页（显示页升序）
    int total = 0, doneCount = 0, skipped = 0, fresh = 0, failedPages = 0;
    int cacheSaveFails = 0; // 断点落盘失败次数（v1.6.4 B4：汇总里如实提示）
    std::wstring cacheFingerprint; // 本次运行内容指纹（C3，开始时算定）
    std::wstring lastErr;
    std::wstring note;
};
OcrBatchJob g_batch;
HWND g_batchBar = nullptr;
const UINT WM_OCR_BATCH_RUN = WM_APP + 31;

INT_PTR CALLBACK OcrBatchDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_INITDIALOG: {
            CenterDialog(hwnd); // 弹窗居中通则
            ApplyUiFont(hwnd);
            SetDlgItemTextW(hwnd, 2900, g_ocrStatus.statusLine.c_str());
            SetDlgItemInt(hwnd, 2901, static_cast<UINT>(g_batch.from), FALSE);
            SetDlgItemInt(hwnd, 2902, static_cast<UINT>(g_batch.to), FALSE);
            SetDlgItemTextW(hwnd, 2903, g_batch.outDir.c_str());
            CheckDlgButton(hwnd, 2905, g_batch.outPdf ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 2906, g_batch.outJsonl ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 2907, g_batch.outTxt ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 2908, g_batch.outMd ? BST_CHECKED : BST_UNCHECKED);
            SetDlgItemTextW(hwnd, 2909, g_batch.note.c_str());
            SetDlgItemTextW(hwnd, 2913, L"就绪");
            EnableWindow(GetDlgItem(hwnd, 2911), FALSE);
            EnableWindow(GetDlgItem(hwnd, 2912), FALSE);
            // 进度条按进度标签的实际位置在其下方创建（避免对话框单位换算误差）。
            RECT lr{};
            GetWindowRect(GetDlgItem(hwnd, 2913), &lr);
            MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&lr), 2);
            g_batchBar = CreateWindowExW(0, PROGRESS_CLASSW, nullptr,
                                         WS_CHILD | WS_VISIBLE | PBS_SMOOTH, lr.left,
                                         lr.bottom + Scale(4), lr.right - lr.left, Scale(14),
                                         hwnd, nullptr, g_inst, nullptr);
            SendMessageW(g_batchBar, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
            return TRUE;
        }
        case WM_OCR_BATCH_RUN: {
            OcrBatchJob& job = g_batch;
            HWND bar = g_batchBar;
            auto pump = [&]() {
                MSG m;
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
            };
            auto setProgress = [&](const std::wstring& label) {
                if (bar && job.total > 0)
                    SendMessageW(bar, PBM_SETPOS,
                                 static_cast<WPARAM>(job.doneCount * 100 / job.total), 0);
                SetDlgItemTextW(hwnd, 2913, label.c_str());
            };
            auto waitIfPaused = [&]() {
                while (job.paused && !job.cancel) {
                    pump();
                    Sleep(30);
                }
            };
            std::vector<IgnoreRect> regs = LoadCurrentIgnoreRects();
            // 先落 meta：中途退出也留有断点口径（v2 带内容指纹，C3）。
            // 落盘失败计数，汇总里如实提示（v1.6.4 B4）。
            {
                OcrCacheMeta meta;
                meta.bookPath = g_bookPath;
                meta.variant = job.variant;
                meta.packVersion = job.packVersion;
                meta.pageCount = DispCount();
                meta.metaVersion = kOcrCacheMetaVersion;
                meta.fingerprint = job.cacheFingerprint;
                if (!SaveOcrCacheMeta(job.cacheDir, meta)) ++job.cacheSaveFails;
            }
            int from0 = job.from - 1, to0 = job.to - 1;
            job.total = to0 - from0 + 1;
            for (int disp = from0; disp <= to0 && !job.cancel; ++disp) {
                waitIfPaused();
                if (job.cancel) break;
                setProgress(L"正在识别：第 " + std::to_wstring(disp + 1) + L" 页（共 " +
                            std::to_wstring(DispCount()) + L" 页）");
                pump();
                OcrBatchPage bp;
                bool fromCache = false;
                if (job.cacheUsable && LoadOcrCachedPage(job.cacheDir, disp, bp) &&
                    bp.variant == job.variant)
                    fromCache = true;
                if (!fromCache) {
                    PixImage img;
                    double dx = 300.0, dy = 300.0;
                    OcrCoordXform xf;
                    if (!RenderPageFullRes(disp, true, img, dx, dy, &xf)) {
                        ++job.failedPages;
                        job.lastErr = L"第 " + std::to_wstring(disp + 1) + L" 页渲染失败";
                        continue;
                    }
                    int pageImgW = img.w, pageImgH = img.h;
                    xf.inScale = PrepareOcrInput(img);
                    OcrPageResult res;
                    res.dispPage = disp;
                    res.srcPage = DispSrc(disp);
                    res.imgW = img.w;
                    res.imgH = img.h;
                    res.xform = xf;
                    std::wstring err;
                    if (!RunActiveOcrEngine(img, res, err)) {
                        ++job.failedPages;
                        job.lastErr = err;
                        continue;
                    }
                    res.dispPage = disp;
                    res.srcPage = DispSrc(disp);
                    res.imgW = img.w;
                    res.imgH = img.h;
                    res.xform = xf;
                    if (res.engineName.empty()) res.engineName = g_ocrStatus.activeName;
                    if (!regs.empty()) FilterIgnoredLines(res, regs);
                    SortReadingOrder(res.lines, res.vertical);
                    MergeParagraphs(res);
                    bp.res = std::move(res);
                    bp.pageImgW = pageImgW;
                    bp.pageImgH = pageImgH;
                    bp.dpiX = dx;
                    bp.dpiY = dy;
                    bp.variant = job.variant;
                    if (!SaveOcrCachedPage(job.cacheDir, bp)) ++job.cacheSaveFails;
                    ++job.fresh;
                } else {
                    ++job.skipped;
                }
                job.pages.push_back(std::move(bp));
                ++job.doneCount;
                setProgress(L"已完成 " + std::to_wstring(job.doneCount) + L" / " +
                            std::to_wstring(job.total) + L" 页");
                pump();
            }
            // ---- 输出生成（v1.6.4 A2：每种输出的成败都进清单，汇总如实
            // 呈现；此前四路全灭仍报「完成」） ----
            std::vector<std::wstring> made, failedOutputs;
            if (!job.pages.empty() && (job.outPdf || job.outJsonl || job.outTxt || job.outMd)) {
                std::wstring base = job.outDir;
                if (!base.empty() && base.back() != L'\\' && base.back() != L'/') base += L'\\';
                base += job.baseName;
                if (job.outJsonl) {
                    std::string jsonl = BuildJsonl(job.pages);
                    std::vector<uint8_t> bytes(jsonl.begin(), jsonl.end());
                    if (WriteWholeFile(base + L".jsonl", bytes)) made.push_back(L"jsonl");
                    else failedOutputs.push_back(L"jsonl");
                }
                if (job.outTxt) {
                    std::string u8 = "\xEF\xBB\xBF" + EncodeUtf8(BuildTxtExport(job.pages));
                    std::vector<uint8_t> bytes(u8.begin(), u8.end());
                    if (WriteWholeFile(base + L".txt", bytes)) made.push_back(L"txt");
                    else failedOutputs.push_back(L"txt");
                }
                if (job.outMd) {
                    std::string u8 = "\xEF\xBB\xBF" + EncodeUtf8(BuildMdExport(job.pages));
                    std::vector<uint8_t> bytes(u8.begin(), u8.end());
                    if (WriteWholeFile(base + L".md", bytes)) made.push_back(L"md");
                    else failedOutputs.push_back(L"md");
                }
                if (job.outPdf) {
                    std::vector<SearchPdfPage> spages;
                    spages.reserve(job.pages.size());
                    bool pdfFail = false;
                    for (size_t i = 0; i < job.pages.size() && !job.cancel; ++i) {
                        waitIfPaused();
                        setProgress(L"正在生成可搜索 PDF：第 " + std::to_wstring(i + 1) +
                                    L" / " + std::to_wstring(job.pages.size()) + L" 页");
                        pump();
                        const OcrBatchPage& bp = job.pages[i];
                        PixImage img;
                        double dx = 300.0, dy = 300.0;
                        std::vector<uint8_t> jpg;
                        if (!RenderPageFullRes(bp.res.dispPage, true, img, dx, dy) ||
                            !EncodePixToMemory(img, GUID_ContainerFormatJpeg, 0.9f, dx, dy,
                                               jpg)) {
                            pdfFail = true;
                            break;
                        }
                        PdfImageInfo info;
                        if (!ProbeImageInfo(jpg, info) || !info.isJpeg) {
                            pdfFail = true;
                            break;
                        }
                        info.dpiX = dx;
                        info.dpiY = dy;
                        SearchPdfPage sp;
                        sp.jpeg = std::move(jpg);
                        sp.info = info;
                        sp.res = &bp.res;
                        spages.push_back(std::move(sp));
                    }
                    std::wstring perr;
                    bool pdfOk = false;
                    if (!pdfFail)
                        pdfOk = WriteSearchablePdf(base + L".pdf",
                                                   g_book ? g_book->title : std::wstring(),
                                                   g_book ? g_book->info.Get(L"作者") : std::wstring(),
                                                   spages, perr);
                    if (pdfOk) {
                        made.push_back(L"可搜索 PDF");
                    } else {
                        // 渲染/编码失败（pdfFail）与写文件失败（perr）都算
                        // PDF 未生成并给出原因——旧代码 pdfFail 时 perr 为
                        // 空、失败被汇总拼接条件整个吞掉（A2 主犯）。
                        failedOutputs.push_back(L"可搜索 PDF");
                        job.lastErr = !perr.empty()
                                          ? perr
                                          : L"可搜索 PDF 生成失败（页面渲染或 JPEG 编码失败）";
                    }
                }
            }
            job.running = false;
            job.finished = true;
            bool outputsAllFailed = (job.outPdf || job.outJsonl || job.outTxt || job.outMd) &&
                                    !job.pages.empty() && made.empty() &&
                                    !failedOutputs.empty();
            std::wstring summary = BuildOcrRunSummary(
                job.cancel, job.doneCount, job.fresh, job.skipped, job.failedPages,
                job.lastErr, made, failedOutputs, outputsAllFailed, job.baseName,
                job.cacheSaveFails);
            SetDlgItemTextW(hwnd, 2913, summary.c_str());
            if (bar) SendMessageW(bar, PBM_SETPOS, job.cancel ? (job.total > 0 ? job.doneCount * 100 / job.total : 0) : 100, 0);
            EnableWindow(GetDlgItem(hwnd, 2910), FALSE);
            EnableWindow(GetDlgItem(hwnd, 2911), FALSE);
            EnableWindow(GetDlgItem(hwnd, 2912), FALSE);
            EnableWindow(GetDlgItem(hwnd, IDCANCEL), TRUE);
            SetDlgItemTextW(hwnd, IDCANCEL, L"关闭");
            return TRUE;
        }
        case WM_COMMAND: {
            OcrBatchJob& job = g_batch;
            switch (LOWORD(wp)) {
                case 2904: { // 浏览输出目录
                    IFileOpenDialog* dlg = nullptr;
                    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr,
                                                   CLSCTX_INPROC_SERVER, IID_IFileOpenDialog,
                                                   reinterpret_cast<void**>(&dlg)))) {
                        FILEOPENDIALOGOPTIONS opts = 0;
                        dlg->GetOptions(&opts);
                        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
                        if (SUCCEEDED(dlg->Show(hwnd))) {
                            IShellItem* item = nullptr;
                            if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                                PWSTR path = nullptr;
                                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) &&
                                    path) {
                                    SetDlgItemTextW(hwnd, 2903, path);
                                    CoTaskMemFree(path);
                                }
                                item->Release();
                            }
                        }
                        dlg->Release();
                    }
                    return TRUE;
                }
                case 2910: { // 开始
                    BOOL okF = FALSE, okT = FALSE;
                    UINT f = GetDlgItemInt(hwnd, 2901, &okF, FALSE);
                    UINT t = GetDlgItemInt(hwnd, 2902, &okT, FALSE);
                    int total = DispCount();
                    if (!okF || !okT || f < 1 || t < f || static_cast<int>(t) > total) {
                        MsgBox(hwnd, L"页码范围无效", kAppTitle, MB_ICONWARNING);
                        return TRUE;
                    }
                    job.from = static_cast<int>(f);
                    job.to = static_cast<int>(t);
                    job.outPdf = IsDlgButtonChecked(hwnd, 2905) == BST_CHECKED;
                    job.outJsonl = IsDlgButtonChecked(hwnd, 2906) == BST_CHECKED;
                    job.outTxt = IsDlgButtonChecked(hwnd, 2907) == BST_CHECKED;
                    job.outMd = IsDlgButtonChecked(hwnd, 2908) == BST_CHECKED;
                    if (!job.outPdf && !job.outJsonl && !job.outTxt && !job.outMd) {
                        MsgBox(hwnd, L"请至少选择一种输出", kAppTitle, MB_ICONWARNING);
                        return TRUE;
                    }
                    wchar_t dirBuf[1024] = L"";
                    GetDlgItemTextW(hwnd, 2903, dirBuf, static_cast<int>(std::size(dirBuf)));
                    job.outDir = dirBuf;
                    if (job.outDir.empty()) {
                        MsgBox(hwnd, L"输出目录不能为空", kAppTitle, MB_ICONWARNING);
                        return TRUE;
                    }
                    // 输出目录先落实并验可写（v1.6.4 A2）：建不出/不可写
                    // 就地中止，不再等整轮跑完才在汇总里发现全灭。
                    {
                        EnsureDir(job.outDir);
                        DWORD oa = GetFileAttributesW(job.outDir.c_str());
                        bool dirOk = oa != INVALID_FILE_ATTRIBUTES &&
                                     (oa & FILE_ATTRIBUTE_DIRECTORY) != 0;
                        if (dirOk) {
                            std::wstring probe = job.outDir;
                            if (!probe.empty() && probe.back() != L'\\' && probe.back() != L'/')
                                probe += L'\\';
                            probe += L".folioz_write_test";
                            HANDLE ph = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr,
                                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                                    nullptr);
                            if (ph == INVALID_HANDLE_VALUE) dirOk = false;
                            else {
                                CloseHandle(ph);
                                DeleteFileW(probe.c_str());
                            }
                        }
                        if (!dirOk) {
                            MsgBox(hwnd,
                                   (L"输出目录不可写，无法开始：" + job.outDir).c_str(),
                                   kAppTitle, MB_ICONWARNING);
                            return TRUE;
                        }
                    }
                    // 本次运行的内容指纹在开始时算定（C3）：meta 落盘与
                    // 断点认账同一口径（书本体 + 当前管线签名 + 旋转 + 忽略区）。
                    job.cacheFingerprint = ComputeOcrFingerprint(
                        g_bookPath, g_pipe.Signature(), g_rot,
                        FormatIgnoreRects(LoadCurrentIgnoreRects()));
                    job.running = true;
                    job.paused = false;
                    job.cancel = false;
                    job.finished = false;
                    job.pages.clear();
                    job.doneCount = job.skipped = job.fresh = job.failedPages = 0;
                    job.cacheSaveFails = 0;
                    job.lastErr.clear();
                    for (int id : {2901, 2902, 2903, 2904, 2905, 2906, 2907, 2908, 2910})
                        EnableWindow(GetDlgItem(hwnd, id), FALSE);
                    EnableWindow(GetDlgItem(hwnd, 2911), TRUE);
                    EnableWindow(GetDlgItem(hwnd, 2912), TRUE);
                    EnableWindow(GetDlgItem(hwnd, IDCANCEL), FALSE);
                    PostMessageW(hwnd, WM_OCR_BATCH_RUN, 0, 0);
                    return TRUE;
                }
                case 2911: // 暂停 / 继续
                    job.paused = !job.paused;
                    SetDlgItemTextW(hwnd, 2911, job.paused ? L"继续" : L"暂停");
                    if (job.paused)
                        SetDlgItemTextW(hwnd, 2913, L"已暂停（进度已存，可随时继续或取消）");
                    return TRUE;
                case 2912: // 取消任务
                    job.cancel = true;
                    job.paused = false;
                    return TRUE;
                case IDCANCEL:
                    if (job.running && !job.finished) {
                        job.cancel = true;
                        job.paused = false;
                        return TRUE;
                    }
                    EndDialog(hwnd, 0);
                    return TRUE;
            }
            break;
        }
        case WM_CLOSE:
            if (g_batch.running && !g_batch.finished) {
                g_batch.cancel = true;
                g_batch.paused = false;
                return TRUE;
            }
            EndDialog(hwnd, 0);
            return TRUE;
    }
    return FALSE;
}

void DoOcrBatch() {
    if (!g_book || DispCount() <= 0) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    RefreshOcrStatus();
    if (g_ocrStatus.active == OcrEngineKind::None) {
        MsgBox(g_main, (g_ocrStatus.statusLine + L"\n整本 OCR 需要可用引擎：请把 PP-OCR 组件包解压到程序目录，或在装有系统 OCR 的 Windows 上运行。").c_str(),
               kAppTitle, MB_ICONINFORMATION);
        return;
    }
    g_batch = OcrBatchJob{};
    g_batch.from = 1;
    g_batch.to = DispCount();
    g_batch.variant = g_ocrStatus.active == OcrEngineKind::Pack ? g_ocrStatus.activeVariant : 0;
    g_batch.packVersion = g_ocrStatus.pack.version;
    g_batch.cacheDir = OcrCacheDir(GetExeDir(), g_bookPath);
    // 输出目录与基名：文件夹书 -> 书目录内；包文件 -> 所在目录。
    DWORD attr = GetFileAttributesW(g_bookPath.c_str());
    bool isDir = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
    std::wstring stem;
    if (isDir) {
        g_batch.outDir = g_bookPath;
        std::wstring p = g_bookPath;
        while (p.size() > 1 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
        size_t slash = p.find_last_of(L"\\/");
        stem = slash == std::wstring::npos ? p : p.substr(slash + 1);
    } else {
        size_t slash = g_bookPath.find_last_of(L"\\/");
        g_batch.outDir = slash == std::wstring::npos ? GetExeDir() : g_bookPath.substr(0, slash);
        std::wstring file = slash == std::wstring::npos ? g_bookPath : g_bookPath.substr(slash + 1);
        size_t dot = file.find_last_of(L'.');
        stem = dot == std::wstring::npos ? file : file.substr(0, dot);
    }
    g_batch.baseName = stem + L"_OCR";
    // 断点探测（v1.6.4 C3）：meta 须为 v2 且内容指纹一致才认缓存——
    // 同路径换书、改图像处理参数/旋转/忽略区都会使指纹不合、旧断点
    // 作废（明确写进 note，不静默续用、不混用）。指纹输入与「开始」
    // 时算定的 job.cacheFingerprint 同一口径。
    g_batch.cacheFingerprint = ComputeOcrFingerprint(
        g_bookPath, g_pipe.Signature(), g_rot, FormatIgnoreRects(LoadCurrentIgnoreRects()));
    OcrCacheMeta meta;
    bool metaLoaded = LoadOcrCacheMeta(g_batch.cacheDir, meta);
    OcrCacheMeta want;
    want.variant = g_batch.variant;
    want.packVersion = g_batch.packVersion;
    want.pageCount = DispCount();
    want.fingerprint = g_batch.cacheFingerprint;
    if (metaLoaded && OcrCacheMetaMatches(meta, want)) {
        int cached = 0;
        for (int d = 0; d < DispCount(); ++d) {
            OcrBatchPage probe;
            if (LoadOcrCachedPage(g_batch.cacheDir, d, probe) && probe.variant == g_batch.variant)
                ++cached;
        }
        if (cached > 0) {
            g_batch.cacheUsable = true;
            g_batch.note = L"检测到断点进度：已识别 " + std::to_wstring(cached) + L" / " +
                           std::to_wstring(DispCount()) + L" 页，本次将自动跳过已完成页。";
        }
    } else if (metaLoaded && meta.variant == g_batch.variant &&
               meta.packVersion == g_batch.packVersion && meta.pageCount == DispCount()) {
        // 旧口径（变体/版本/页数）相符但指纹不合：断点作废，给明确原因。
        g_batch.note = meta.metaVersion < kOcrCacheMetaVersion
                           ? L"检测到旧版断点（无内容指纹），为防认错书已作废，本次将重新识别。"
                           : L"检测到断点，但书内容或识别参数（图像处理/旋转/忽略区）已变化，"
                             L"旧进度已作废，本次将重新识别。";
    }
    if (g_batch.note.empty())
        g_batch.note = L"识别进度按页存入程序目录 ocrdata，中断后重开本书可续跑。";
    TemplateBuilder t;
    BeginDlgTemplate(t, L"整本 OCR", 340, 168, 18);
    t.Item(WS_CHILD | WS_VISIBLE, 10, 8, 320, 10, 2900, 0x0082, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 10, 24, 96, 10, 2914, 0x0082, L"页码范围（显示页）：");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 108, 23, 46, 13, 2901, 0x0081, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 158, 24, 16, 10, 2915, 0x0082, L"至");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 178, 23, 46, 13, 2902, 0x0081, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 10, 41, 320, 10, 2909, 0x0082, L"");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 10, 56, 76, 12, 2905, 0x0080, L"可搜索 PDF");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 92, 56, 60, 12, 2906, 0x0080, L"JSONL");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 158, 56, 52, 12, 2907, 0x0080, L"TXT");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 216, 56, 52, 12, 2908, 0x0080, L"MD");
    t.Item(WS_CHILD | WS_VISIBLE, 10, 73, 60, 10, 2916, 0x0082, L"输出目录：");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 10, 85, 238, 13, 2903, 0x0081, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 254, 84, 76, 15, 2904, 0x0080, L"浏览…");
    t.Item(WS_CHILD | WS_VISIBLE, 10, 106, 320, 10, 2913, 0x0082, L"");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 8, 142, 74, 16, 2910, 0x0080, L"开始");
    t.Item(WS_CHILD | WS_VISIBLE, 88, 142, 74, 16, 2911, 0x0080, L"暂停");
    t.Item(WS_CHILD | WS_VISIBLE, 168, 142, 74, 16, 2912, 0x0080, L"取消任务");
    t.Item(WS_CHILD | WS_VISIBLE, 258, 142, 74, 16, IDCANCEL, 0x0080, L"关闭");
    DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                            g_main, OcrBatchDlgProc, 0);
}

// ---------- 三期第二块：忽略区域管理 ----------
std::vector<IgnoreRect> g_ignoreEdit;

void IgnoreDlgRefill(HWND hwnd) {
    HWND list = GetDlgItem(hwnd, 2940);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (const IgnoreRect& r : g_ignoreEdit) {
        wchar_t buf[96];
        swprintf_s(buf, L"X %.1f%% – %.1f%%，Y %.1f%% – %.1f%%", r.x0 / 10.0, r.x1 / 10.0,
                   r.y0 / 10.0, r.y1 / 10.0);
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(buf));
    }
}

INT_PTR CALLBACK OcrIgnoreDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd);
            ApplyUiFont(hwnd);
            g_ignoreEdit = LoadCurrentIgnoreRects();
            IgnoreDlgRefill(hwnd);
            return TRUE;
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case 2941: // 从本页框选添加
                    EndDialog(hwnd, 1);
                    return TRUE;
                case 2942: { // 删除选中
                    LRESULT sel = SendDlgItemMessageW(hwnd, 2940, LB_GETCURSEL, 0, 0);
                    if (sel != LB_ERR && sel < static_cast<LRESULT>(g_ignoreEdit.size())) {
                        g_ignoreEdit.erase(g_ignoreEdit.begin() + sel);
                        PersistWarn(SaveOcrIgnoreForBook(g_iniPath, g_bookPath, FormatIgnoreRects(g_ignoreEdit)));
                        IgnoreDlgRefill(hwnd);
                    }
                    return TRUE;
                }
                case 2943: // 清空
                    if (!g_ignoreEdit.empty() &&
                        MsgBox(hwnd, L"清空本书全部忽略区域？", kAppTitle,
                               MB_YESNO | MB_ICONWARNING) == IDYES) {
                        g_ignoreEdit.clear();
                        PersistWarn(SaveOcrIgnoreForBook(g_iniPath, g_bookPath, L""));
                        IgnoreDlgRefill(hwnd);
                    }
                    return TRUE;
                case IDCANCEL:
                    EndDialog(hwnd, 0);
                    return TRUE;
            }
            break;
    }
    return FALSE;
}

void DoOcrIgnoreManager() {
    if (!g_book) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    TemplateBuilder t;
    BeginDlgTemplate(t, L"忽略区域（本书）", 280, 196, 6);
    t.Item(WS_CHILD | WS_VISIBLE, 8, 6, 264, 22, 2944, 0x0082,
           L"忽略区域内的文字行会被从 OCR 结果与全部输出中剔除（按源页位置比例保存，对本书每一页生效）。");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | LBS_NOTIFY | WS_VSCROLL, 8, 32, 264, 104,
           2940, 0x0083, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 8, 142, 118, 16, 2941, 0x0080, L"从本页框选添加…");
    t.Item(WS_CHILD | WS_VISIBLE, 132, 142, 64, 16, 2942, 0x0080, L"删除选中");
    t.Item(WS_CHILD | WS_VISIBLE, 202, 142, 70, 16, 2943, 0x0080, L"清空全部");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 104, 166, 72, 16, IDCANCEL, 0x0080,
           L"关闭");
    if (DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                g_main, OcrIgnoreDlgProc, 0) == 1) {
        StartIgnoreRegionMode();
    }
}

// 本书来源是否有可写的 BookContents.dat：文件夹与 UVZ/ZIP 包可以，
// TIFF/PDF/DjVu 单文件来源没有（与目录编辑器同一口径）。
bool BookHasWritableContents() {
    if (!g_book) return false;
    DWORD attr = GetFileAttributesW(g_bookPath.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) return true;
    std::wstring ext = g_bookPath.size() >= 4 ? g_bookPath.substr(g_bookPath.size() - 4) : L"";
    for (auto& c : ext) c = towlower(c);
    return !(ext == L".tif" || ext == L"iff" || ext == L".pdf" || ext == L"jvu");
}

// ---------- 三期第二块：目录页生成目录 ----------
// 写回路径与目录编辑器一致（WriteBookContents -> 包内替换/文件夹写文件），
// 写成功后由调用方走 forceReload 原地刷新。.bak 口径由 makeBackup 决定：
// OCR 生成目录沿用目录编辑器的备份行为；「从网络获取书签」按 Judy 指示
// 不生成备份（v1.6.5——文件夹源不留 .dat.bak、包源不留 .uvz.bak）。
bool SaveTocEntriesToBook(const std::vector<TocEntry>& entries, std::wstring& err,
                          bool makeBackup) {
    std::vector<uint8_t> bytes = WriteBookContents(entries);
    DWORD attr = GetFileAttributesW(g_bookPath.c_str());
    bool isDir = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
    if (isDir) {
        std::wstring dir = g_bookPath;
        while (dir.size() > 1 && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
        if (!WriteFileWithOptionalBak(dir + L"\\BookContents.dat", bytes, makeBackup)) {
            err = makeBackup ? L"无法写入 BookContents.dat（写入失败或 .bak 备份失败）"
                             : L"无法写入 BookContents.dat（写入失败）";
            return false;
        }
        return true;
    }
    return ReplaceMemberInPackageEx(g_bookPath, L"BookContents.dat", bytes, err,
                                    g_bookPassword, makeBackup);
}

std::vector<TocEntry> g_tocGen;
bool g_tocGenMulti = false;
bool g_tocGenNoBackup = false; // 预览写回不备份开关：仅「从网络获取书签」置 true（v1.6.5）

void TocGenRefill(HWND hwnd, int select) {
    HWND list = GetDlgItem(hwnd, 2960);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (const TocEntry& e : g_tocGen) {
        std::wstring s(static_cast<size_t>(std::max(0, e.depth - 1)) * 2, L' ');
        s += e.title + L"  →  " + std::to_wstring(e.page);
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s.c_str()));
    }
    if (select >= 0 && select < static_cast<int>(g_tocGen.size()))
        SendMessageW(list, LB_SETCURSEL, static_cast<WPARAM>(select), 0);
}

void TocGenLoadEdits(HWND hwnd) {
    LRESULT sel = SendDlgItemMessageW(hwnd, 2960, LB_GETCURSEL, 0, 0);
    if (sel == LB_ERR || sel >= static_cast<LRESULT>(g_tocGen.size())) {
        SetDlgItemTextW(hwnd, 2961, L"");
        SetDlgItemTextW(hwnd, 2962, L"");
        SetDlgItemTextW(hwnd, 2963, L"");
        return;
    }
    const TocEntry& e = g_tocGen[static_cast<size_t>(sel)];
    SetDlgItemTextW(hwnd, 2961, e.title.c_str());
    SetDlgItemInt(hwnd, 2962, static_cast<UINT>(std::max(0, e.page)), FALSE);
    SetDlgItemInt(hwnd, 2963, static_cast<UINT>(std::max(1, e.depth)), FALSE);
}

INT_PTR CALLBACK OcrTocGenDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd);
            ApplyUiFont(hwnd);
            SetDlgItemTextW(hwnd, 2969,
                            g_tocGenMulti
                                ? L"⚠ 疑似多栏目录：本功能仅支持单栏，条目顺序可能错乱，请仔细核对。"
                                : L"");
            SetDlgItemTextW(hwnd, 2968, L"0");
            TocGenRefill(hwnd, g_tocGen.empty() ? -1 : 0);
            TocGenLoadEdits(hwnd);
            return TRUE;
        case WM_COMMAND: {
            LRESULT sel = SendDlgItemMessageW(hwnd, 2960, LB_GETCURSEL, 0, 0);
            bool haveSel = sel != LB_ERR && sel < static_cast<LRESULT>(g_tocGen.size());
            switch (LOWORD(wp)) {
                case 2960:
                    if (HIWORD(wp) == LBN_SELCHANGE) TocGenLoadEdits(hwnd);
                    return TRUE;
                case 2964: { // 应用修改
                    if (!haveSel) return TRUE;
                    wchar_t buf[1024] = L"";
                    GetDlgItemTextW(hwnd, 2961, buf, static_cast<int>(std::size(buf)));
                    BOOL okP = FALSE, okD = FALSE;
                    UINT pg = GetDlgItemInt(hwnd, 2962, &okP, FALSE);
                    UINT dp = GetDlgItemInt(hwnd, 2963, &okD, FALSE);
                    if (buf[0] == L'\0' || !okP || !okD || dp < 1 || dp > 9) {
                        MsgBox(hwnd, L"标题不能为空，页码须为非负整数，层级 1-9", kAppTitle,
                               MB_ICONWARNING);
                        return TRUE;
                    }
                    TocEntry& e = g_tocGen[static_cast<size_t>(sel)];
                    e.title = buf;
                    e.page = static_cast<int>(pg);
                    e.depth = static_cast<int>(dp);
                    // field5 不动：它是 PageType 存储值（恒 5），与页码无关
                    // （v1.6.4 修 A1——此前误写成页码，污染写出的 dat）。
                    TocGenRefill(hwnd, static_cast<int>(sel));
                    return TRUE;
                }
                case 2965: // 删除
                    if (haveSel) {
                        g_tocGen.erase(g_tocGen.begin() + sel);
                        TocGenRefill(hwnd,
                                     std::min(static_cast<int>(sel),
                                              static_cast<int>(g_tocGen.size()) - 1));
                        TocGenLoadEdits(hwnd);
                    }
                    return TRUE;
                case 2966: // 上移
                    if (haveSel && sel > 0) {
                        std::swap(g_tocGen[static_cast<size_t>(sel)],
                                  g_tocGen[static_cast<size_t>(sel) - 1]);
                        TocGenRefill(hwnd, static_cast<int>(sel) - 1);
                        TocGenLoadEdits(hwnd);
                    }
                    return TRUE;
                case 2967: // 下移
                    if (haveSel && sel + 1 < static_cast<LRESULT>(g_tocGen.size())) {
                        std::swap(g_tocGen[static_cast<size_t>(sel)],
                                  g_tocGen[static_cast<size_t>(sel) + 1]);
                        TocGenRefill(hwnd, static_cast<int>(sel) + 1);
                        TocGenLoadEdits(hwnd);
                    }
                    return TRUE;
                case 2970: { // 写回本书
                    if (g_tocGen.empty()) {
                        MsgBox(hwnd, L"没有可写回的条目", kAppTitle, MB_ICONWARNING);
                        return TRUE;
                    }
                    wchar_t obuf[32] = L"";
                    GetDlgItemTextW(hwnd, 2968, obuf, static_cast<int>(std::size(obuf)));
                    int offset = _wtoi(obuf);
                    std::vector<TocEntry> finalEntries = g_tocGen;
                    ApplyTocPageOffset(finalEntries, offset); // 只动页码，不碰 field5（A1）
                    std::wstring confirmText =
                        L"将以 " + std::to_wstring(finalEntries.size()) +
                        (g_tocGenNoBackup
                             ? L" 条目录替换本书现有 BookContents.dat（不生成备份文件），继续？"
                             : L" 条目录替换本书现有 BookContents.dat（原文件自动备份为 "
                               L".bak），继续？");
                    if (MsgBox(hwnd, confirmText.c_str(), kAppTitle,
                               MB_YESNO | MB_ICONWARNING) != IDYES)
                        return TRUE;
                    std::wstring err;
                    if (!SaveTocEntriesToBook(finalEntries, err, !g_tocGenNoBackup)) {
                        MsgBox(hwnd, (L"写回失败：" + err).c_str(), kAppTitle, MB_ICONERROR);
                        return TRUE;
                    }
                    EndDialog(hwnd, IDOK);
                    return TRUE;
                }
                case IDCANCEL:
                    EndDialog(hwnd, 0);
                    return TRUE;
            }
            break;
        }
    }
    return FALSE;
}

// 目录预览/编辑对话框（OCR 生成目录与「从网络获取书签」共用同一交互）：
// g_tocGen 为待预览条目、g_tocGenMulti 为多栏警告开关。确认写回后走
// forceReload 原地刷新（书不关、位置不变）。返回 true = 已写回。
bool ShowTocGenPreview(const wchar_t* title, const wchar_t* note) {
    TemplateBuilder t;
    BeginDlgTemplate(t, title, 440, 300, 17);
    t.Item(WS_CHILD | WS_VISIBLE, 8, 6, 424, 22, 2971, 0x0082, note);
    t.Item(WS_CHILD | WS_VISIBLE, 8, 30, 424, 10, 2969, 0x0082, L"");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | LBS_NOTIFY | WS_VSCROLL, 8, 44, 300, 208,
           2960, 0x0083, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 316, 44, 116, 10, 2972, 0x0082, L"标题：");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 316, 56, 116, 13, 2961, 0x0081,
           L"");
    t.Item(WS_CHILD | WS_VISIBLE, 316, 74, 116, 10, 2973, 0x0082, L"页码：");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 316, 86, 116, 13, 2962, 0x0081, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 316, 104, 116, 10, 2974, 0x0082, L"层级：");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 316, 116, 116, 13, 2963, 0x0081, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 316, 136, 116, 15, 2964, 0x0080, L"应用修改");
    t.Item(WS_CHILD | WS_VISIBLE, 316, 156, 116, 15, 2965, 0x0080, L"删除条目");
    t.Item(WS_CHILD | WS_VISIBLE, 316, 176, 56, 15, 2966, 0x0080, L"上移");
    t.Item(WS_CHILD | WS_VISIBLE, 376, 176, 56, 15, 2967, 0x0080, L"下移");
    t.Item(WS_CHILD | WS_VISIBLE, 316, 200, 116, 10, 2975, 0x0082, L"页码偏移（可负）：");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 316, 212, 116, 13, 2968, 0x0081,
           L"");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 240, 272, 92, 16, 2970, 0x0080,
           L"写回本书");
    t.Item(WS_CHILD | WS_VISIBLE, 340, 272, 92, 16, IDCANCEL, 0x0080, L"取消");
    if (DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                g_main, OcrTocGenDlgProc, 0) == IDOK) {
        // 原地刷新通则：书不关、位置不变（forceReload 路径）。
        OpenBookFromPath(g_bookPath, g_cur, false, true);
        MsgBox(g_main, L"目录已写回并刷新", kAppTitle, MB_ICONINFORMATION);
        return true;
    }
    return false;
}

void DoOcrTocGen() {
    if (!g_book || g_cur < 0) {
        MsgBox(g_main, L"请先打开一本书，并翻到目录页", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    // 与目录编辑器同一口径：单文件来源（PDF/TIFF/DjVu）没有 BookContents.dat。
    if (!BookHasWritableContents()) {
        MsgBox(g_main, L"TIFF/PDF/DjVu 单文件来源没有 BookContents.dat，不能生成目录",
               kAppTitle, MB_ICONINFORMATION);
        return;
    }
    RefreshOcrStatus();
    if (g_ocrStatus.active == OcrEngineKind::None) {
        MsgBox(g_main, g_ocrStatus.statusLine.c_str(), kAppTitle, MB_ICONINFORMATION);
        return;
    }
    PixImage img;
    double dpiX = 300.0, dpiY = 300.0;
    OcrCoordXform xf;
    if (!RenderPageFullRes(g_cur, true, img, dpiX, dpiY, &xf)) {
        MsgBox(g_main, L"当前页图像读取失败", kAppTitle, MB_ICONERROR);
        return;
    }
    xf.inScale = PrepareOcrInput(img);
    wchar_t title[96];
    swprintf_s(title, L"目录页识别（第 %d 页）", g_cur + 1);
    if (!RunOcrOnImage(std::move(img), g_cur, xf, title, false)) return;
    if (g_ocrResult.lines.empty()) {
        MsgBox(g_main, L"本页未识别到文字，无法生成目录", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    TocParseOut parsed = ParseTocFromOcr(g_ocrResult);
    if (parsed.entries.empty()) {
        MsgBox(g_main, L"未能从本页解析出目录条目（需要带尾随页码的条目行）", kAppTitle,
               MB_ICONINFORMATION);
        return;
    }
    g_tocGen = std::move(parsed.entries);
    g_tocGenMulti = parsed.multiColumnSuspected;
    g_tocGenNoBackup = false; // OCR 写回沿用 .bak 备份（与目录编辑器一致）
    ShowTocGenPreview(
        L"由目录页生成目录",
        L"本功能仅支持单栏目录页。页码为目录页上的印刷页码；如与本书页序有偏移，写回前用「页码偏移」统一调整。写回将替换本书现有目录（自动备份）。");
}

// ---------- v1.6.3：从网络获取书签（超星 cat2xml 按 SS 取目录） ----------
// 协议与失败形态见 nettoc.h。SS 来源 = BookInfo.dat 的「SS号」键（写出
// 侧 16 键约定）；缺失/不合法时弹输入框（预填原值、可改）。拉取在工作
// 线程跑（NetTocRunFetch），进度框可取消；成功后与 OCR 生成目录共用
// 同一预览/编辑框，写回路径与原地刷新口径一致；.bak 例外——网络书签
// 写回不生成备份（Judy 指示，v1.6.5，经 g_tocGenNoBackup 区分）。
std::wstring g_netSsInit;
std::string g_netSsResult;
NetTocFetchJob* g_netJob = nullptr;
const UINT WM_NETTOC_DONE = WM_APP + 51;

INT_PTR CALLBACK NetSsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd);
            ApplyUiFont(hwnd);
            SetDlgItemTextW(hwnd, 2981, g_netSsInit.c_str());
            SetFocus(GetDlgItem(hwnd, 2981));
            SendDlgItemMessageW(hwnd, 2981, EM_SETSEL, 0, static_cast<LPARAM>(-1));
            return FALSE; // 已自设焦点
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK) {
                wchar_t buf[64] = L"";
                GetDlgItemTextW(hwnd, 2981, buf, static_cast<int>(std::size(buf)));
                std::wstring v = TrimW(buf);
                std::string ss;
                bool ok = !v.empty();
                for (wchar_t ch : v) {
                    if (ch < L'0' || ch > L'9') {
                        ok = false;
                        break;
                    }
                    ss += static_cast<char>(ch);
                }
                if (!ok || !NetTocValidSs(ss)) {
                    MsgBox(hwnd, L"SS 号应为纯数字（超星 SS 号通常为 8 位），请核对后重新输入",
                           kAppTitle, MB_ICONWARNING);
                    return TRUE;
                }
                g_netSsResult = ss;
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) {
                EndDialog(hwnd, 0);
                return TRUE;
            }
            break;
    }
    return FALSE;
}

INT_PTR CALLBACK NetFetchDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG: {
            CenterDialog(hwnd);
            ApplyUiFont(hwnd);
            NetTocFetchJob* job = g_netJob;
            std::thread([job, hwnd]() {
                NetTocRunFetch(*job);
                PostMessageW(hwnd, WM_NETTOC_DONE, 0, 0);
            }).detach();
            return TRUE;
        }
        case WM_NETTOC_DONE:
            EndDialog(hwnd, IDOK);
            return TRUE;
        case WM_CLOSE:
            if (g_netJob) NetTocCancelFetch(*g_netJob);
            EnableWindow(GetDlgItem(hwnd, IDCANCEL), FALSE);
            SetDlgItemTextW(hwnd, 2990, L"正在取消…");
            return TRUE;
        case WM_COMMAND:
            if (LOWORD(wp) == IDCANCEL) {
                if (g_netJob) NetTocCancelFetch(*g_netJob);
                EnableWindow(GetDlgItem(hwnd, IDCANCEL), FALSE);
                SetDlgItemTextW(hwnd, 2990, L"正在取消…");
                return TRUE;
            }
            break;
    }
    return FALSE;
}

void DoNetToc() {
    if (!g_book) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    if (!BookHasWritableContents()) {
        MsgBox(g_main,
               L"TIFF/PDF/DjVu 单文件来源没有 BookContents.dat，无法写入目录；"
               L"「从网络获取书签」仅适用于 UVZ 包与 PDG 文件夹",
               kAppTitle, MB_ICONINFORMATION);
        return;
    }
    std::wstring ssFound = TrimW(g_book->info.Get(L"SS号"));
    std::string ss;
    bool haveSs = !ssFound.empty();
    for (wchar_t ch : ssFound) {
        if (ch < L'0' || ch > L'9') {
            haveSs = false;
            break;
        }
        ss += static_cast<char>(ch);
    }
    if (!haveSs || !NetTocValidSs(ss)) {
        g_netSsInit = ssFound; // 预填 BookInfo 原值（可能为空/不合法），用户可改
        TemplateBuilder t;
        BeginDlgTemplate(t, L"从网络获取书签", 300, 96, 5);
        t.Item(WS_CHILD | WS_VISIBLE, 8, 8, 284, 24, 2980, 0x0082,
               L"本书的 BookInfo.dat 里没有可用的 SS 号，请手动输入（超星 SS 号通常为 8 位数字）。");
        t.Item(WS_CHILD | WS_VISIBLE, 8, 42, 44, 12, 2982, 0x0082, L"SS 号：");
        t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 56, 40, 236, 14, 2981,
               0x0081, L"");
        t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 156, 68, 64, 16, IDOK, 0x0080,
               L"获取");
        t.Item(WS_CHILD | WS_VISIBLE, 228, 68, 64, 16, IDCANCEL, 0x0080, L"取消");
        if (DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                    g_main, NetSsDlgProc, 0) != IDOK)
            return;
        ss = g_netSsResult;
    }
    std::wstring ssW(ss.begin(), ss.end());
    NetTocFetchJob job;
    job.ss = ss;
    g_netJob = &job;
    {
        std::wstring label = L"正在从超星书目服务获取目录（SS " + ssW + L"），请稍候…";
        TemplateBuilder t;
        BeginDlgTemplate(t, L"从网络获取书签", 300, 72, 2);
        t.Item(WS_CHILD | WS_VISIBLE, 8, 10, 284, 13, 2990, 0x0082, label.c_str());
        t.Item(WS_CHILD | WS_VISIBLE, 118, 44, 64, 16, IDCANCEL, 0x0080, L"取消");
        DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                g_main, NetFetchDlgProc, 0);
    }
    g_netJob = nullptr;
    if (job.cancel != 0) return; // 用户取消：静默收尾
    switch (job.result.status) {
        case NetTocStatus::Ok: {
            size_t count = job.entries.size();
            g_tocGen = std::move(job.entries);
            g_tocGenMulti = false;
            g_tocGenNoBackup = true; // 网络书签写回不生成备份（Judy 指示，v1.6.5）
            std::wstring note = L"目录来自超星书目服务（SS " + ssW + L"，共 " +
                                std::to_wstring(count) +
                                L" 条）。页码为书目记录的正文页号；如与本书页序有偏移，"
                                L"写回前用「页码偏移」统一调整。写回将替换本书现有目录（不生成备份）。";
            ShowTocGenPreview(L"从网络获取书签", note.c_str());
            break;
        }
        case NetTocStatus::EmptyToc:
            MsgBox(g_main,
                   (L"书目服务中暂无该书的目录数据（SS " + ssW +
                    L"）。\n可核对 SS 号是否正确，或改用「工具 → OCR → 由目录页生成目录」从本书目录页识别。")
                       .c_str(),
                   kAppTitle, MB_ICONINFORMATION);
            break;
        case NetTocStatus::AuthFail:
            MsgBox(g_main,
                   (L"书目服务未返回数据（SS " + ssW +
                    L"）。\n请核对 SS 号是否正确；若 SS 无误，可能是服务暂时异常，请稍后重试。")
                       .c_str(),
                   kAppTitle, MB_ICONWARNING);
            break;
        case NetTocStatus::HttpError:
            MsgBox(g_main,
                   (L"书目服务返回 HTTP " + std::to_wstring(job.result.httpStatus) +
                    L"，获取失败，请稍后重试。")
                       .c_str(),
                   kAppTitle, MB_ICONWARNING);
            break;
        case NetTocStatus::BadResponse:
            MsgBox(g_main, L"书目服务返回的内容无法解析，获取失败，请稍后重试。", kAppTitle,
                   MB_ICONWARNING);
            break;
        default: // NetworkError
            MsgBox(g_main,
                   (L"网络请求失败（错误码 " + std::to_wstring(job.result.sysError) +
                    L"），请检查网络连接后重试。")
                       .c_str(),
                   kAppTitle, MB_ICONWARNING);
            break;
    }
}

// PixImage -> WIC 编码到内存。PNG 保留 alpha；JPEG 自动白底合成。
bool EncodePixToMemory(const PixImage& img, const GUID& format, float jpegQuality, double dpiX,
                       double dpiY, std::vector<uint8_t>& out) {
    out.clear();
    if (!g_wic || img.Empty()) return false;
    PixImage white;
    const PixImage* use = &img;
    if (format == GUID_ContainerFormatJpeg) {
        bool hasAlpha = false;
        for (uint32_t c : img.px)
            if ((c >> 24) != 0xFF) { hasAlpha = true; break; }
        if (hasAlpha) {
            white = img;
            CompositeOnWhite(white);
            use = &white;
        }
    }
    IWICBitmap* wb = nullptr;
    HRESULT hr = g_wic->CreateBitmapFromMemory(
        static_cast<UINT>(use->w), static_cast<UINT>(use->h), GUID_WICPixelFormat32bppBGRA,
        static_cast<UINT>(use->w * 4), static_cast<UINT>(use->px.size() * 4),
        reinterpret_cast<BYTE*>(const_cast<uint32_t*>(use->px.data())), &wb);
    if (FAILED(hr) || !wb) return false;
    bool ok = false;
    IStream* stream = nullptr;
    if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) && stream) {
        IWICBitmapEncoder* enc = nullptr;
        if (SUCCEEDED(g_wic->CreateEncoder(format, nullptr, &enc)) && enc) {
            if (SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache))) {
                IWICBitmapFrameEncode* fe = nullptr;
                IPropertyBag2* props = nullptr;
                if (SUCCEEDED(enc->CreateNewFrame(&fe, &props)) && fe) {
                    if (format == GUID_ContainerFormatJpeg && props) {
                        PROPBAG2 pb{};
                        pb.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
                        VARIANT v;
                        VariantInit(&v);
                        v.vt = VT_R4;
                        v.fltVal = jpegQuality;
                        props->Write(1, &pb, &v);
                    }
                    HRESULT ihr = fe->Initialize(props);
                    if (props) props->Release();
                    if (SUCCEEDED(ihr) && SUCCEEDED(fe->SetSize(static_cast<UINT>(use->w),
                                                                static_cast<UINT>(use->h))) &&
                        SUCCEEDED(fe->SetResolution(dpiX, dpiY)) &&
                        SUCCEEDED(fe->WriteSource(wb, nullptr)) && SUCCEEDED(fe->Commit()) &&
                        SUCCEEDED(enc->Commit()))
                        ok = true;
                    fe->Release();
                }
            }
            enc->Release();
        }
        if (ok) {
            HGLOBAL hg = nullptr;
            if (SUCCEEDED(GetHGlobalFromStream(stream, &hg)) && hg) {
                void* data = GlobalLock(hg);
                size_t sz = GlobalSize(hg);
                if (data && sz) {
                    out.assign(static_cast<uint8_t*>(data), static_cast<uint8_t*>(data) + sz);
                } else {
                    ok = false;
                }
                GlobalUnlock(hg);
            } else {
                ok = false;
            }
        }
        stream->Release();
    }
    wb->Release();
    return ok && !out.empty();
}

bool EncodePixToFile(const PixImage& img, const std::wstring& path, const GUID& format,
                     float jpegQuality, double dpiX, double dpiY) {
    std::vector<uint8_t> bytes;
    if (!EncodePixToMemory(img, format, jpegQuality, dpiX, dpiY, bytes)) return false;
    return WriteWholeFile(path, bytes);
}

// 另存/导出前的管线选项（仅管线开启时问）：勾选 = 应用图像处理。
bool g_savePipeApply = true;
INT_PTR CALLBACK SavePipeOptDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd);
            CheckDlgButton(hwnd, 2800, BST_CHECKED);
            return TRUE;
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK) {
                g_savePipeApply = IsDlgButtonChecked(hwnd, 2800) == BST_CHECKED;
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) { EndDialog(hwnd, 0); return TRUE; }
            break;
    }
    return FALSE;
}

// 管线开启时先问一句是否应用处理效果；取消返回 false。
bool AskApplyPipe(const wchar_t* title) {
    if (!PipeOn()) return true;
    g_savePipeApply = true;
    TemplateBuilder t;
    BeginDlgTemplate(t, title, 240, 64, 3);
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 12, 10, 216, 12, 2800, 0x0080,
           L"应用图像处理效果（当前预设，全分辨率）");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 62, 36, 70, 16, IDOK, 0x0080, L"继续");
    t.Item(WS_CHILD | WS_VISIBLE, 142, 36, 70, 16, IDCANCEL, 0x0080, L"取消");
    return DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                   g_main, SavePipeOptDlgProc, 0) == IDOK;
}

void DoSavePage() {
    if (!g_book || g_cur < 0) {
        MsgBox(g_main, L"请先打开一本书并定位到一页", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    if (!AskApplyPipe(L"另存当前页")) return;
    bool usePipe = PipeOn() && g_savePipeApply;
    PixImage img;
    double dpiX = 300.0, dpiY = 300.0;
    if (!RenderPageFullRes(g_cur, usePipe, img, dpiX, dpiY)) {
        MsgBox(g_main, L"当前页图像读取失败", kAppTitle, MB_ICONERROR);
        return;
    }
    wchar_t file[1024] = L"";
    {
        std::wstring def = DispName(g_cur);
        for (auto& c : def)
            if (wcschr(L"\\/:*?\"<>|", c)) c = L'_';
        size_t dot = def.rfind(L'.');
        if (dot != std::wstring::npos) def = def.substr(0, dot);
        // 页名来自书内文件名、无长度约束：wstring 拼接 + 显式截断后
        // 有界拷入（v1.6.4 B10，与 v1.6.2 书签两处同一改法；原定长
        // swprintf_s 拼用户串在超长页名下会触发 UCRT 约束违反）。
        std::wstring defName = def + L".jpg";
        if (defName.size() > 120) defName = defName.substr(0, 120) + L"…";
        size_t n = std::min(defName.size(), std::size(file) - 1);
        std::copy(defName.begin(), defName.begin() + static_cast<long>(n), file);
        file[n] = L'\0';
    }
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_main;
    ofn.lpstrFilter = L"JPEG 图像 (*.jpg)\0*.jpg\0PNG 图像 (*.png)\0*.png\0"
                      L"BMP 图像 (*.bmp)\0*.bmp\0TIFF 图像 (*.tif)\0*.tif\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = static_cast<DWORD>(std::size(file));
    ofn.lpstrDefExt = L"jpg";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_ENABLEHOOK | OFN_EXPLORER;
    ofn.lpfnHook = CenterOfnHookProc; // v1.4.2：弹窗居中通则
    if (!GetSaveFileNameW(&ofn)) return;
    GUID fmt = GUID_ContainerFormatJpeg;
    const wchar_t* ext = L".jpg";
    switch (ofn.nFilterIndex) {
        case 2: fmt = GUID_ContainerFormatPng; ext = L".png"; break;
        case 3: fmt = GUID_ContainerFormatBmp; ext = L".bmp"; break;
        case 4: fmt = GUID_ContainerFormatTiff; ext = L".tif"; break;
        default: break;
    }
    std::wstring path = file;
    if (path.find(L'.') == std::wstring::npos) path += ext;
    // 从 PixImage 编码：PNG/TIFF 保留强制透明的 alpha，JPEG 自动白底合成。
    bool ok = EncodePixToFile(img, path, fmt, 0.92f, dpiX, dpiY);
    if (ok) {
        MsgBox(g_main, (L"已保存：" + path).c_str(), kAppTitle, MB_ICONINFORMATION);
    } else {
        MsgBox(g_main, L"保存失败（WIC 编码或写文件失败）", kAppTitle, MB_ICONERROR);
    }
}

// ---------- 文件：打印 ----------
// 打印内容 = 当前显示状态的页图（GetPageBitmap，含当前旋转），按纸面适配；
// 页集计算走 viewlogic 的 ComputePrintPages（有原生测试覆盖）。
struct PrintCfg {
    int mode = 0;    // 0 全部 1 当前页 2 范围
    int parity = 0;  // 0 全部 1 奇数页 2 偶数页
    bool twoUp = false;
    bool noPipe = false; // 二期：不应用图像处理（页集回到源页口径）
    int from = 1, to = 1;
};
PrintCfg g_printCfg;

// 打印的有效页集口径：应用管线 -> 显示页（含分割半页）；否则源页。
int PrintEffTotal() {
    if (!g_book) return 0;
    return (PipeOn() && !g_printCfg.noPipe) ? DispCount()
                                            : static_cast<int>(g_book->pages.size());
}

void PrintRefreshLabel(HWND hwnd) {
    bool usePipe = PipeOn() && !g_printCfg.noPipe;
    int cur = usePipe ? g_cur : DispSrc(g_cur);
    wchar_t label[128];
    swprintf_s(label, L"共 %d 页，当前第 %d 页%s", PrintEffTotal(), cur + 1,
               PipeOn() ? (usePipe ? L"（套用图像处理）" : L"（原始页图）") : L"");
    SetDlgItemTextW(hwnd, 2540, label);
}

INT_PTR CALLBACK PrintOptDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd); {
            PrintRefreshLabel(hwnd);
            CheckDlgButton(hwnd, 2500, g_printCfg.mode == 0 ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 2501, g_printCfg.mode == 1 ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 2502, g_printCfg.mode == 2 ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 2520, g_printCfg.parity == 0 ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 2521, g_printCfg.parity == 1 ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 2522, g_printCfg.parity == 2 ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 2530, g_printCfg.twoUp ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 2541, g_printCfg.noPipe ? BST_CHECKED : BST_UNCHECKED);
            EnableWindow(GetDlgItem(hwnd, 2541), PipeOn() ? TRUE : FALSE);
            SetDlgItemInt(hwnd, 2510, static_cast<UINT>(g_printCfg.from), FALSE);
            SetDlgItemInt(hwnd, 2511, static_cast<UINT>(g_printCfg.to), FALSE);
            return TRUE;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == 2541) {
                g_printCfg.noPipe = IsDlgButtonChecked(hwnd, 2541) == BST_CHECKED;
                PrintRefreshLabel(hwnd);
                return TRUE;
            }
            if (LOWORD(wp) == IDOK) {
                g_printCfg.mode = IsDlgButtonChecked(hwnd, 2501) == BST_CHECKED ? 1
                                  : IsDlgButtonChecked(hwnd, 2502) == BST_CHECKED ? 2 : 0;
                g_printCfg.parity = IsDlgButtonChecked(hwnd, 2521) == BST_CHECKED ? 1
                                    : IsDlgButtonChecked(hwnd, 2522) == BST_CHECKED ? 2 : 0;
                g_printCfg.twoUp = IsDlgButtonChecked(hwnd, 2530) == BST_CHECKED;
                BOOL okF = FALSE, okT = FALSE;
                UINT f = GetDlgItemInt(hwnd, 2510, &okF, FALSE);
                UINT tv = GetDlgItemInt(hwnd, 2511, &okT, FALSE);
                g_printCfg.noPipe = IsDlgButtonChecked(hwnd, 2541) == BST_CHECKED;
                int total = PrintEffTotal();
                if (g_printCfg.mode == 2 &&
                    (!okF || !okT || f < 1 || tv < f || static_cast<int>(tv) > total)) {
                    MsgBox(hwnd, L"页码范围无效", kAppTitle, MB_ICONWARNING);
                    return TRUE;
                }
                g_printCfg.from = static_cast<int>(f);
                g_printCfg.to = static_cast<int>(tv);
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) { EndDialog(hwnd, 0); return TRUE; }
            break;
    }
    return FALSE;
}

void DoPrint() {
    if (!g_book || g_book->pages.empty()) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    g_printCfg.noPipe = false;
    int total = PrintEffTotal();
    g_printCfg.from = 1;
    g_printCfg.to = total;
    {
        TemplateBuilder t;
        BeginDlgTemplate(t, L"打印选项", 260, 212, 16);
        t.Item(WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 8, 6, 244, 62, 2509, 0x0080, L"范围");
        t.Item(WS_CHILD | WS_VISIBLE, 170, 31, 76, 10, 2540, 0x0082, L"");
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | WS_GROUP, 20, 30, 70, 12, 2500,
               0x0080, L"全部页");
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON, 96, 30, 70, 12, 2501, 0x0080,
               L"当前页");
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON, 20, 48, 52, 12, 2502, 0x0080,
               L"页范围");
        t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 76, 47, 44, 13, 2510, 0x0081, L"");
        t.Item(WS_CHILD | WS_VISIBLE, 124, 49, 12, 10, 2512, 0x0082, L"到");
        t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 140, 47, 44, 13, 2511, 0x0081, L"");
        t.Item(WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 8, 74, 244, 32, 2519, 0x0080, L"奇偶页");
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | WS_GROUP, 20, 88, 70, 12, 2520,
               0x0080, L"全部页");
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON, 96, 88, 70, 12, 2521, 0x0080,
               L"仅奇数页");
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON, 172, 88, 70, 12, 2522, 0x0080,
               L"仅偶数页");
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 8, 114, 244, 12, 2530, 0x0080,
               L"每张纸拼 2 页");
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 8, 132, 244, 12, 2541, 0x0080,
               L"不应用图像处理（打印原始页图）");
        t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 92, 184, 70, 16, IDOK, 0x0080,
               L"打印…");
        t.Item(WS_CHILD | WS_VISIBLE, 172, 184, 70, 16, IDCANCEL, 0x0080, L"取消");
        if (DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                    g_main, PrintOptDlgProc, 0) != IDOK)
            return;
    }
    PrintRangeMode mode = g_printCfg.mode == 1   ? PrintRangeMode::Current
                          : g_printCfg.mode == 2 ? PrintRangeMode::Range
                                                 : PrintRangeMode::All;
    PrintParity parity = g_printCfg.parity == 1   ? PrintParity::Odd
                         : g_printCfg.parity == 2 ? PrintParity::Even
                                                  : PrintParity::Both;
    bool usePipe = PipeOn() && !g_printCfg.noPipe;
    int curIdx = usePipe ? g_cur : DispSrc(g_cur);
    std::vector<int> pages =
        ComputePrintPages(total, mode, curIdx, g_printCfg.from, g_printCfg.to, parity);
    if (pages.empty()) {
        MsgBox(g_main, L"按当前选项没有可打印的页", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    PRINTDLGW pd{};
    pd.lStructSize = sizeof(pd);
    pd.hwndOwner = g_main;
    pd.Flags = PD_RETURNDC | PD_NOSELECTION | PD_NOPAGENUMS | PD_ENABLEPRINTHOOK;
    pd.lpfnPrintHook = CenterPrintHookProc; // v1.4.2：弹窗居中通则
    pd.nCopies = 1;
    if (!PrintDlgW(&pd)) return; // 用户在系统对话框里取消
    HDC dc = pd.hDC;
    bool driverCopies = (pd.Flags & PD_USEDEVMODECOPIESANDCOLLATE) != 0;
    int copies = driverCopies ? 1 : std::max(1, static_cast<int>(pd.nCopies));
    int paperW = GetDeviceCaps(dc, HORZRES);
    int paperH = GetDeviceCaps(dc, VERTRES);
    int margin = std::max(24, std::min(paperW, paperH) / 25);
    DOCINFOW di{};
    di.cbSize = sizeof(di);
    di.lpszDocName = g_book->title.c_str();
    if (StartDocW(dc, &di) > 0) {
        int per = g_printCfg.twoUp ? 2 : 1;
        for (int c = 0; c < copies; ++c) {
            for (size_t s = 0; s < pages.size(); s += static_cast<size_t>(per)) {
                StartPage(dc);
                for (int slot = 0; slot < per && s + static_cast<size_t>(slot) < pages.size();
                     ++slot) {
                    int pidx = pages[s + static_cast<size_t>(slot)];
                    HBITMAP bmp = nullptr;
                    HBITMAP owned = nullptr;
                    int bw = 0, bh = 0;
                    if (usePipe) {
                        // 全分辨率管线输出（打印口径）；强制透明按白底合成上纸。
                        PixImage img;
                        double dx = 300.0, dy = 300.0;
                        if (RenderPageFullRes(pidx, true, img, dx, dy)) {
                            if (g_pipe.forceAlpha) CompositeOnWhite(img);
                            owned = PixToBitmap(img, false);
                            bmp = owned;
                            bw = img.w;
                            bh = img.h;
                        }
                    } else if (GetSrcBitmapRaw(pidx, bmp, bw, bh)) {
                        // 原始页图路径（一期口径：源页 + 当前旋转）
                    }
                    if (bmp) {
                        PrintRect slotR = PrintSlotRect(paperW, paperH, margin,
                                                        g_printCfg.twoUp, slot, margin / 2);
                        PrintRect fit = PrintFitRect(bw, bh, slotR);
                        HDC mem = CreateCompatibleDC(dc);
                        HGDIOBJ old = SelectObject(mem, bmp);
                        SetStretchBltMode(dc, HALFTONE);
                        SetBrushOrgEx(dc, 0, 0, nullptr);
                        StretchBlt(dc, fit.x, fit.y, fit.w, fit.h, mem, 0, 0, bw, bh, SRCCOPY);
                        SelectObject(mem, old);
                        DeleteDC(mem);
                    }
                    if (owned) DeleteObject(owned);
                }
                EndPage(dc);
            }
        }
        EndDoc(dc);
    }
    DeleteDC(dc);
    if (pd.hDevMode) GlobalFree(pd.hDevMode);
    if (pd.hDevNames) GlobalFree(pd.hDevNames);
}

// ---------- 查看：全屏 ----------
void SetFullscreen(bool on) {
    if (on == g_fullscreen) return;
    if (on) {
        g_fsWasMaximized = IsZoomed(g_main) != FALSE;
        if (g_fsWasMaximized) SendMessageW(g_main, WM_SYSCOMMAND, SC_RESTORE, 0);
        GetWindowRect(g_main, &g_fsRestoreRect);
        g_fsRestoreStyle = static_cast<DWORD>(GetWindowLongW(g_main, GWL_STYLE));
        g_fsMenu = GetMenu(g_main);
        SetMenu(g_main, nullptr); // 全屏时连菜单栏一起藏
        HMONITOR mon = MonitorFromWindow(g_main, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(mon, &mi);
        SetWindowLongW(g_main, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(g_main, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
        g_fullscreen = true;
        g_fsToolbarShown = false;
        SetTimer(g_main, 9, 400, nullptr); // 鼠标移顶唤出工具栏的轮询
    } else {
        KillTimer(g_main, 9);
        if (g_fsMenu) {
            SetMenu(g_main, g_fsMenu);
            g_fsMenu = nullptr;
        }
        SetWindowLongW(g_main, GWL_STYLE, static_cast<LONG>(g_fsRestoreStyle));
        SetWindowPos(g_main, nullptr, g_fsRestoreRect.left, g_fsRestoreRect.top,
                     g_fsRestoreRect.right - g_fsRestoreRect.left,
                     g_fsRestoreRect.bottom - g_fsRestoreRect.top,
                     SWP_FRAMECHANGED | SWP_NOZORDER);
        if (g_fsWasMaximized) SendMessageW(g_main, WM_SYSCOMMAND, SC_MAXIMIZE, 0);
        g_fullscreen = false;
        g_fsToolbarShown = false;
    }
    LayoutMain();
}

// ---------- 工具：转 PDF（第二块原样） ----------
struct ExportRange {
    int from = 1, to = 1, total = 0;
    bool noPipe = false; // 二期：不应用图像处理
};
ExportRange g_expRange;

void ExportRangeRefreshLabel(HWND hwnd) {
    bool usePipe = PipeOn() && !g_expRange.noPipe;
    g_expRange.total = usePipe ? DispCount()
                               : (g_book ? static_cast<int>(g_book->pages.size()) : 0);
    wchar_t label[128];
    swprintf_s(label, L"导出范围（%s，共 %d 页）：",
               usePipe ? L"按显示页序列（含分割半页）" : L"按页序列", g_expRange.total);
    SetDlgItemTextW(hwnd, 1412, label);
}

INT_PTR CALLBACK ExportRangeDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd); {
            CheckDlgButton(hwnd, 1415, g_expRange.noPipe ? BST_CHECKED : BST_UNCHECKED);
            EnableWindow(GetDlgItem(hwnd, 1415), PipeOn() ? TRUE : FALSE);
            ExportRangeRefreshLabel(hwnd);
            SetDlgItemInt(hwnd, 1410, static_cast<UINT>(g_expRange.from), FALSE);
            SetDlgItemInt(hwnd, 1411, static_cast<UINT>(g_expRange.to), FALSE);
            return TRUE;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == 1415) {
                g_expRange.noPipe = IsDlgButtonChecked(hwnd, 1415) == BST_CHECKED;
                ExportRangeRefreshLabel(hwnd);
                SetDlgItemInt(hwnd, 1410, 1, FALSE);
                SetDlgItemInt(hwnd, 1411, static_cast<UINT>(g_expRange.total), FALSE);
                return TRUE;
            }
            if (LOWORD(wp) == IDOK) {
                BOOL okF = FALSE, okT = FALSE;
                UINT f = GetDlgItemInt(hwnd, 1410, &okF, FALSE);
                UINT tv = GetDlgItemInt(hwnd, 1411, &okT, FALSE);
                if (!okF || !okT || f < 1 || tv < f || static_cast<int>(tv) > g_expRange.total) {
                    MsgBox(hwnd, L"页码范围无效", kAppTitle, MB_ICONWARNING);
                    return TRUE;
                }
                g_expRange.from = static_cast<int>(f);
                g_expRange.to = static_cast<int>(tv);
                g_expRange.noPipe = IsDlgButtonChecked(hwnd, 1415) == BST_CHECKED;
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) {
                EndDialog(hwnd, 0);
                return TRUE;
            }
            break;
    }
    return FALSE;
}

struct ExportJob {
    Book* book = nullptr;
    std::wstring out;
    size_t from = 0, to = 0;
    bool usePipe = false; // 二期：走管线渲染 -> ExportPdfFromImages
    bool cancel = false;
    bool ok = false;
    std::wstring err;
};
HWND g_exportBar = nullptr;

INT_PTR CALLBACK ExportProgDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* job = reinterpret_cast<ExportJob*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd); {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, lp);
            job = reinterpret_cast<ExportJob*>(lp);
            g_exportBar = CreateWindowExW(0, PROGRESS_CLASSW, nullptr,
                                          WS_CHILD | WS_VISIBLE | PBS_SMOOTH, Scale(8), Scale(22),
                                          Scale(324), Scale(14), hwnd, nullptr, g_inst, nullptr);
            SendMessageW(g_exportBar, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
            PostMessageW(hwnd, WM_APP + 7, 0, 0);
            ApplyUiFont(hwnd);
            return TRUE;
        }
        case WM_APP + 7: {
            if (!job) return TRUE;
            HWND bar = g_exportBar;
            auto pump = [job, bar, hwnd](size_t done, size_t total) {
                if (bar && total > 0)
                    SendMessageW(bar, PBM_SETPOS, static_cast<WPARAM>(done * 100 / total), 0);
                wchar_t label[96];
                swprintf_s(label, L"正在导出：第 %zu / %zu 页", done, total);
                SetDlgItemTextW(hwnd, 1510, label);
                MSG m;
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
                return !job->cancel;
            };
            if (job->usePipe) {
                // 管线路径：逐显示页全分辨率渲染 -> JPEG（白底合成）-> 组装 PDF；
                // 大纲按显示页换算（分割半页计入页序）。
                std::vector<PdfPageImage> pages;
                size_t total = job->to - job->from + 1;
                bool fail = false;
                for (size_t i = 0; i < total && !job->cancel; ++i) {
                    int d = static_cast<int>(job->from + i);
                    PixImage img;
                    double dx = 300.0, dy = 300.0;
                    std::vector<uint8_t> jpg;
                    if (!RenderPageFullRes(d, true, img, dx, dy) ||
                        !EncodePixToMemory(img, GUID_ContainerFormatJpeg, 0.9f, dx, dy, jpg)) {
                        job->err = L"第 " + std::to_wstring(d + 1) + L" 页处理或编码失败";
                        fail = true;
                        break;
                    }
                    PdfImageInfo ii;
                    ii.width = img.w;
                    ii.height = img.h;
                    ii.dpiX = dx;
                    ii.dpiY = dy;
                    ii.components = 3;
                    ii.isJpeg = true;
                    pages.push_back(PdfPageImage{std::move(jpg), ii});
                    if (!pump(i + 1, total)) break;
                }
                if (!fail && !job->cancel && job->book) {
                    std::vector<PdfOutlineItem> outline;
                    // 前置段大纲（与直接路径一致：有 dat 时按 PlanFrontTocItems
                    // 合成，目标页按显示页换算，只在 [job->from, job->to] 内时收入；
                    // 去重口径同直接路径：topTitles 只计有有效目标的 dat 顶层条目）。
                    if (job->book->hasContentsDat) {
                        std::set<std::wstring> topTitles;
                        for (size_t i = 0; i < job->book->toc.size(); ++i)
                            if (job->book->toc[i].depth <= 1 &&
                                i < job->book->tocTarget.size() &&
                                job->book->tocTarget[i] >= 0)
                                topTitles.insert(job->book->toc[i].title);
                        auto first = SegmentFirstPages(job->book->pages);
                        for (const auto& fi : PlanFrontTocItems(first, topTitles)) {
                            int td = SrcToDisp(first[static_cast<size_t>(fi.seg)]);
                            if (td < static_cast<int>(job->from) ||
                                td > static_cast<int>(job->to))
                                continue;
                            PdfOutlineItem oi;
                            oi.title = fi.label;
                            oi.depth = 1;
                            oi.page = td - static_cast<int>(job->from);
                            outline.push_back(oi);
                        }
                    }
                    for (size_t i = 0; i < job->book->toc.size(); ++i) {
                        int t = i < job->book->tocTarget.size() ? job->book->tocTarget[i] : -1;
                        int td = t >= 0 ? SrcToDisp(t) : -1;
                        if (td < static_cast<int>(job->from) || td > static_cast<int>(job->to))
                            continue;
                        PdfOutlineItem oi;
                        oi.title = job->book->toc[i].title;
                        oi.depth = std::max(1, job->book->toc[i].depth);
                        oi.page = td - static_cast<int>(job->from);
                        outline.push_back(oi);
                    }
                    std::wstring author =
                        job->book->hasInfo ? job->book->info.Get(L"作者") : L"";
                    std::wstring err;
                    job->ok = ExportPdfFromImages(job->out, job->book->title, author, pages,
                                                  outline, pump, err);
                    job->err = err;
                }
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            PdfExportOptions opt;
            opt.from = job->from;
            opt.to = job->to;
            opt.transcode = WicTranscodeToJpeg;
            opt.progress = pump;
            std::wstring err;
            job->ok = ExportPdf(*job->book, job->out, opt, err);
            job->err = err;
            EndDialog(hwnd, IDOK);
            return TRUE;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDCANCEL && job) {
                job->cancel = true;
                return TRUE;
            }
            break;
    }
    return FALSE;
}

void DoExportPdf() {
    if (!g_book || g_book->pages.empty()) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    g_expRange.noPipe = false;
    g_expRange.total = PipeOn() ? DispCount() : static_cast<int>(g_book->pages.size());
    g_expRange.from = 1;
    g_expRange.to = g_expRange.total;
    {
        TemplateBuilder t;
        BeginDlgTemplate(t, L"转 PDF · 导出范围", 240, 118, 8);
        t.Item(WS_CHILD | WS_VISIBLE, 8, 6, 224, 10, 1412, 0x0082, L"导出范围：");
        t.Item(WS_CHILD | WS_VISIBLE, 8, 24, 30, 10, 1413, 0x0082, L"从第");
        t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 40, 22, 50, 13, 1410, 0x0081, L"");
        t.Item(WS_CHILD | WS_VISIBLE, 96, 24, 30, 10, 1414, 0x0082, L"页到第");
        t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 128, 22, 50, 13, 1411, 0x0081, L"");
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 8, 44, 224, 12, 1415, 0x0080,
               L"不应用图像处理（导出原始页图）");
        t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 76, 88, 70, 16, IDOK, 0x0080, L"下一步");
        t.Item(WS_CHILD | WS_VISIBLE, 156, 88, 70, 16, IDCANCEL, 0x0080, L"取消");
        if (DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                    g_main, ExportRangeDlgProc, 0) != IDOK)
            return;
    }
    std::wstring defName = g_book->title;
    for (auto& c : defName)
        if (wcschr(L"\\/:*?\"<>|", c)) c = L'_';
    if (defName.empty()) defName = L"book";
    defName += L".pdf";
    std::vector<wchar_t> fileBuf(1024, L'\0');
    wcsncpy_s(fileBuf.data(), fileBuf.size(), defName.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_main;
    ofn.lpstrFilter = L"PDF 文件 (*.pdf)\0*.pdf\0";
    ofn.lpstrFile = fileBuf.data();
    ofn.nMaxFile = static_cast<DWORD>(fileBuf.size());
    ofn.lpstrDefExt = L"pdf";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_ENABLEHOOK | OFN_EXPLORER;
    ofn.lpfnHook = CenterOfnHookProc; // v1.4.2：弹窗居中通则
    if (!GetSaveFileNameW(&ofn)) return;

    ExportJob job;
    job.book = g_book.get();
    job.out = fileBuf.data();
    job.from = static_cast<size_t>(g_expRange.from) - 1;
    job.to = static_cast<size_t>(g_expRange.to) - 1;
    job.usePipe = PipeOn() && !g_expRange.noPipe;
    TemplateBuilder t;
    BeginDlgTemplate(t, L"转 PDF · 正在导出", 340, 84, 2);
    t.Item(WS_CHILD | WS_VISIBLE, 8, 6, 324, 10, 1510, 0x0082, L"正在导出…");
    t.Item(WS_CHILD | WS_VISIBLE, 130, 56, 80, 16, IDCANCEL, 0x0080, L"取消");
    DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()), g_main,
                            ExportProgDlgProc, reinterpret_cast<LPARAM>(&job));
    if (job.ok) {
        MsgBox(g_main, (L"已导出：" + job.out).c_str(), kAppTitle, MB_ICONINFORMATION);
    } else if (!job.cancel) {
        MsgBox(g_main, (L"导出失败：" + job.err).c_str(), kAppTitle, MB_ICONERROR);
    }
}

// ---------- 工具：批量导出图片（二期 ⑪） ----------
// 整本（或范围）套用当前预设全分辨率出图到文件夹；可勾选不应用图像处理。
struct ImgExpCfg {
    int fmt = 0; // 0 PNG 1 JPG
    int from = 1, to = 1;
    bool noPipe = false;
};
ImgExpCfg g_imgExp;

int ImgExpEffTotal() {
    if (!g_book) return 0;
    return (PipeOn() && !g_imgExp.noPipe) ? DispCount()
                                          : static_cast<int>(g_book->pages.size());
}

INT_PTR CALLBACK ImgExpDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd); {
            CheckDlgButton(hwnd, 2700, g_imgExp.fmt == 0 ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 2701, g_imgExp.fmt == 1 ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, 2720, g_imgExp.noPipe ? BST_CHECKED : BST_UNCHECKED);
            EnableWindow(GetDlgItem(hwnd, 2720), PipeOn() ? TRUE : FALSE);
            wchar_t label[128];
            swprintf_s(label, L"共 %d 页%s", ImgExpEffTotal(),
                       (PipeOn() && !g_imgExp.noPipe) ? L"（显示页，套用图像处理）" : L"（原始页图）");
            SetDlgItemTextW(hwnd, 2730, label);
            SetDlgItemInt(hwnd, 2710, static_cast<UINT>(g_imgExp.from), FALSE);
            SetDlgItemInt(hwnd, 2711, static_cast<UINT>(g_imgExp.to), FALSE);
            return TRUE;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == 2720) {
                g_imgExp.noPipe = IsDlgButtonChecked(hwnd, 2720) == BST_CHECKED;
                wchar_t label[128];
                swprintf_s(label, L"共 %d 页%s", ImgExpEffTotal(),
                           (PipeOn() && !g_imgExp.noPipe) ? L"（显示页，套用图像处理）" : L"（原始页图）");
                SetDlgItemTextW(hwnd, 2730, label);
                SetDlgItemInt(hwnd, 2710, 1, FALSE);
                SetDlgItemInt(hwnd, 2711, static_cast<UINT>(ImgExpEffTotal()), FALSE);
                return TRUE;
            }
            if (LOWORD(wp) == IDOK) {
                g_imgExp.fmt = IsDlgButtonChecked(hwnd, 2701) == BST_CHECKED ? 1 : 0;
                g_imgExp.noPipe = IsDlgButtonChecked(hwnd, 2720) == BST_CHECKED;
                BOOL okF = FALSE, okT = FALSE;
                UINT f = GetDlgItemInt(hwnd, 2710, &okF, FALSE);
                UINT tv = GetDlgItemInt(hwnd, 2711, &okT, FALSE);
                if (!okF || !okT || f < 1 || tv < f || static_cast<int>(tv) > ImgExpEffTotal()) {
                    MsgBox(hwnd, L"页码范围无效", kAppTitle, MB_ICONWARNING);
                    return TRUE;
                }
                g_imgExp.from = static_cast<int>(f);
                g_imgExp.to = static_cast<int>(tv);
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            if (LOWORD(wp) == IDCANCEL) { EndDialog(hwnd, 0); return TRUE; }
            break;
    }
    return FALSE;
}

struct ImgExpJob {
    std::wstring dir;
    int fmt = 0;
    int from = 0, to = 0; // 0 基页下标（口径随 usePipe）
    bool usePipe = false;
    bool cancel = false;
    int done = 0, failed = 0;
};
HWND g_imgExpBar = nullptr;

INT_PTR CALLBACK ImgExpProgDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* job = reinterpret_cast<ImgExpJob*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd); {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, lp);
            job = reinterpret_cast<ImgExpJob*>(lp);
            g_imgExpBar = CreateWindowExW(0, PROGRESS_CLASSW, nullptr,
                                          WS_CHILD | WS_VISIBLE | PBS_SMOOTH, Scale(8), Scale(22),
                                          Scale(324), Scale(14), hwnd, nullptr, g_inst, nullptr);
            SendMessageW(g_imgExpBar, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
            PostMessageW(hwnd, WM_APP + 7, 0, 0);
            ApplyUiFont(hwnd);
            return TRUE;
        }
        case WM_APP + 7: {
            if (!job) return TRUE;
            int total = job->to - job->from + 1;
            const GUID& fmtGuid =
                job->fmt == 1 ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng;
            const wchar_t* ext = job->fmt == 1 ? L".jpg" : L".png";
            for (int i = 0; i < total && !job->cancel; ++i) {
                int d = job->from + i;
                PixImage img;
                double dx = 300.0, dy = 300.0;
                bool ok = RenderPageFullRes(d, job->usePipe, img, dx, dy);
                if (ok) {
                    wchar_t name[64];
                    swprintf_s(name, L"img_%04d%s", d + 1, ext);
                    std::wstring path = job->dir;
                    if (!path.empty() && path.back() != L'\\') path += L'\\';
                    path += name;
                    ok = EncodePixToFile(img, path, fmtGuid, 0.92f, dx, dy);
                }
                if (ok) ++job->done; else ++job->failed;
                if (g_imgExpBar && total > 0)
                    SendMessageW(g_imgExpBar, PBM_SETPOS,
                                 static_cast<WPARAM>((i + 1) * 100 / total), 0);
                wchar_t label[96];
                swprintf_s(label, L"正在导出：第 %d / %d 页", i + 1, total);
                SetDlgItemTextW(hwnd, 2750, label);
                MSG m;
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
            }
            EndDialog(hwnd, IDOK);
            return TRUE;
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDCANCEL && job) {
                job->cancel = true;
                return TRUE;
            }
            break;
    }
    return FALSE;
}

void DoExportImages() {
    if (!g_book || g_book->pages.empty()) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    g_imgExp.noPipe = false;
    g_imgExp.from = 1;
    g_imgExp.to = ImgExpEffTotal();
    {
        TemplateBuilder t;
        BeginDlgTemplate(t, L"批量导出图片", 250, 128, 10);
        t.Item(WS_CHILD | WS_VISIBLE, 8, 6, 234, 10, 2730, 0x0082, L"");
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON | WS_GROUP, 16, 22, 90, 12, 2700,
               0x0080, L"PNG（保留透明）");
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON, 116, 22, 90, 12, 2701, 0x0080,
               L"JPG（白底）");
        t.Item(WS_CHILD | WS_VISIBLE, 8, 42, 30, 10, 2731, 0x0082, L"从第");
        t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 40, 40, 50, 13, 2710, 0x0081, L"");
        t.Item(WS_CHILD | WS_VISIBLE, 96, 42, 30, 10, 2732, 0x0082, L"页到第");
        t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER, 128, 40, 50, 13, 2711, 0x0081, L"");
        t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 8, 60, 234, 12, 2720, 0x0080,
               L"不应用图像处理（导出原始页图）");
        t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 76, 100, 70, 16, IDOK, 0x0080,
               L"选文件夹…");
        t.Item(WS_CHILD | WS_VISIBLE, 156, 100, 70, 16, IDCANCEL, 0x0080, L"取消");
        if (DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                    g_main, ImgExpDlgProc, 0) != IDOK)
            return;
    }
    std::wstring dir;
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IFileOpenDialog, reinterpret_cast<void**>(&dlg))))
        return;
    FILEOPENDIALOGOPTIONS opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    if (SUCCEEDED(dlg->Show(g_main))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                dir = path;
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dlg->Release();
    if (dir.empty()) return;

    ImgExpJob job;
    job.dir = dir;
    job.fmt = g_imgExp.fmt;
    job.from = g_imgExp.from - 1;
    job.to = g_imgExp.to - 1;
    job.usePipe = PipeOn() && !g_imgExp.noPipe;
    TemplateBuilder t;
    BeginDlgTemplate(t, L"批量导出图片 · 正在导出", 340, 84, 2);
    t.Item(WS_CHILD | WS_VISIBLE, 8, 6, 324, 10, 2750, 0x0082, L"正在导出…");
    t.Item(WS_CHILD | WS_VISIBLE, 130, 56, 80, 16, IDCANCEL, 0x0080, L"取消");
    DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()), g_main,
                            ImgExpProgDlgProc, reinterpret_cast<LPARAM>(&job));
    // 完成文案：目录串无长度约束，改 wstring 拼接 + 显式截断（v1.6.4
    // B10；原 wchar_t[512] + swprintf_s 拼用户路径同为 UCRT 约束违反类）。
    std::wstring dirShown = dir;
    if (dirShown.size() > 400) dirShown = dirShown.substr(0, 400) + L"…";
    std::wstring msg;
    if (job.cancel) {
        msg = L"已取消：完成 " + std::to_wstring(job.done) + L" 页，失败 " +
              std::to_wstring(job.failed) + L" 页（共 " +
              std::to_wstring(job.to - job.from + 1) + L" 页）";
    } else if (job.failed == 0) {
        msg = L"已导出 " + std::to_wstring(job.done) + L" 页到：\n" + dirShown;
    } else {
        msg = L"导出完成：成功 " + std::to_wstring(job.done) + L" 页，失败 " +
              std::to_wstring(job.failed) + L" 页\n目录：" + dirShown;
    }
    MsgBox(g_main, msg.c_str(), kAppTitle,
                job.failed == 0 ? MB_ICONINFORMATION : MB_ICONWARNING);
}

// ---------- 工具：图像处理对话框（二期 ⑫） ----------
// 布局参照原版：左参数、右预览；滑杆与下拉框用代码创建（模板只支持预置类）。
// 控件 ID：滑杆 2660-2671、预设下拉 2682、底色下拉 2683、预览 2650。
// v1.3.0 数值控件改造：每个滑杆配「－ 步进钮＋数值框＋＋ 步进钮」三件套
// （代码创建）：数值框 ID = 2800+序号*3、－ = +1、＋ = +2（序号见
// kPipeSliders）；数值框可键入确切值（回车/失焦提交、超界钳制），步进
// 按参数粒度。角度微调框（2616）配步进钮 2890/2891（0.10°）。
enum {
    PID_S_ILLUM = 2660, PID_S_CROP, PID_S_BRIGHT, PID_S_CONTRAST, PID_S_GAMMA,
    PID_S_DESPECK, PID_S_USMAMT, PID_S_USMRAD, PID_S_BINWIN, PID_S_BINOFF, PID_S_SPLIT,
    PID_S_INK, PID_S_DEWARP,
    // v1.6.1 分支新增：色阶五滑杆（2673-2677）、二值化块大小/C（2678/2679）
    PID_S_LVL_INB, PID_S_LVL_INW, PID_S_LVL_GAM, PID_S_LVL_OUTB, PID_S_LVL_OUTW,
    PID_S_BINBLK, PID_S_BINC,
    PID_C_PRESET = 2682, PID_C_BG = 2683,
    PID_C_TONECH = 2684,    // 色调通道下拉（亮度/R/G/B，代码创建）
    PID_C_BINMETHOD = 2688, // 二值化方法下拉（代码创建）
    PID_B_CURVE = 2655,     // 「编辑曲线…」（模板按钮）
    PID_B_TONERESET = 2656, // 「重置本通道」（模板按钮）
    PID_T_CURVESUM = 2633   // 曲线状态摘要静态文本（模板）
};
const UINT WM_PIPE_EDIT_COMMIT = WM_APP + 24; // 数值框失焦提交（延迟出焦点切换）
struct PipeSliderCfg {
    int slider;   // PID_S_*
    int vmin, vmax;
    int step;     // 步进粒度（滑杆单位）
    int fmt;      // 0=整数 1=带符号 2=伽马（值/100，两位小数）
    bool oddSnap; // 提交时取奇数（二值化窗口）
};
const PipeSliderCfg kPipeSliders[] = {
    {PID_S_ILLUM, 0, 100, 5, 0, false},   {PID_S_CROP, 0, 20, 1, 0, false},
    {PID_S_BRIGHT, -100, 100, 5, 1, false}, {PID_S_CONTRAST, -100, 100, 5, 1, false},
    {PID_S_GAMMA, 20, 300, 5, 2, false},  {PID_S_DESPECK, 1, 32, 1, 0, false},
    {PID_S_USMAMT, 0, 200, 5, 0, false},  {PID_S_USMRAD, 1, 6, 1, 0, false},
    {PID_S_BINWIN, 3, 99, 2, 0, true},    {PID_S_BINOFF, -30, 30, 1, 1, false},
    {PID_S_SPLIT, -100, 100, 5, 1, false}, {PID_S_INK, 0, 100, 5, 0, false},
    {PID_S_DEWARP, 0, 100, 5, 0, false},
    // v1.6.1 分支新增（序号 13-19，三件套 ID 顺延）：色阶五参数（编辑
    // 当前色调通道的一组）、二值化 OpenCV 法的块大小（奇数吸附）与 C。
    {PID_S_LVL_INB, 0, 254, 1, 0, false}, {PID_S_LVL_INW, 1, 255, 1, 0, false},
    {PID_S_LVL_GAM, 10, 999, 5, 2, false}, {PID_S_LVL_OUTB, 0, 255, 1, 0, false},
    {PID_S_LVL_OUTW, 0, 255, 1, 0, false},
    {PID_S_BINBLK, 11, 51, 2, 0, true},   {PID_S_BINC, -30, 30, 1, 1, false},
};
const int kPipeSliderCount = static_cast<int>(std::size(kPipeSliders));
int PipeEditId(int idx) { return 2800 + idx * 3; }
int PipeBtnId(int idx, int which) { return 2800 + idx * 3 + which; } // 1=－ 2=＋
const PipeSliderCfg* PipeCfgBySlider(int sliderId) {
    for (const auto& c : kPipeSliders)
        if (c.slider == sliderId) return &c;
    return nullptr;
}
const PipeSliderCfg* PipeCfgByEdit(int editId, int* idxOut) {
    int d = editId - 2800;
    if (d < 0 || d % 3 != 0 || d / 3 >= kPipeSliderCount) return nullptr;
    if (idxOut) *idxOut = d / 3;
    return &kPipeSliders[d / 3];
}
struct PipeDlgState {
    PipeParams p;
    bool on = false;
    int alphaBg = 0;
    int disp = 0;
    HBITMAP preview = nullptr;
    bool syncing = false;
    int toneChannel = 0; // 色调组当前编辑通道（0=亮度 1=R 2=G 3=B，仅对话框状态，不入参数）
};
PipeDlgState g_pipeDlg;

HWND PipeDlgMakeSlider(HWND parent, const RECT& rcDlgUnits, int id, int vmin, int vmax, int pos) {
    RECT rc = rcDlgUnits;
    MapDialogRect(parent, &rc);
    HWND s = CreateWindowExW(0, TRACKBAR_CLASSW, nullptr,
                             WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_AUTOTICKS, rc.left, rc.top,
                             rc.right - rc.left, rc.bottom - rc.top, parent,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_inst, nullptr);
    SendMessageW(s, TBM_SETRANGE, TRUE, MAKELPARAM(vmin, vmax));
    SendMessageW(s, TBM_SETPOS, TRUE, pos);
    return s;
}
HWND PipeDlgMakeCombo(HWND parent, const RECT& rcDlgUnits, int id) {
    RECT rc = rcDlgUnits;
    MapDialogRect(parent, &rc);
    return CreateWindowExW(0, WC_COMBOBOXW, nullptr,
                           WS_CHILD | WS_VISIBLE | WS_VSCROLL | CBS_DROPDOWNLIST, rc.left,
                           rc.top, rc.right - rc.left, 120, parent,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_inst, nullptr);
}
int PipeDlgSliderPos(HWND hwnd, int id) {
    return static_cast<int>(SendMessageW(GetDlgItem(hwnd, id), TBM_GETPOS, 0, 0));
}
void PipeDlgSetSlider(HWND hwnd, int id, int pos) {
    SendMessageW(GetDlgItem(hwnd, id), TBM_SETPOS, TRUE, pos);
}

// 数值框文本 <-> 滑杆位置（格式/钳制/奇数吸附都在此收口）。
void PipeFormatVal(const PipeSliderCfg& c, int pos, wchar_t* buf, size_t n) {
    if (c.fmt == 2) swprintf_s(buf, n, L"%.2f", pos / 100.0);
    else if (c.fmt == 1) swprintf_s(buf, n, L"%+d", pos);
    else swprintf_s(buf, n, L"%d", pos);
}
int PipeParseVal(const PipeSliderCfg& c, const wchar_t* text) {
    int pos;
    if (c.fmt == 2) {
        double v = _wtof(text);
        pos = static_cast<int>(v * 100 + (v >= 0 ? 0.5 : -0.5));
    } else {
        pos = _wtoi(text);
    }
    pos = std::clamp(pos, c.vmin, c.vmax);
    if (c.oddSnap) {
        pos |= 1;
        if (pos > c.vmax) pos -= 2;
    }
    return pos;
}
// 数值框从滑杆现值刷新（force=false 时不打扰正在编辑的那个框）。
void PipeDlgSyncEdit(HWND dlg, int editId, bool force) {
    const PipeSliderCfg* c = PipeCfgByEdit(editId, nullptr);
    if (!c) return;
    HWND ed = GetDlgItem(dlg, editId);
    if (!ed || (!force && GetFocus() == ed)) return;
    wchar_t buf[32];
    PipeFormatVal(*c, PipeDlgSliderPos(dlg, c->slider), buf, std::size(buf));
    SetWindowTextW(ed, buf);
}
void PipeDlgSyncAllEdits(HWND dlg, bool force) {
    for (int i = 0; i < kPipeSliderCount; ++i) PipeDlgSyncEdit(dlg, PipeEditId(i), force);
}
void PipeDlgChanged(HWND hwnd); // 前置声明（定义在预览刷新之后）
// 数值框提交：解析→钳制→回写滑杆→走既有变更通道（预览刷新）。
void PipeDlgCommitEdit(HWND dlg, int editId) {
    const PipeSliderCfg* c = PipeCfgByEdit(editId, nullptr);
    if (!c) return;
    HWND ed = GetDlgItem(dlg, editId);
    wchar_t buf[64] = {};
    GetWindowTextW(ed, buf, static_cast<int>(std::size(buf)));
    int pos = PipeParseVal(*c, buf);
    PipeDlgSetSlider(dlg, c->slider, pos);
    PipeDlgSyncEdit(dlg, editId, true);
    PipeDlgChanged(dlg);
}
// 数值框子类：回车提交、Esc 还原（都吃掉消息，不触发对话框缺省按钮
// 「确定」）；失焦经父窗口延迟提交（避开焦点切换中途刷新预览）。
LRESULT CALLBACK PipeEditSubProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR subId,
                                 DWORD_PTR ref) {
    if (msg == WM_KEYDOWN && (wp == VK_RETURN || wp == VK_ESCAPE)) {
        HWND dlg = GetParent(hwnd);
        int id = GetDlgCtrlID(hwnd);
        if (wp == VK_RETURN) PipeDlgCommitEdit(dlg, id);
        else PipeDlgSyncEdit(dlg, id, true);
        return 0;
    }
    if (msg == WM_KILLFOCUS)
        PostMessageW(GetParent(hwnd), WM_PIPE_EDIT_COMMIT, static_cast<WPARAM>(GetDlgCtrlID(hwnd)), 0);
    return DefSubclassProc(hwnd, msg, wp, lp);
}
HWND PipeDlgMakeBtn(HWND parent, const RECT& rcDlgUnits, int id, const wchar_t* text) {
    RECT rc = rcDlgUnits;
    MapDialogRect(parent, &rc);
    return CreateWindowExW(0, WC_BUTTONW, text, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, rc.left,
                           rc.top, rc.right - rc.left, rc.bottom - rc.top, parent,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_inst, nullptr);
}
HWND PipeDlgMakeEdit(HWND parent, const RECT& rcDlgUnits, int id) {
    RECT rc = rcDlgUnits;
    MapDialogRect(parent, &rc);
    HWND e = CreateWindowExW(WS_EX_CLIENTEDGE, WC_EDITW, nullptr,
                             WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_CENTER, rc.left, rc.top,
                             rc.right - rc.left, rc.bottom - rc.top, parent,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_inst, nullptr);
    if (e) SetWindowSubclass(e, PipeEditSubProc, 1, 0);
    return e;
}
// 一行三件套：－钮 / 数值框 / ＋钮（x 位置全对话框统一）。
void PipeDlgMakeTrio(HWND parent, int idx, int y) {
    PipeDlgMakeBtn(parent, RECT{176, y, 190, y + 12}, PipeBtnId(idx, 1), L"-");
    PipeDlgMakeEdit(parent, RECT{192, y, 226, y + 12}, PipeEditId(idx));
    PipeDlgMakeBtn(parent, RECT{228, y, 242, y + 12}, PipeBtnId(idx, 2), L"+");
}
// 色调组（预览下方）用的一行三件套：x 基准可参数化（－钮自 x 起，
// 数值框 x+16..x+50，＋钮 x+52..x+66）。
void PipeDlgMakeTrioAt(HWND parent, int idx, int x, int y) {
    PipeDlgMakeBtn(parent, RECT{x, y, x + 14, y + 12}, PipeBtnId(idx, 1), L"-");
    PipeDlgMakeEdit(parent, RECT{x + 16, y, x + 50, y + 12}, PipeEditId(idx));
    PipeDlgMakeBtn(parent, RECT{x + 52, y, x + 66, y + 12}, PipeBtnId(idx, 2), L"+");
}

// ---------- 色调组（v1.6.1 分支新增）：通道切换与曲线编辑 ----------
int PipeDlgSliderPos(HWND hwnd, int id); // 前置声明（定义在本节之后）
void PipeDlgSetSlider(HWND hwnd, int id, int pos);
void PipeDlgSyncEdit(HWND dlg, int editId, bool force);
// 色阶五滑杆只显示「当前编辑通道」的一组参数：切通道前先把滑杆现值
// 存回旧通道，再把新通道的值载入滑杆（ReadControls 的全量读取只认
// g_pipeDlg.toneChannel，不读通道下拉本身，避免切换瞬间串通道）。
void PipeDlgReadToneLevels(HWND hwnd) {
    auto& st = g_pipeDlg;
    LevelsParams& lv = st.p.levels[st.toneChannel];
    lv.inBlack = PipeDlgSliderPos(hwnd, PID_S_LVL_INB);
    lv.inWhite = PipeDlgSliderPos(hwnd, PID_S_LVL_INW);
    lv.gamma100 = PipeDlgSliderPos(hwnd, PID_S_LVL_GAM);
    lv.outBlack = PipeDlgSliderPos(hwnd, PID_S_LVL_OUTB);
    lv.outWhite = PipeDlgSliderPos(hwnd, PID_S_LVL_OUTW);
}
void PipeDlgWriteToneSummary(HWND hwnd) {
    auto& st = g_pipeDlg;
    const auto& pts = st.p.curvePts[st.toneChannel];
    wchar_t buf[64];
    if (CurveIsIdentity(pts)) swprintf_s(buf, L"恒等（对角线）");
    else swprintf_s(buf, L"%d 个锚点", static_cast<int>(NormalizeCurvePoints(pts).size()));
    SetDlgItemTextW(hwnd, PID_T_CURVESUM, buf);
}
void PipeDlgWriteToneControls(HWND hwnd) {
    auto& st = g_pipeDlg;
    bool wasSyncing = st.syncing;
    st.syncing = true;
    const LevelsParams& lv = st.p.levels[st.toneChannel];
    PipeDlgSetSlider(hwnd, PID_S_LVL_INB, lv.inBlack);
    PipeDlgSetSlider(hwnd, PID_S_LVL_INW, lv.inWhite);
    PipeDlgSetSlider(hwnd, PID_S_LVL_GAM, lv.gamma100);
    PipeDlgSetSlider(hwnd, PID_S_LVL_OUTB, lv.outBlack);
    PipeDlgSetSlider(hwnd, PID_S_LVL_OUTW, lv.outWhite);
    SendMessageW(GetDlgItem(hwnd, PID_C_TONECH), CB_SETCURSEL, st.toneChannel, 0);
    PipeDlgWriteToneSummary(hwnd);
    st.syncing = wasSyncing;
    // 数值框跟随新载入的滑杆值（强制刷新，不受焦点守卫影响）。
    for (int idx = 13; idx <= 17; ++idx) PipeDlgSyncEdit(hwnd, PipeEditId(idx), true);
}
// 当前预览页的灰度直方图（原始页图、管线处理前，与预览同源下采样）：
// 曲线编辑器的底图数据源（Photoshop 显示输入直方图的同口径）。
void PipeDlgComputeHist(uint32_t hist[256]);
// 曲线编辑子对话框（定义在管线对话框之后）：编辑 work 副本，IDOK 才
// 写回。hist 为打开瞬间的直方图快照。
struct CurveEditRequest {
    std::vector<CurvePoint>* pts = nullptr; // [in/out] 目标通道点列
    int channel = 0;
    uint32_t hist[256] = {0};
};
bool DoCurveEditDialog(HWND parent, CurveEditRequest& req);

void PipeDlgWriteControls(HWND hwnd) {
    auto& st = g_pipeDlg;
    st.syncing = true;
    CheckDlgButton(hwnd, 2602, st.on ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, 2611, st.p.illum ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, 2614, st.p.deskew ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, 2617, st.p.crop ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, 2630, st.p.despeckle ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, 2632, st.p.sharpen ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, 2635, st.p.binarize ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, 2640, st.p.split ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, 2642, st.p.forceAlpha ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, 2644, st.p.clahe ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, 2646, st.p.descreen ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, 2619, st.p.ink ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, 2621, st.p.dewarp ? BST_CHECKED : BST_UNCHECKED);
    PipeDlgSetSlider(hwnd, PID_S_ILLUM, st.p.illumStrength);
    PipeDlgSetSlider(hwnd, PID_S_CROP, st.p.cropMarginPct);
    PipeDlgSetSlider(hwnd, PID_S_BRIGHT, st.p.brightness);
    PipeDlgSetSlider(hwnd, PID_S_CONTRAST, st.p.contrast);
    PipeDlgSetSlider(hwnd, PID_S_GAMMA, st.p.gamma100);
    PipeDlgSetSlider(hwnd, PID_S_DESPECK, st.p.despeckleSize);
    PipeDlgSetSlider(hwnd, PID_S_USMAMT, st.p.usmAmount);
    PipeDlgSetSlider(hwnd, PID_S_USMRAD, st.p.usmRadius);
    PipeDlgSetSlider(hwnd, PID_S_BINWIN, st.p.binWindow);
    PipeDlgSetSlider(hwnd, PID_S_BINOFF, st.p.binOffset);
    PipeDlgSetSlider(hwnd, PID_S_SPLIT, st.p.splitOffset);
    PipeDlgSetSlider(hwnd, PID_S_INK, st.p.inkStrength);
    PipeDlgSetSlider(hwnd, PID_S_DEWARP, st.p.dewarpStrength);
    PipeDlgSetSlider(hwnd, PID_S_BINBLK, st.p.binBlock);
    PipeDlgSetSlider(hwnd, PID_S_BINC, st.p.binC);
    SendMessageW(GetDlgItem(hwnd, PID_C_BINMETHOD), CB_SETCURSEL, st.p.binMethod, 0);
    wchar_t buf[32];
    swprintf_s(buf, L"%.2f", st.p.deskewManual100 / 100.0);
    SetDlgItemTextW(hwnd, 2616, buf);
    SendMessageW(GetDlgItem(hwnd, PID_C_BG), CB_SETCURSEL, st.alphaBg, 0);
    PipeDlgWriteToneControls(hwnd); // 色阶滑杆＋通道下拉＋曲线摘要（置于 SyncAllEdits 前，色阶数值框由其内统一同步）
    PipeDlgSyncAllEdits(hwnd, true);
    st.syncing = false;
}

void PipeDlgReadControls(HWND hwnd) {
    auto& st = g_pipeDlg;
    auto chk = [&](int id) { return IsDlgButtonChecked(hwnd, id) == BST_CHECKED; };
    st.on = chk(2602);
    st.p.illum = chk(2611);
    st.p.illumStrength = PipeDlgSliderPos(hwnd, PID_S_ILLUM);
    st.p.deskew = chk(2614);
    std::wstring t = GetDlgEditText(hwnd, 2616);
    double mv = _wtof(t.c_str());
    st.p.deskewManual100 = std::clamp(static_cast<int>(mv * 100 + (mv >= 0 ? 0.5 : -0.5)), -500, 500);
    st.p.crop = chk(2617);
    st.p.cropMarginPct = PipeDlgSliderPos(hwnd, PID_S_CROP);
    st.p.brightness = PipeDlgSliderPos(hwnd, PID_S_BRIGHT);
    st.p.contrast = PipeDlgSliderPos(hwnd, PID_S_CONTRAST);
    st.p.gamma100 = PipeDlgSliderPos(hwnd, PID_S_GAMMA);
    st.p.despeckle = chk(2630);
    st.p.despeckleSize = PipeDlgSliderPos(hwnd, PID_S_DESPECK);
    st.p.sharpen = chk(2632);
    st.p.usmAmount = PipeDlgSliderPos(hwnd, PID_S_USMAMT);
    st.p.usmRadius = PipeDlgSliderPos(hwnd, PID_S_USMRAD);
    st.p.binarize = chk(2635);
    st.p.binWindow = PipeDlgSliderPos(hwnd, PID_S_BINWIN) | 1;
    st.p.binOffset = PipeDlgSliderPos(hwnd, PID_S_BINOFF);
    int bm = static_cast<int>(SendMessageW(GetDlgItem(hwnd, PID_C_BINMETHOD), CB_GETCURSEL, 0, 0));
    if (bm >= 0 && bm <= 2) st.p.binMethod = bm;
    st.p.binBlock = PipeDlgSliderPos(hwnd, PID_S_BINBLK) | 1;
    st.p.binC = PipeDlgSliderPos(hwnd, PID_S_BINC);
    PipeDlgReadToneLevels(hwnd); // 色阶滑杆 -> 当前编辑通道（通道下拉本身不在此读取）
    st.p.split = chk(2640);
    st.p.splitOffset = PipeDlgSliderPos(hwnd, PID_S_SPLIT);
    st.p.forceAlpha = chk(2642);
    st.p.clahe = chk(2644);
    st.p.descreen = chk(2646);
    st.p.ink = chk(2619);
    st.p.inkStrength = PipeDlgSliderPos(hwnd, PID_S_INK);
    st.p.dewarp = chk(2621);
    st.p.dewarpStrength = PipeDlgSliderPos(hwnd, PID_S_DEWARP);
    int bg = static_cast<int>(SendMessageW(GetDlgItem(hwnd, PID_C_BG), CB_GETCURSEL, 0, 0));
    if (bg >= 0) st.alphaBg = bg;
}

void PipeDlgUpdateLabels(HWND hwnd) {
    // v1.3.0：旧静态值标签（2671-2679）已改为可编辑数值框；刷新 = 把各
    // 数值框同步到滑杆现值（正在编辑的框跳过，不抢用户输入）。
    PipeDlgSyncAllEdits(hwnd, false);
}

// 预览合成：强制透明时把直线 alpha 压到所选底上（棋盘格/白/灰/黑）。
PixImage PipePreviewCompose(const PixImage& img, int bgMode) {
    bool anyAlpha = false;
    for (uint32_t c : img.px)
        if ((c >> 24) != 0xFF) { anyAlpha = true; break; }
    if (!anyAlpha) return img;
    PixImage out = img;
    for (int y = 0; y < out.h; ++y)
        for (int x = 0; x < out.w; ++x) {
            uint32_t& c = out.px[static_cast<size_t>(y) * out.w + x];
            int a = static_cast<int>(c >> 24);
            int bg = bgMode == 0 ? (((x / 8) + (y / 8)) % 2 ? 200 : 242)
                     : bgMode == 1 ? 255
                     : bgMode == 2 ? 128
                                   : 0;
            int r = (static_cast<int>((c >> 16) & 0xFF) * a + bg * (255 - a) + 127) / 255;
            int g = (static_cast<int>((c >> 8) & 0xFF) * a + bg * (255 - a) + 127) / 255;
            int b = (static_cast<int>(c & 0xFF) * a + bg * (255 - a) + 127) / 255;
            c = MakeRGB(r, g, b, 255);
        }
    return out;
}

HBITMAP PipePreviewFit(HBITMAP srcBmp, int bw, int bh, int boxW, int boxH) {
    HDC dc = GetDC(nullptr);
    HBITMAP out = CreateCompatibleBitmap(dc, boxW, boxH);
    if (!out) {
        ReleaseDC(nullptr, dc);
        return nullptr;
    }
    HDC ddc = CreateCompatibleDC(dc);
    HGDIOBJ df = SelectObject(ddc, out);
    RECT r{0, 0, boxW, boxH};
    HBRUSH bg = CreateSolidBrush(GetSysColor(COLOR_BTNFACE));
    FillRect(ddc, &r, bg);
    DeleteObject(bg);
    if (srcBmp && bw > 0 && bh > 0) {
        double s = std::min(static_cast<double>(boxW) / bw, static_cast<double>(boxH) / bh);
        int dw = std::max(1, static_cast<int>(bw * s));
        int dh = std::max(1, static_cast<int>(bh * s));
        HDC sdc = CreateCompatibleDC(dc);
        HGDIOBJ so = SelectObject(sdc, srcBmp);
        SetStretchBltMode(ddc, HALFTONE);
        SetBrushOrgEx(ddc, 0, 0, nullptr);
        StretchBlt(ddc, (boxW - dw) / 2, (boxH - dh) / 2, dw, dh, sdc, 0, 0, bw, bh, SRCCOPY);
        SelectObject(sdc, so);
        DeleteDC(sdc);
    }
    SelectObject(ddc, df);
    DeleteDC(ddc);
    ReleaseDC(nullptr, dc);
    return out;
}

void PipeDlgComputeHist(uint32_t hist[256]) {
    std::memset(hist, 0, 256 * sizeof(uint32_t));
    int src = (g_book && g_pipeDlg.disp >= 0) ? DispSrc(g_pipeDlg.disp) : -1;
    if (src < 0) return;
    HBITMAP raw = nullptr;
    int rw = 0, rh = 0;
    if (!GetSrcBitmapRaw(src, raw, rw, rh) || !raw) return;
    PixImage img = BitmapToPix(raw, rw, rh);
    if (img.Empty()) return;
    img = DownscaleTo(img, 720);
    for (uint32_t c : img.px) hist[GrayOf(c)]++;
}

void PipeDlgRefreshPreview(HWND hwnd) {
    auto& st = g_pipeDlg;
    HWND pv = GetDlgItem(hwnd, 2650);
    RECT prc;
    GetClientRect(pv, &prc);
    int boxW = std::max(1, static_cast<int>(prc.right));
    int boxH = std::max(1, static_cast<int>(prc.bottom));
    HBITMAP fitted = nullptr;
    int src = (g_book && st.disp >= 0) ? DispSrc(st.disp) : -1;
    if (src >= 0) {
        HBITMAP raw = nullptr;
        int rw = 0, rh = 0;
        if (GetSrcBitmapRaw(src, raw, rw, rh) && raw) {
            PixImage img = BitmapToPix(raw, rw, rh);
            if (!img.Empty()) {
                img = DownscaleTo(img, 720);
                PageAnalysis ana;
                const PageAnalysis* pa = GetAnalysis(src, ana) ? &ana : nullptr;
                ApplyPipe(img, st.p, pa);
                int half = (st.disp < DispCount()) ? g_disp[static_cast<size_t>(st.disp)].half : 0;
                if (st.p.split && half == 0) half = 1; // 已提交参数未开分割时预览左半
                if (st.p.split && half != 0) {
                    std::vector<uint8_t> gray;
                    ToGray(img, gray);
                    int sp = DetectSpineX(gray, img.w, img.h);
                    if (sp < 0 && pa && pa->spineX >= 0 && pa->anaW > 0)
                        sp = static_cast<int>(pa->spineX * (static_cast<double>(img.w) / pa->anaW) + 0.5);
                    if (sp < 0) sp = img.w / 2;
                    sp += st.p.splitOffset * img.w / 1000;
                    sp = std::clamp(sp, 1, img.w - 1);
                    img = SplitHalf(img, sp, half == 1);
                }
                img = PipePreviewCompose(img, st.alphaBg);
                HBITMAP pb = PixToBitmap(img, false);
                if (pb) {
                    fitted = PipePreviewFit(pb, img.w, img.h, boxW, boxH);
                    DeleteObject(pb);
                }
            }
        }
    }
    if (!fitted) fitted = PipePreviewFit(nullptr, 0, 0, boxW, boxH);
    HBITMAP old = reinterpret_cast<HBITMAP>(
        SendMessageW(pv, STM_SETIMAGE, IMAGE_BITMAP, reinterpret_cast<LPARAM>(fitted)));
    if (old && old != fitted) DeleteObject(old);
    if (st.preview && st.preview != fitted && st.preview != old) DeleteObject(st.preview);
    st.preview = fitted;
    wchar_t buf[96];
    swprintf_s(buf, L"%d / %d", st.disp + 1, std::max(1, DispCount()));
    SetDlgItemTextW(hwnd, 2681, buf);
    if (src >= 0) {
        PageAnalysis ana;
        if (GetAnalysis(src, ana))
            swprintf_s(buf, L"测角 %.2f°（分析图检测）", ana.skewDeg);
        else
            swprintf_s(buf, L"测角 —");
        SetDlgItemTextW(hwnd, 2680, buf);
    }
    PipeDlgUpdateLabels(hwnd);
}

void PipeDlgMarkCustom(HWND hwnd) {
    SendMessageW(GetDlgItem(hwnd, PID_C_PRESET), CB_SETCURSEL, 0, 0);
}

void PipeDlgChanged(HWND hwnd) {
    if (g_pipeDlg.syncing) return;
    PipeDlgReadControls(hwnd);
    PipeDlgMarkCustom(hwnd);
    PipeDlgRefreshPreview(hwnd);
}

void PipeDlgCleanupPreview(HWND hwnd) {
    HWND pv = GetDlgItem(hwnd, 2650);
    HBITMAP old = reinterpret_cast<HBITMAP>(
        SendMessageW(pv, STM_SETIMAGE, IMAGE_BITMAP, reinterpret_cast<LPARAM>(nullptr)));
    if (old) DeleteObject(old);
    if (g_pipeDlg.preview && g_pipeDlg.preview != old) DeleteObject(g_pipeDlg.preview);
    g_pipeDlg.preview = nullptr;
}

INT_PTR CALLBACK PipeDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto& st = g_pipeDlg;
    switch (msg) {
        case WM_INITDIALOG:
            CenterDialog(hwnd); // v1.4.2：弹窗居中通则
            ApplyUiFont(hwnd); {
            PipeDlgMakeCombo(hwnd, RECT{44, 4, 140, 16}, PID_C_PRESET);
            HWND preset = GetDlgItem(hwnd, PID_C_PRESET);
            SendMessageW(preset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"自定义"));
            SendMessageW(preset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"拍照书"));
            SendMessageW(preset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"影印书"));
            SendMessageW(preset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"文字书"));
            int sel = 0;
            if (st.p == PipePresetPhoto()) sel = 1;
            else if (st.p == PipePresetPrint()) sel = 2;
            else if (st.p == PipePresetText()) sel = 3;
            SendMessageW(preset, CB_SETCURSEL, sel, 0);
            PipeDlgMakeCombo(hwnd, RECT{110, 401, 242, 413}, PID_C_BG);
            HWND bgc = GetDlgItem(hwnd, PID_C_BG);
            SendMessageW(bgc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"棋盘格"));
            SendMessageW(bgc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"白色"));
            SendMessageW(bgc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"灰色"));
            SendMessageW(bgc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"黑色"));
            // v1.6.1 分支新增：色调通道下拉（二值化方法下拉同处创建）。
            PipeDlgMakeCombo(hwnd, RECT{302, 258, 398, 270}, PID_C_TONECH);
            HWND tch = GetDlgItem(hwnd, PID_C_TONECH);
            SendMessageW(tch, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"亮度"));
            SendMessageW(tch, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"R"));
            SendMessageW(tch, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"G"));
            SendMessageW(tch, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"B"));
            SendMessageW(tch, CB_SETCURSEL, st.toneChannel, 0);
            PipeDlgMakeCombo(hwnd, RECT{130, 286, 242, 298}, PID_C_BINMETHOD);
            HWND bmc = GetDlgItem(hwnd, PID_C_BINMETHOD);
            SendMessageW(bmc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"现有（局部均值）"));
            SendMessageW(bmc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"OpenCV 均值"));
            SendMessageW(bmc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"OpenCV 高斯"));
            SendMessageW(bmc, CB_SETCURSEL, st.p.binMethod, 0);
            // 滑杆范围与 kPipeSliders 一致（照度旧范围 0..200 与参数钳制
            // 0..100 不符，v1.3.0 一并改正）。
            PipeDlgMakeSlider(hwnd, RECT{84, 48, 172, 62}, PID_S_ILLUM, 0, 100, st.p.illumStrength);
            PipeDlgMakeSlider(hwnd, RECT{84, 92, 172, 106}, PID_S_CROP, 0, 20, st.p.cropMarginPct);
            PipeDlgMakeSlider(hwnd, RECT{84, 107, 172, 121}, PID_S_INK, 0, 100, st.p.inkStrength);
            PipeDlgMakeSlider(hwnd, RECT{84, 122, 172, 136}, PID_S_DEWARP, 0, 100, st.p.dewarpStrength);
            PipeDlgMakeSlider(hwnd, RECT{46, 166, 172, 180}, PID_S_BRIGHT, -100, 100, st.p.brightness);
            PipeDlgMakeSlider(hwnd, RECT{46, 180, 172, 194}, PID_S_CONTRAST, -100, 100, st.p.contrast);
            PipeDlgMakeSlider(hwnd, RECT{46, 194, 172, 208}, PID_S_GAMMA, 20, 300, st.p.gamma100);
            PipeDlgMakeSlider(hwnd, RECT{76, 242, 172, 256}, PID_S_DESPECK, 1, 32, st.p.despeckleSize);
            PipeDlgMakeSlider(hwnd, RECT{64, 257, 172, 271}, PID_S_USMAMT, 0, 200, st.p.usmAmount);
            PipeDlgMakeSlider(hwnd, RECT{64, 272, 172, 286}, PID_S_USMRAD, 1, 6, st.p.usmRadius);
            PipeDlgMakeSlider(hwnd, RECT{104, 287, 172, 301}, PID_S_BINWIN, 3, 99, st.p.binWindow);
            PipeDlgMakeSlider(hwnd, RECT{64, 302, 172, 316}, PID_S_BINOFF, -30, 30, st.p.binOffset);
            PipeDlgMakeSlider(hwnd, RECT{64, 317, 172, 331}, PID_S_BINBLK, 11, 51, st.p.binBlock);
            PipeDlgMakeSlider(hwnd, RECT{64, 332, 172, 346}, PID_S_BINC, -30, 30, st.p.binC);
            PipeDlgMakeSlider(hwnd, RECT{84, 380, 172, 394}, PID_S_SPLIT, -100, 100, st.p.splitOffset);
            // 色阶五滑杆（色调组，预览下方；初值取当前编辑通道一组）。
            {
                const LevelsParams& lv = st.p.levels[st.toneChannel];
                PipeDlgMakeSlider(hwnd, RECT{322, 273, 434, 285}, PID_S_LVL_INB, 0, 254, lv.inBlack);
                PipeDlgMakeSlider(hwnd, RECT{322, 286, 434, 298}, PID_S_LVL_INW, 1, 255, lv.inWhite);
                PipeDlgMakeSlider(hwnd, RECT{322, 299, 434, 311}, PID_S_LVL_GAM, 10, 999, lv.gamma100);
                PipeDlgMakeSlider(hwnd, RECT{322, 312, 434, 324}, PID_S_LVL_OUTB, 0, 255, lv.outBlack);
                PipeDlgMakeSlider(hwnd, RECT{322, 325, 434, 337}, PID_S_LVL_OUTW, 0, 255, lv.outWhite);
            }
            // 数值三件套（序号与 kPipeSliders 同序）：行 y 与模板行对齐。
            PipeDlgMakeTrio(hwnd, 0, 49);   // 照度
            PipeDlgMakeTrio(hwnd, 1, 93);   // 裁边边距
            PipeDlgMakeTrio(hwnd, 11, 108); // 墨色加深
            PipeDlgMakeTrio(hwnd, 12, 123); // 曲面展平（v1.4.0 实验）
            PipeDlgMakeTrio(hwnd, 2, 167);  // 亮度
            PipeDlgMakeTrio(hwnd, 3, 181);  // 对比度
            PipeDlgMakeTrio(hwnd, 4, 195);  // 伽马
            PipeDlgMakeTrio(hwnd, 5, 243);  // 去噪点
            PipeDlgMakeTrio(hwnd, 6, 258);  // 锐化强度
            PipeDlgMakeTrio(hwnd, 7, 273);  // 锐化半径
            PipeDlgMakeTrio(hwnd, 8, 288);  // 二值化窗口
            PipeDlgMakeTrio(hwnd, 9, 303);  // 二值化偏移
            PipeDlgMakeTrio(hwnd, 18, 318); // 二值化块大小（OpenCV 法）
            PipeDlgMakeTrio(hwnd, 19, 333); // 二值化 C（OpenCV 法）
            PipeDlgMakeTrio(hwnd, 10, 381); // 分割偏移
            // 色阶三件套（色调组专用 x 基准 442）。
            PipeDlgMakeTrioAt(hwnd, 13, 442, 274); // 输入黑场
            PipeDlgMakeTrioAt(hwnd, 14, 442, 287); // 输入白场
            PipeDlgMakeTrioAt(hwnd, 15, 442, 300); // 伽马
            PipeDlgMakeTrioAt(hwnd, 16, 442, 313); // 输出黑场
            PipeDlgMakeTrioAt(hwnd, 17, 442, 326); // 输出白场
            // 角度微调步进钮（0.10°/步）
            PipeDlgMakeBtn(hwnd, RECT{156, 64, 170, 77}, 2890, L"-");
            PipeDlgMakeBtn(hwnd, RECT{172, 64, 186, 77}, 2891, L"+");
            PipeDlgWriteControls(hwnd);
            ApplyUiFont(hwnd);
            PipeDlgRefreshPreview(hwnd);
            return TRUE;
        }
        case WM_HSCROLL:
            if (lp != 0) PipeDlgChanged(hwnd);
            return TRUE;
        case WM_PIPE_EDIT_COMMIT:
            PipeDlgCommitEdit(hwnd, static_cast<int>(wp));
            return TRUE;
        case WM_COMMAND: {
            int id = LOWORD(wp);
            int code = HIWORD(wp);
            // 数值三件套步进钮（2801..2835，2800+序号*3+1=－ / +2=＋）
            if (code == BN_CLICKED && id >= 2801 && id < 2800 + kPipeSliderCount * 3) {
                int d = id - 2800;
                if (d % 3 != 0) {
                    const PipeSliderCfg& c = kPipeSliders[d / 3];
                    int pos = PipeDlgSliderPos(hwnd, c.slider) + (d % 3 == 2 ? c.step : -c.step);
                    pos = std::clamp(pos, c.vmin, c.vmax);
                    if (c.oddSnap) {
                        pos |= 1;
                        if (pos > c.vmax) pos -= 2;
                    }
                    PipeDlgSetSlider(hwnd, c.slider, pos);
                    PipeDlgChanged(hwnd);
                    return TRUE;
                }
            }
            // 角度微调步进（0.10°/步）：改文本后走既有 EN_CHANGE 通道。
            if (code == BN_CLICKED && (id == 2890 || id == 2891)) {
                std::wstring t = GetDlgEditText(hwnd, 2616);
                double v = _wtof(t.c_str()) + (id == 2891 ? 0.10 : -0.10);
                v = std::clamp(v, -5.0, 5.0);
                wchar_t buf[32];
                swprintf_s(buf, L"%.2f", v);
                SetDlgItemTextW(hwnd, 2616, buf); // 触发 EN_CHANGE -> PipeDlgChanged
                return TRUE;
            }
            switch (id) {
                case 2602: case 2611: case 2614: case 2617: case 2619: case 2621: case 2630:
                case 2632: case 2635: case 2640: case 2642: case 2644: case 2646:
                    if (code == BN_CLICKED) PipeDlgChanged(hwnd);
                    return TRUE;
                case 2616:
                    if (code == EN_CHANGE) PipeDlgChanged(hwnd);
                    return TRUE;
                case PID_C_BG:
                    if (code == CBN_SELCHANGE && !st.syncing) {
                        PipeDlgReadControls(hwnd);
                        PipeDlgRefreshPreview(hwnd);
                    }
                    return TRUE;
                case PID_C_BINMETHOD:
                    if (code == CBN_SELCHANGE && !st.syncing) PipeDlgChanged(hwnd);
                    return TRUE;
                case PID_C_TONECH:
                    // 切通道：先把色阶滑杆现值存回旧通道，再载入新通道
                    // 的一组（ReadControls 只认 st.toneChannel，不读下拉）。
                    if (code == CBN_SELCHANGE && !st.syncing) {
                        PipeDlgReadToneLevels(hwnd);
                        int ch = static_cast<int>(SendMessageW(GetDlgItem(hwnd, PID_C_TONECH),
                                                               CB_GETCURSEL, 0, 0));
                        if (ch >= 0 && ch <= 3) st.toneChannel = ch;
                        PipeDlgWriteToneControls(hwnd);
                        PipeDlgChanged(hwnd);
                    }
                    return TRUE;
                case PID_B_TONERESET:
                    if (code == BN_CLICKED) {
                        st.p.levels[st.toneChannel] = LevelsParams();
                        st.p.curvePts[st.toneChannel].clear();
                        PipeDlgWriteToneControls(hwnd);
                        PipeDlgChanged(hwnd);
                    }
                    return TRUE;
                case PID_B_CURVE:
                    if (code == BN_CLICKED) {
                        PipeDlgReadControls(hwnd); // 先落当前控件值（含当前通道色阶）
                        CurveEditRequest req;
                        req.pts = &st.p.curvePts[st.toneChannel];
                        req.channel = st.toneChannel;
                        PipeDlgComputeHist(req.hist);
                        if (DoCurveEditDialog(hwnd, req)) {
                            PipeDlgWriteToneSummary(hwnd);
                            PipeDlgChanged(hwnd);
                        }
                    }
                    return TRUE;
                case PID_C_PRESET:
                    if (code == CBN_SELCHANGE && !st.syncing) {
                        int idx = static_cast<int>(SendMessageW(GetDlgItem(hwnd, PID_C_PRESET),
                                                                CB_GETCURSEL, 0, 0));
                        if (idx == 1) st.p = PipePresetPhoto();
                        else if (idx == 2) st.p = PipePresetPrint();
                        else if (idx == 3) st.p = PipePresetText();
                        if (idx >= 1) {
                            PipeDlgWriteControls(hwnd);
                            PipeDlgRefreshPreview(hwnd);
                        }
                    }
                    return TRUE;
                case 2601: // 存为缺省
                    PipeDlgReadControls(hwnd);
                    PersistWarn(SavePipeDefault(g_iniPath, st.p.Signature()));
                    MsgBox(hwnd, L"已存为缺省预设（新书无按书预设时套用）", kAppTitle,
                                MB_ICONINFORMATION);
                    return TRUE;
                case 2651: st.disp = 0; PipeDlgRefreshPreview(hwnd); return TRUE;
                case 2652:
                    st.disp = std::max(0, st.disp - 1);
                    PipeDlgRefreshPreview(hwnd);
                    return TRUE;
                case 2653:
                    st.disp = std::min(std::max(0, DispCount() - 1), st.disp + 1);
                    PipeDlgRefreshPreview(hwnd);
                    return TRUE;
                case 2654:
                    st.disp = std::max(0, DispCount() - 1);
                    PipeDlgRefreshPreview(hwnd);
                    return TRUE;
                case IDOK: {
                    PipeDlgReadControls(hwnd);
                    g_pipe = st.p;
                    g_pipeOn = st.on;
                    g_set.pipeOn = st.on;
                    g_set.alphaBg = st.alphaBg;
                    PersistWarn(SaveSettings(g_iniPath, g_set));
                    if (g_book) PersistWarn(SavePipePresetForBook(g_iniPath, g_bookPath, g_pipe.Signature()));
                    PipeDlgCleanupPreview(hwnd);
                    EndDialog(hwnd, IDOK);
                    return TRUE;
                }
                case IDCANCEL:
                    PipeDlgCleanupPreview(hwnd);
                    EndDialog(hwnd, 0);
                    return TRUE;
                default:
                    break;
            }
            break;
        }
    }
    return FALSE;
}

void DoPipeDialog() {
    if (!g_book) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    g_pipeDlg.p = g_pipe;
    g_pipeDlg.on = g_pipeOn;
    g_pipeDlg.alphaBg = g_set.alphaBg;
    g_pipeDlg.disp = g_cur >= 0 ? g_cur : 0;
    g_pipeDlg.preview = nullptr;
    TemplateBuilder t;
    // v1.6.1 分支：对话框 387->434 高——色调组（色阶＋曲线）置于预览
    // 下方右侧（预览高 321->236），清理组加二值化方法行与块大小/C 两
    // 行（组高 +30），结构组随之下移 36。cdit 须与 t.Item 数一致（51）。
    BeginDlgTemplate(t, L"图像处理", 548, 434, 51);
    // 左：预设行
    t.Item(WS_CHILD | WS_VISIBLE, 8, 8, 34, 10, 2690, 0x0082, L"预设：");
    t.Item(WS_CHILD | WS_VISIBLE, 146, 5, 64, 14, 2601, 0x0080, L"存为缺省");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 8, 22, 150, 12, 2602, 0x0080, L"启用图像处理");
    // 左：处理组（v1.3.0 加墨色加深行；v1.4.0 加曲面展平行，组高 +15，
    // 以下各组整体下移 15；值标签全改数值三件套，代码创建）
    t.Item(WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 8, 38, 252, 111, 2691, 0x0080, L"处理");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 16, 49, 64, 12, 2611, 0x0080, L"照度修正");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 16, 64, 64, 12, 2614, 0x0080, L"自动纠斜");
    t.Item(WS_CHILD | WS_VISIBLE, 84, 65, 22, 10, 2692, 0x0082, L"微调");
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 108, 64, 34, 13, 2616, 0x0081, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 144, 65, 10, 10, 2693, 0x0082, L"°");
    t.Item(WS_CHILD | WS_VISIBLE, 16, 79, 194, 10, 2680, 0x0082, L"测角 —");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 16, 93, 64, 12, 2617, 0x0080, L"自动裁边");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 16, 108, 64, 12, 2619, 0x0080, L"墨色加深");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 16, 123, 64, 12, 2621, 0x0080, L"曲面展平");
    // 左：画质组
    t.Item(WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 8, 155, 252, 70, 2695, 0x0080, L"画质");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 16, 209, 120, 12, 2644, 0x0080, L"CLAHE 局部对比");
    t.Item(WS_CHILD | WS_VISIBLE, 16, 167, 26, 10, 2696, 0x0082, L"亮度");
    t.Item(WS_CHILD | WS_VISIBLE, 16, 181, 32, 10, 2697, 0x0082, L"对比度");
    t.Item(WS_CHILD | WS_VISIBLE, 16, 195, 26, 10, 2698, 0x0082, L"伽马");
    // 左：清理组（锐化/二值化拆双行，半径/偏移各占一行配三件套；
    // v1.6.1 分支加方法下拉行（与二值化勾选同行）与块大小/C 两行）
    t.Item(WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 8, 231, 252, 136, 2699, 0x0080, L"清理");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 16, 348, 64, 12, 2646, 0x0080, L"去网纹");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 16, 243, 56, 12, 2630, 0x0080, L"去噪点");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 16, 258, 44, 12, 2632, 0x0080, L"锐化");
    t.Item(WS_CHILD | WS_VISIBLE, 16, 273, 44, 10, 2694, 0x0082, L"半径");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 16, 288, 84, 12, 2635, 0x0080, L"自适应二值化");
    t.Item(WS_CHILD | WS_VISIBLE, 106, 289, 22, 10, 2628, 0x0082, L"方法");
    t.Item(WS_CHILD | WS_VISIBLE, 16, 303, 44, 10, 2687, 0x0082, L"偏移");
    t.Item(WS_CHILD | WS_VISIBLE, 16, 318, 36, 10, 2629, 0x0082, L"块大小");
    t.Item(WS_CHILD | WS_VISIBLE, 16, 333, 20, 10, 2631, 0x0082, L"C");
    // 左：结构组（v1.6.1 分支随清理组增高下移 36）
    t.Item(WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 8, 377, 252, 40, 2685, 0x0080, L"结构");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 16, 387, 64, 12, 2640, 0x0080, L"双页分割");
    t.Item(WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 16, 403, 64, 12, 2642, 0x0080, L"强制透明");
    t.Item(WS_CHILD | WS_VISIBLE, 84, 404, 24, 10, 2686, 0x0082, L"底色");
    // 右：预览与导航（预览高 321->236，下方让给色调组）
    t.Item(WS_CHILD | WS_VISIBLE | WS_BORDER | SS_BITMAP, 268, 6, 272, 236, 2650, 0x0082, L"");
    // 右下：色调组（v1.6.1 分支新增：通道下拉＋色阶五滑杆＋曲线行；
    // 滑杆/三件套/下拉由代码创建，模板只放组框、标签与两个按钮）
    t.Item(WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 268, 248, 272, 128, 2689, 0x0080, L"色调");
    t.Item(WS_CHILD | WS_VISIBLE, 276, 260, 24, 10, 2647, 0x0082, L"通道");
    t.Item(WS_CHILD | WS_VISIBLE, 446, 257, 86, 13, PID_B_TONERESET, 0x0080, L"重置本通道");
    t.Item(WS_CHILD | WS_VISIBLE, 276, 275, 44, 10, 2622, 0x0082, L"输入黑场");
    t.Item(WS_CHILD | WS_VISIBLE, 276, 288, 44, 10, 2623, 0x0082, L"输入白场");
    t.Item(WS_CHILD | WS_VISIBLE, 276, 301, 44, 10, 2624, 0x0082, L"伽马");
    t.Item(WS_CHILD | WS_VISIBLE, 276, 314, 44, 10, 2625, 0x0082, L"输出黑场");
    t.Item(WS_CHILD | WS_VISIBLE, 276, 327, 44, 10, 2626, 0x0082, L"输出白场");
    t.Item(WS_CHILD | WS_VISIBLE, 276, 340, 24, 10, 2627, 0x0082, L"曲线");
    t.Item(WS_CHILD | WS_VISIBLE, 302, 337, 84, 13, PID_B_CURVE, 0x0080, L"编辑曲线…");
    t.Item(WS_CHILD | WS_VISIBLE, 392, 340, 140, 10, PID_T_CURVESUM, 0x0082, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 268, 382, 34, 14, 2651, 0x0080, L"|<");
    t.Item(WS_CHILD | WS_VISIBLE, 306, 382, 52, 14, 2652, 0x0080, L"上一页");
    t.Item(WS_CHILD | WS_VISIBLE, 362, 382, 52, 14, 2653, 0x0080, L"下一页");
    t.Item(WS_CHILD | WS_VISIBLE, 418, 382, 34, 14, 2654, 0x0080, L">|");
    t.Item(WS_CHILD | WS_VISIBLE, 456, 384, 84, 10, 2681, 0x0082, L"");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 394, 410, 70, 16, IDOK, 0x0080, L"确定");
    t.Item(WS_CHILD | WS_VISIBLE, 470, 410, 70, 16, IDCANCEL, 0x0080, L"取消");
    INT_PTR r = DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                        g_main, PipeDlgProc, 0);
    if (r == IDOK) OnPipeParamsChanged();
}

// ---------- 曲线编辑器（v1.6.1 分支新增） ----------
// 交互定版：左键点空白处加锚点并立即拖拽；拖锚点改形（内点 x 夹在
// 相邻锚点之间，端点 x 锁定 0/255、仅 y 可动）；双击或右击锚点删除
// （端点不可删）；Delete 键删选中内点；「重置为对角线」清空回恒等。
// 绘制：直方图底图（当前预览页原始灰度，平方根标尺）＋对角参考线＋
// 由 BuildCurveLut 逐点连成的实际 LUT 曲线（所见即所得）。
struct CurveEditSession {
    std::vector<CurvePoint> work;
    uint32_t hist[256] = {0};
    int sel = -1;
    int drag = -1;
    HWND ctl = nullptr;
    HWND dlg = nullptr;
};
CurveEditSession g_curveEdit;
CurveEditRequest* g_curveEditReq = nullptr;

void CurveEditPlotRect(HWND ctl, RECT& rc) {
    GetClientRect(ctl, &rc);
    rc.left += 8;
    rc.top += 8;
    rc.right -= 8;
    rc.bottom -= 8;
    if (rc.right <= rc.left) rc.right = rc.left + 1;
    if (rc.bottom <= rc.top) rc.bottom = rc.top + 1;
}
int CurveEditValToX(const RECT& rc, int v) { return rc.left + v * (rc.right - rc.left - 1) / 255; }
int CurveEditValToY(const RECT& rc, int v) { return rc.bottom - 1 - v * (rc.bottom - rc.top - 1) / 255; }
int CurveEditXToVal(const RECT& rc, int px) {
    int w = static_cast<int>(rc.right - rc.left - 1);
    int v = (px - static_cast<int>(rc.left)) * 255 / std::max(1, w);
    return std::clamp(v, 0, 255);
}
int CurveEditYToVal(const RECT& rc, int py) {
    int h = static_cast<int>(rc.bottom - rc.top - 1);
    int v = (static_cast<int>(rc.bottom) - 1 - py) * 255 / std::max(1, h);
    return std::clamp(v, 0, 255);
}
void CurveEditUpdateReadout() {
    auto& s = g_curveEdit;
    wchar_t buf[96];
    if (s.sel >= 0 && s.sel < static_cast<int>(s.work.size())) {
        const auto& pt = s.work[static_cast<size_t>(s.sel)];
        swprintf_s(buf, L"锚点：输入 %d → 输出 %d（共 %d 点）", pt.x, pt.y,
                   static_cast<int>(s.work.size()));
    } else {
        swprintf_s(buf, L"共 %d 个锚点", static_cast<int>(s.work.size()));
    }
    if (s.dlg) SetDlgItemTextW(s.dlg, 2702, buf);
}
int CurveEditHitTest(HWND ctl, int px, int py) {
    RECT rc;
    CurveEditPlotRect(ctl, rc);
    auto& s = g_curveEdit;
    for (int i = 0; i < static_cast<int>(s.work.size()); ++i) {
        int ax = CurveEditValToX(rc, s.work[static_cast<size_t>(i)].x);
        int ay = CurveEditValToY(rc, s.work[static_cast<size_t>(i)].y);
        if (std::abs(px - ax) <= 7 && std::abs(py - ay) <= 7) return i;
    }
    return -1;
}
void CurveEditDeleteAt(HWND ctl, int idx) {
    auto& s = g_curveEdit;
    int n = static_cast<int>(s.work.size());
    if (idx <= 0 || idx >= n - 1) return; // 端点不可删
    s.work.erase(s.work.begin() + idx);
    s.sel = -1;
    s.drag = -1;
    CurveEditUpdateReadout();
    InvalidateRect(ctl, nullptr, FALSE);
}

LRESULT CALLBACK CurveEditProc(HWND ctl, UINT msg, WPARAM wp, LPARAM lp) {
    auto& s = g_curveEdit;
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(ctl, &ps);
            RECT crc;
            GetClientRect(ctl, &crc);
            HDC mdc = CreateCompatibleDC(dc);
            HBITMAP bmp = CreateCompatibleBitmap(dc, crc.right, crc.bottom);
            HGDIOBJ ob = SelectObject(mdc, bmp);
            FillRect(mdc, &crc, reinterpret_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
            RECT rc;
            CurveEditPlotRect(ctl, rc);
            // 直方图底图（平方根标尺，浅蓝灰）
            uint32_t hmax = 1;
            for (uint32_t v : s.hist) hmax = std::max(hmax, v);
            HBRUSH hbr = CreateSolidBrush(RGB(203, 213, 225));
            for (int i = 0; i < 256; ++i) {
                if (!s.hist[i]) continue;
                int bh = static_cast<int>(std::sqrt(static_cast<double>(s.hist[i]) / hmax) *
                                          (rc.bottom - rc.top - 1));
                if (bh <= 0) continue;
                RECT bar{CurveEditValToX(rc, i), rc.bottom - bh, CurveEditValToX(rc, i) + 1,
                         rc.bottom};
                FillRect(mdc, &bar, hbr);
            }
            DeleteObject(hbr);
            // 网格（四分线）与边框
            HPEN grid = CreatePen(PS_SOLID, 1, RGB(232, 232, 232));
            HGDIOBJ op = SelectObject(mdc, grid);
            for (int v : {64, 128, 192}) {
                MoveToEx(mdc, CurveEditValToX(rc, v), rc.top, nullptr);
                LineTo(mdc, CurveEditValToX(rc, v), rc.bottom);
                MoveToEx(mdc, rc.left, CurveEditValToY(rc, v), nullptr);
                LineTo(mdc, rc.right, CurveEditValToY(rc, v));
            }
            SelectObject(mdc, op);
            DeleteObject(grid);
            HPEN diag = CreatePen(PS_DASH, 1, RGB(178, 178, 178));
            op = SelectObject(mdc, diag);
            MoveToEx(mdc, CurveEditValToX(rc, 0), CurveEditValToY(rc, 0), nullptr);
            LineTo(mdc, CurveEditValToX(rc, 255), CurveEditValToY(rc, 255));
            SelectObject(mdc, op);
            DeleteObject(diag);
            // 实际 LUT 曲线（深蓝实线，逐 x 连点）
            uint8_t lut[256];
            BuildCurveLut(s.work, lut);
            HPEN curve = CreatePen(PS_SOLID, 2, RGB(30, 64, 175));
            op = SelectObject(mdc, curve);
            MoveToEx(mdc, CurveEditValToX(rc, 0), CurveEditValToY(rc, lut[0]), nullptr);
            for (int i = 1; i < 256; ++i)
                LineTo(mdc, CurveEditValToX(rc, i), CurveEditValToY(rc, lut[i]));
            SelectObject(mdc, op);
            DeleteObject(curve);
            HPEN frame = CreatePen(PS_SOLID, 1, RGB(160, 160, 160));
            op = SelectObject(mdc, frame);
            HGDIOBJ obr = SelectObject(mdc, GetStockObject(NULL_BRUSH));
            Rectangle(mdc, rc.left, rc.top, rc.right, rc.bottom);
            SelectObject(mdc, obr);
            SelectObject(mdc, op);
            DeleteObject(frame);
            // 锚点（方块；选中为红色实心）
            for (int i = 0; i < static_cast<int>(s.work.size()); ++i) {
                int ax = CurveEditValToX(rc, s.work[static_cast<size_t>(i)].x);
                int ay = CurveEditValToY(rc, s.work[static_cast<size_t>(i)].y);
                RECT box{ax - 3, ay - 3, ax + 4, ay + 4};
                HBRUSH ab = CreateSolidBrush(i == s.sel ? RGB(220, 38, 38) : RGB(255, 255, 255));
                FillRect(mdc, &box, ab);
                DeleteObject(ab);
                HPEN ap = CreatePen(PS_SOLID, 1, RGB(60, 60, 60));
                op = SelectObject(mdc, ap);
                obr = SelectObject(mdc, GetStockObject(NULL_BRUSH));
                Rectangle(mdc, box.left, box.top, box.right, box.bottom);
                SelectObject(mdc, obr);
                SelectObject(mdc, op);
                DeleteObject(ap);
            }
            BitBlt(dc, 0, 0, crc.right, crc.bottom, mdc, 0, 0, SRCCOPY);
            SelectObject(mdc, ob);
            DeleteObject(bmp);
            DeleteDC(mdc);
            EndPaint(ctl, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_LBUTTONDOWN: {
            SetFocus(ctl);
            int px = GET_X_LPARAM(lp), py = GET_Y_LPARAM(lp);
            RECT rc;
            CurveEditPlotRect(ctl, rc);
            int hit = CurveEditHitTest(ctl, px, py);
            if (hit >= 0) {
                s.sel = s.drag = hit;
            } else {
                int vx = CurveEditXToVal(rc, px), vy = CurveEditYToVal(rc, py);
                vx = std::clamp(vx, 1, 254);
                int idx = -1;
                for (int i = 0; i < static_cast<int>(s.work.size()); ++i) {
                    if (s.work[static_cast<size_t>(i)].x == vx) { idx = i; break; }
                    if (s.work[static_cast<size_t>(i)].x > vx) {
                        CurvePoint np;
                        np.x = static_cast<uint8_t>(vx);
                        np.y = static_cast<uint8_t>(vy);
                        s.work.insert(s.work.begin() + i, np);
                        idx = i;
                        break;
                    }
                }
                if (idx < 0) { // vx 大于所有内点 x（仅可能落在末端点前）
                    CurvePoint np;
                    np.x = static_cast<uint8_t>(vx);
                    np.y = static_cast<uint8_t>(vy);
                    s.work.insert(s.work.end() - 1, np);
                    idx = static_cast<int>(s.work.size()) - 2;
                }
                s.sel = s.drag = idx;
            }
            SetCapture(ctl);
            CurveEditUpdateReadout();
            InvalidateRect(ctl, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (s.drag < 0 || s.work.empty()) return 0;
            int px = GET_X_LPARAM(lp), py = GET_Y_LPARAM(lp);
            RECT rc;
            CurveEditPlotRect(ctl, rc);
            int n = static_cast<int>(s.work.size());
            int i = s.drag;
            int vy = CurveEditYToVal(rc, py);
            s.work[static_cast<size_t>(i)].y = static_cast<uint8_t>(vy);
            if (i > 0 && i < n - 1) {
                int lo = s.work[static_cast<size_t>(i - 1)].x + 1;
                int hi = s.work[static_cast<size_t>(i + 1)].x - 1;
                int vx = std::clamp(CurveEditXToVal(rc, px), lo, hi);
                s.work[static_cast<size_t>(i)].x = static_cast<uint8_t>(vx);
            }
            CurveEditUpdateReadout();
            InvalidateRect(ctl, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONUP:
            if (s.drag >= 0) {
                s.drag = -1;
                ReleaseCapture();
            }
            return 0;
        case WM_LBUTTONDBLCLK: {
            int hit = CurveEditHitTest(ctl, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (hit >= 0) CurveEditDeleteAt(ctl, hit);
            return 0;
        }
        case WM_RBUTTONDOWN: {
            int hit = CurveEditHitTest(ctl, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (hit >= 0) CurveEditDeleteAt(ctl, hit);
            return 0;
        }
        case WM_KEYDOWN:
            if (wp == VK_DELETE && s.sel >= 0) CurveEditDeleteAt(ctl, s.sel);
            return 0;
    }
    return DefWindowProcW(ctl, msg, wp, lp);
}

INT_PTR CALLBACK CurveEditDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto& s = g_curveEdit;
    switch (msg) {
        case WM_INITDIALOG: {
            CenterDialog(hwnd); // 弹窗居中通则
            ApplyUiFont(hwnd);
            CurveEditRequest* req = g_curveEditReq;
            s.work = NormalizeCurvePoints(*req->pts);
            std::memcpy(s.hist, req->hist, sizeof(s.hist));
            s.sel = -1;
            s.drag = -1;
            s.dlg = hwnd;
            static const wchar_t* chNames[4] = {L"亮度", L"R", L"G", L"B"};
            wchar_t buf[48];
            swprintf_s(buf, L"通道：%s", chNames[std::clamp(req->channel, 0, 3)]);
            SetDlgItemTextW(hwnd, 2703, buf);
            RECT rc{10, 8, 250, 198};
            MapDialogRect(hwnd, &rc);
            s.ctl = CreateWindowExW(0, L"FolioZCurveEdit", nullptr,
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP, rc.left, rc.top,
                                    rc.right - rc.left, rc.bottom - rc.top, hwnd,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(2700)), g_inst,
                                    nullptr);
            CurveEditUpdateReadout();
            ApplyUiFont(hwnd);
            return TRUE;
        }
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case 2704: // 重置为对角线
                    s.work = NormalizeCurvePoints({});
                    s.sel = -1;
                    s.drag = -1;
                    CurveEditUpdateReadout();
                    if (s.ctl) InvalidateRect(s.ctl, nullptr, FALSE);
                    return TRUE;
                case IDOK: {
                    CurveEditRequest* req = g_curveEditReq;
                    if (CurveIsIdentity(s.work)) req->pts->clear();
                    else *req->pts = s.work;
                    EndDialog(hwnd, IDOK);
                    return TRUE;
                }
                case IDCANCEL:
                    EndDialog(hwnd, IDCANCEL);
                    return TRUE;
            }
            return FALSE;
    }
    return FALSE;
}

bool DoCurveEditDialog(HWND parent, CurveEditRequest& req) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = CurveEditProc;
        wc.hInstance = g_inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
        wc.lpszClassName = L"FolioZCurveEdit";
        RegisterClassW(&wc);
        registered = true;
    }
    g_curveEditReq = &req;
    TemplateBuilder t;
    BeginDlgTemplate(t, L"曲线", 260, 268, 6);
    t.Item(WS_CHILD | WS_VISIBLE, 10, 202, 120, 10, 2703, 0x0082, L"通道");
    t.Item(WS_CHILD | WS_VISIBLE, 10, 216, 240, 10, 2701, 0x0082,
           L"单击添加锚点，拖动调整；双击或右击锚点删除（端点不可删）");
    t.Item(WS_CHILD | WS_VISIBLE, 10, 230, 150, 10, 2702, 0x0082, L"");
    t.Item(WS_CHILD | WS_VISIBLE, 170, 228, 80, 13, 2704, 0x0080, L"重置为对角线");
    t.Item(WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 130, 246, 60, 16, IDOK, 0x0080, L"确定");
    t.Item(WS_CHILD | WS_VISIBLE, 196, 246, 60, 16, IDCANCEL, 0x0080, L"取消");
    INT_PTR r = DialogBoxIndirectParamW(g_inst, reinterpret_cast<const DLGTEMPLATE*>(t.b.data()),
                                        parent, CurveEditDlgProc, 0);
    g_curveEditReq = nullptr;
    return r == IDOK;
}

// ---------- 菜单 ----------
void AddGreyed(HMENU menu, const wchar_t* text) {
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, text);
}

HMENU BuildMenu() {
    HMENU bar = CreateMenu();
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_OPEN, L"打开(&O)\tCtrl+O");
    AppendMenuW(m, MF_STRING, IDM_OPENFOLDER, L"打开 PDG 文件夹(&D)\tCtrl+D");
    AppendMenuW(m, MF_STRING, IDM_CLOSE, L"关闭(&C)\tCtrl+W");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_SAVEPAGE, L"另存当前页为\tCtrl+S");
    AddGreyed(m, L"复制当前文件到\tCtrl+E");
    AppendMenuW(m, MF_STRING, IDM_PRINT, L"打印\tCtrl+P");
    AddGreyed(m, L"属性\tCtrl+R");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_SETTINGS, L"设置");
    AddGreyed(m, L"自定义快捷键");
    AppendMenuW(m, MF_STRING, IDM_PASSWORDS, L"密码表（Zip 文件密码）");
    g_mruMenu = CreatePopupMenu();
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(g_mruMenu), L"最近图书");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"退出(&X)\tCtrl+Q");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(m), L"文件(&F)");

    m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_VIEW_TOOLBAR, L"工具栏");
    AppendMenuW(m, MF_STRING, IDM_VIEW_STATUS, L"状态栏");
    AppendMenuW(m, MF_STRING, IDM_VIEW_PANEL, L"左侧面板");
    AppendMenuW(m, MF_STRING, IDM_FULLSCREEN, L"全屏\tF11");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    HMENU iconMenu = CreatePopupMenu();
    AppendMenuW(iconMenu, MF_STRING, IDM_ICON_LARGE, L"大（32×32）");
    AppendMenuW(iconMenu, MF_STRING, IDM_ICON_MED, L"中（24×24）");
    AppendMenuW(iconMenu, MF_STRING, IDM_ICON_SMALL, L"小（16×16）");
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(iconMenu), L"工具栏图标大小");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(m), L"查看(&V)");

    m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_FITPAGE, L"适合页面\tCtrl+0");
    AppendMenuW(m, MF_STRING, IDM_FITWIDTH, L"适合宽度\tCtrl+2");
    AppendMenuW(m, MF_STRING, IDM_FITHEIGHT, L"适合高度\tCtrl+3");
    AppendMenuW(m, MF_STRING, IDM_ACTUAL, L"实际大小\tCtrl+4");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_ZOOMCUSTOM, L"缩放…\tCtrl+M");
    AppendMenuW(m, MF_STRING, IDM_ZOOMIN, L"放大");
    AppendMenuW(m, MF_STRING, IDM_ZOOMOUT, L"缩小");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(m), L"页面(&P)");

    m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_FIRST, L"第一页\tHome");
    AppendMenuW(m, MF_STRING, IDM_PREV, L"上一页\tPgUp");
    AppendMenuW(m, MF_STRING, IDM_NEXT, L"下一页\tPgDn");
    AppendMenuW(m, MF_STRING, IDM_LAST, L"最末页\tEnd");
    AppendMenuW(m, MF_STRING, IDM_GOTO, L"指定页\tCtrl+G");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(m), L"跳至(&G)");

    m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_ROT_LEFT, L"左旋 90°");
    AppendMenuW(m, MF_STRING, IDM_ROT_RIGHT, L"右旋 90°");
    AppendMenuW(m, MF_STRING, IDM_ROT_180, L"旋转 180°");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(m), L"旋转(&R)");

    m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_DISP_SINGLE, L"单页显示");
    AppendMenuW(m, MF_STRING, IDM_DISP_DUAL, L"双页并排");
    AppendMenuW(m, MF_STRING, IDM_DISP_CONT, L"连续显示");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_DISP_FIRSTALONE, L"第一页单独显示");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_FLIP_LTR, L"左起翻页");
    AppendMenuW(m, MF_STRING, IDM_FLIP_RTL, L"右起翻页");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(m), L"显示(&S)");

    m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_EXPANDALL, L"展开全部目录项");
    AppendMenuW(m, MF_STRING, IDM_COLLAPSEALL, L"折叠全部目录项");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(m), L"目录(&T)");

    m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_HEALTH, L"包体检与修复");
    AppendMenuW(m, MF_STRING, IDM_EDITTOC, L"编辑目录");
    AppendMenuW(m, MF_STRING, IDM_NET_TOC, L"从网络获取书签…");
    AppendMenuW(m, MF_STRING, IDM_EDITINFO, L"编辑 BookInfo.dat");
    AppendMenuW(m, MF_STRING, IDM_EXPORTPDF, L"转 PDF");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_PIPE_DLG, L"图像处理…");
    AppendMenuW(m, MF_STRING, IDM_PIPE_TOGGLE, L"启用图像处理");
    AppendMenuW(m, MF_STRING, IDM_EXPORTIMG, L"批量导出图片…");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    g_ocrMenu = CreatePopupMenu();
    AppendMenuW(g_ocrMenu, MF_STRING, IDM_OCR_PAGE, L"本页 OCR");
    AppendMenuW(g_ocrMenu, MF_STRING, IDM_OCR_REGION, L"框选 OCR…");
    AppendMenuW(g_ocrMenu, MF_STRING, IDM_OCR_BATCH, L"整本 OCR…");
    AppendMenuW(g_ocrMenu, MF_STRING, IDM_OCR_TOCGEN, L"由目录页生成目录…");
    AppendMenuW(g_ocrMenu, MF_STRING, IDM_OCR_IGNORE, L"忽略区域…");
    AppendMenuW(g_ocrMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(g_ocrMenu, MF_STRING | MF_GRAYED, IDM_OCR_STATUS, L"当前引擎：正在检测…");
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(g_ocrMenu), L"OCR");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(m), L"工具(&L)");

    m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_BM_ADD, L"加入书签");
    AppendMenuW(m, MF_STRING, IDM_BM_MANAGE, L"整理书签");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(m), L"书签(&B)");

    m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_ABOUT, L"关于");
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(m), L"帮助(&H)");
    return bar;
}

// 菜单勾选状态与当前状态同步（每次菜单弹出前调用）。
void SyncMenuState(HMENU bar) {
    if (!bar) return;
    auto chk = [&](UINT id, bool on) {
        CheckMenuItem(bar, id, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED));
    };
    chk(IDM_VIEW_TOOLBAR, g_set.showToolbar);
    chk(IDM_VIEW_STATUS, g_set.showStatus);
    chk(IDM_VIEW_PANEL, g_set.showPanel);
    chk(IDM_FULLSCREEN, g_fullscreen);
    CheckMenuRadioItem(bar, IDM_ICON_SMALL, IDM_ICON_LARGE,
                       g_set.toolbarIconSize == 16 ? IDM_ICON_SMALL
                       : g_set.toolbarIconSize == 32 ? IDM_ICON_LARGE : IDM_ICON_MED,
                       MF_BYCOMMAND);
    chk(IDM_FITPAGE, g_zoom == ZoomMode::FitPage);
    chk(IDM_FITWIDTH, g_zoom == ZoomMode::FitWidth);
    chk(IDM_FITHEIGHT, g_zoom == ZoomMode::FitHeight);
    chk(IDM_ACTUAL, g_zoom == ZoomMode::Actual);
    chk(IDM_ZOOMCUSTOM, g_zoom == ZoomMode::Custom);
    chk(IDM_DISP_SINGLE, !DualLayout());
    chk(IDM_DISP_DUAL, DualLayout());
    chk(IDM_DISP_CONT, ContScroll());
    chk(IDM_DISP_FIRSTALONE, g_firstAlone);
    chk(IDM_FLIP_LTR, !g_flipRTL);
    chk(IDM_FLIP_RTL, g_flipRTL);
    chk(IDM_PIPE_TOGGLE, g_pipeOn);
    // 从网络获取书签：无书或单文件来源（无 BookContents.dat 可写）时置灰。
    EnableMenuItem(bar, IDM_NET_TOC,
                   MF_BYCOMMAND | (BookHasWritableContents() ? MF_ENABLED : MF_GRAYED));
    if (g_ocrMenu) {
        // OCR 引擎状态行：灰字不可点，文本单源于 RefreshOcrStatus 的汇总。
        ModifyMenuW(g_ocrMenu, IDM_OCR_STATUS, MF_BYCOMMAND | MF_STRING | MF_GRAYED,
                    IDM_OCR_STATUS,
                    g_ocrStatusReady ? g_ocrStatus.statusLine.c_str() : L"当前引擎：正在检测…");
    }
}

// ---------- 主窗口布局 ----------
void LayoutMain() {
    if (!g_main) return;
    RECT cr;
    GetClientRect(g_main, &cr);
    int W = cr.right - cr.left, H = cr.bottom - cr.top;
    bool fsHide = g_fullscreen && !g_fsToolbarShown; // 全屏时工具栏/状态栏/面板全藏
    int tbH = 0;
    if (g_toolbar) {
        if (g_set.showToolbar && !fsHide) {
            ShowWindow(g_toolbar, SW_SHOW);
            SendMessageW(g_toolbar, TB_AUTOSIZE, 0, 0);
            RECT tr;
            GetWindowRect(g_toolbar, &tr);
            tbH = tr.bottom - tr.top;
            MoveWindow(g_toolbar, 0, 0, W, tbH, TRUE);
            PositionToolbarRightControls();
            PositionZoomCombo();
        } else {
            ShowWindow(g_toolbar, SW_HIDE);
        }
    }
    int stH = 0;
    if (g_status) {
        ShowWindow(g_status, (g_set.showStatus && !g_fullscreen) ? SW_SHOW : SW_HIDE);
        if (g_set.showStatus && !g_fullscreen) {
            SendMessageW(g_status, WM_SIZE, 0, 0);
            RECT sr;
            GetWindowRect(g_status, &sr);
            stH = sr.bottom - sr.top;
            SetStatusParts(); // 第 3 栏（图片读数）随宽度贴右
        }
    }
    int barH = 0;
    if (g_bookBar) {
        bool showBar = !g_bookTabs.empty() && !g_fullscreen; // 全屏时与状态栏一同隐藏
        ShowWindow(g_bookBar, showBar ? SW_SHOW : SW_HIDE);
        if (showBar) barH = BookBarH();
    }
    int bodyY = tbH;
    int bodyH = std::max(0, H - tbH - stH - barH);
    if (g_bookBar && barH > 0)
        MoveWindow(g_bookBar, 0, tbH + bodyH, W, barH, TRUE);
    int pw = (g_set.showPanel && !g_fullscreen) ? Scale(kPanelWidth) : 0;
    if (g_tabs) {
        ShowWindow(g_tabs, pw > 0 ? SW_SHOW : SW_HIDE);
        MoveWindow(g_tabs, 0, bodyY, pw, bodyH, TRUE);
        RECT pr{0, bodyY, pw, bodyY + bodyH};
        TabCtrl_AdjustRect(g_tabs, FALSE, &pr);
        int iw = std::max(0, static_cast<int>(pr.right - pr.left) - 2);
        int ih = std::max(0, static_cast<int>(pr.bottom - pr.top) - 2);
        MoveWindow(g_tree, pr.left + 1, pr.top + 1, iw, ih, TRUE);
        MoveWindow(g_thumbs, pr.left + 1, pr.top + 1, iw, ih, TRUE);
        MoveWindow(g_bmList, pr.left + 1, pr.top + 1, iw, ih, TRUE);
        TreeApplyWrapIfNeeded(); // 面板宽/树字体变了才重算目录折行
    }
    if (g_view) MoveWindow(g_view, pw, bodyY, std::max(0, W - pw), bodyH, TRUE);
}

// ---------- 框选（视图拖拽选区，OCR 与忽略区域共用） ----------
// 模式由工具菜单「框选 OCR」或「忽略区域」进入：视图内拖出矩形（XOR
// 橡皮筋），抬起时以拖起手点命中的显示页为目标页，选区按该页屏幕矩
// 形钳制并换算成分数坐标。OCR 用途走全分辨率渲染 + 裁剪 + 识别公共
// 流程；忽略区域用途把选区经同一渲染的 xform 映回源页千分比坐标、
// 追加到本书的忽略区域表并持久化。Esc（经主窗口加速键 IDM_FSEXIT
// 转交）或右键取消。
bool g_ocrRegionMode = false;
bool g_regionForIgnore = false; // 本次框选的用途：false=OCR true=忽略区域
bool g_ocrDrag = false;
POINT g_ocrDragA{0, 0}, g_ocrDragB{0, 0};

void DrawOcrDragBand(HWND hwnd) {
    HDC dc = GetDC(hwnd);
    if (!dc) return;
    int oldMode = SetROP2(dc, R2_NOTXORPEN);
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(0, 120, 215));
    HGDIOBJ oldPen = SelectObject(dc, pen);
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, g_ocrDragA.x, g_ocrDragA.y, g_ocrDragB.x, g_ocrDragB.y);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
    DeleteObject(pen);
    SetROP2(dc, oldMode);
    ReleaseDC(hwnd, dc);
}

void CancelOcrRegionMode() {
    if (g_ocrDrag && g_view) {
        DrawOcrDragBand(g_view);
        ReleaseCapture();
    }
    g_ocrDrag = false;
    g_ocrRegionMode = false;
    UpdateStatus();
}

void StartOcrRegionMode() {
    if (!g_book || g_cur < 0) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    RefreshOcrStatus();
    g_regionForIgnore = false;
    g_ocrRegionMode = true;
    g_ocrDrag = false;
    if (g_status)
        SendMessageW(g_status, SB_SETTEXTW, 0,
                     reinterpret_cast<LPARAM>(L"框选 OCR：在页面上拖动选择区域（Esc 或右键取消）"));
    if (g_view) SetFocus(g_view);
}

// 忽略区域框选：在当前页拖出矩形即追加一条本书忽略区域。
void StartIgnoreRegionMode() {
    if (!g_book || g_cur < 0) {
        MsgBox(g_main, L"请先打开一本书", kAppTitle, MB_ICONINFORMATION);
        return;
    }
    g_regionForIgnore = true;
    g_ocrRegionMode = true;
    g_ocrDrag = false;
    if (g_status)
        SendMessageW(g_status, SB_SETTEXTW, 0,
                     reinterpret_cast<LPARAM>(L"忽略区域：在页面上拖动框选要忽略的区域（Esc 或右键取消）"));
    if (g_view) SetFocus(g_view);
}

// 命中判定：返回 pt 命中的布局页及其屏幕矩形（与 RenderViewContent 同口径）。
bool OcrHitPlaced(POINT pt, int& dispOut, RECT& pageRectOut) {
    if (!g_view || g_layout.empty()) return false;
    RECT rc;
    GetClientRect(g_view, &rc);
    int ox = 0, oy = 0;
    ComputeOrigin(rc.right - rc.left, rc.bottom - rc.top, ox, oy);
    for (const auto& pl : g_layout) {
        int dx = ox + static_cast<int>(pl.x * g_scale);
        int dy = oy + static_cast<int>(pl.y * g_scale);
        int dw = std::max(1, static_cast<int>(pl.w * g_scale + 0.5));
        int dh = std::max(1, static_cast<int>(pl.h * g_scale + 0.5));
        if (pt.x >= dx && pt.x < dx + dw && pt.y >= dy && pt.y < dy + dh) {
            dispOut = pl.page;
            pageRectOut = RECT{dx, dy, dx + dw, dy + dh};
            return true;
        }
    }
    return false;
}

void FinishOcrRegion(POINT a, POINT b) {
    g_ocrRegionMode = false;
    g_ocrDrag = false;
    int disp = -1;
    RECT pr{};
    if (!OcrHitPlaced(a, disp, pr)) {
        UpdateStatus();
        return;
    }
    int pw = pr.right - pr.left, ph = pr.bottom - pr.top;
    int x0 = static_cast<int>(std::clamp(std::min(a.x, b.x), pr.left, pr.right));
    int x1 = static_cast<int>(std::clamp(std::max(a.x, b.x), pr.left, pr.right));
    int y0 = static_cast<int>(std::clamp(std::min(a.y, b.y), pr.top, pr.bottom));
    int y1 = static_cast<int>(std::clamp(std::max(a.y, b.y), pr.top, pr.bottom));
    if (pw <= 0 || ph <= 0 || x1 - x0 < 4 || y1 - y0 < 4) {
        UpdateStatus();
        return;
    }
    double fx0 = static_cast<double>(x0 - pr.left) / pw;
    double fx1 = static_cast<double>(x1 - pr.left) / pw;
    double fy0 = static_cast<double>(y0 - pr.top) / ph;
    double fy1 = static_cast<double>(y1 - pr.top) / ph;
    PixImage img;
    double dpiX = 300.0, dpiY = 300.0;
    OcrCoordXform xf;
    if (!RenderPageFullRes(disp, true, img, dpiX, dpiY, &xf)) {
        MsgBox(g_main, L"页面图像读取失败", kAppTitle, MB_ICONERROR);
        UpdateStatus();
        return;
    }
    if (g_regionForIgnore) {
        // 忽略区域：选区（页面图分数坐标）-> 源页坐标 -> 千分比持久化。
        g_regionForIgnore = false;
        if (xf.srcW > 0 && xf.srcH > 0) {
            OcrBox ib;
            ib.x0 = std::clamp(static_cast<int>(fx0 * img.w), 0, img.w);
            ib.x1 = std::clamp(static_cast<int>(fx1 * img.w + 0.5), 0, img.w);
            ib.y0 = std::clamp(static_cast<int>(fy0 * img.h), 0, img.h);
            ib.y1 = std::clamp(static_cast<int>(fy1 * img.h + 0.5), 0, img.h);
            OcrBox sb = MapBoxToSource(xf, ib);
            IgnoreRect r;
            r.x0 = std::clamp(sb.x0 * 1000 / xf.srcW, 0, 1000);
            r.x1 = std::clamp(sb.x1 * 1000 / xf.srcW, 0, 1000);
            r.y0 = std::clamp(sb.y0 * 1000 / xf.srcH, 0, 1000);
            r.y1 = std::clamp(sb.y1 * 1000 / xf.srcH, 0, 1000);
            std::vector<IgnoreRect> regs = LoadCurrentIgnoreRects();
            regs.push_back(r);
            PersistWarn(SaveOcrIgnoreForBook(g_iniPath, g_bookPath, FormatIgnoreRects(regs)));
            if (g_status) {
                std::wstring note = L"已添加忽略区域（本书共 " +
                                    std::to_wstring(regs.size()) + L" 个）";
                SendMessageW(g_status, SB_SETTEXTW, 0,
                             reinterpret_cast<LPARAM>(note.c_str()));
            }
        }
        return;
    }
    int cx0 = std::clamp(static_cast<int>(fx0 * img.w), 0, img.w - 1);
    int cx1 = std::clamp(static_cast<int>(fx1 * img.w + 0.5), cx0 + 1, img.w);
    int cy0 = std::clamp(static_cast<int>(fy0 * img.h), 0, img.h - 1);
    int cy1 = std::clamp(static_cast<int>(fy1 * img.h + 0.5), cy0 + 1, img.h);
    // 选区原点先进页面图坐标，再叠加页面 xform 的偏移（RenderPageFullRes
    // 输出图未缩放，inScale 仍为 1，两级偏移可直接相加）。
    xf.offX += cx0;
    xf.offY += cy0;
    CropInPlace(img, cx0, cy0, cx1 - cx0, cy1 - cy0);
    xf.inScale = PrepareOcrInput(img);
    wchar_t title[96];
    swprintf_s(title, L"OCR 结果（第 %d 页·框选）", disp + 1);
    RunOcrOnImage(std::move(img), disp, xf, title);
}

// ---------- 视图窗口 ----------
LRESULT CALLBACK ViewProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
            if (cw > 0 && ch > 0) {
                // 双缓冲：全部绘制先落离屏缓冲，最后一次 BitBlt 上屏。此前直绘
                // 窗口 DC，屏幕先出整幅灰底、再逐页盖图，连续滚动每步都露这个
                // 中间过程——即录屏里的明暗闪烁（第一轮修复）。
                // 缓冲若已持有当前原点的完整帧（滚动平移刚在缓冲内备好），
                // 直接上屏；否则经 RenderViewContent 全量渲染并记下原点。
                HDC buf = s_viewBuf.Begin(dc, cw, ch);
                if (buf) {
                    int ox = 0, oy = 0;
                    ComputeOrigin(cw, ch, ox, oy);
                    if (!s_frameValid || s_frameOx != ox || s_frameOy != oy) {
                        RenderViewContent(buf, dc, cw, ch, ps.rcPaint);
                        // 只有整窗都绘过才敢宣称缓冲持有完整帧（局部重绘后把
                        // 缓冲当整帧平移会把未绘区域一起搬走）。
                        s_frameValid = ps.rcPaint.left <= 0 && ps.rcPaint.top <= 0 &&
                                       ps.rcPaint.right >= cw && ps.rcPaint.bottom >= ch;
                        if (s_frameValid) {
                            s_frameOx = ox;
                            s_frameOy = oy;
                        }
                    }
                    BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top,
                           ps.rcPaint.right - ps.rcPaint.left,
                           ps.rcPaint.bottom - ps.rcPaint.top,
                           buf, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
                    s_viewBuf.End(buf);
                }
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1; // 背景由 WM_PAINT 在缓冲内整幅填充，系统擦除只会多露一帧底色
        case WM_DESTROY:
            s_viewBuf.Reset();
            return 0;
        case WM_SIZE:
            RebuildLayout();
            UpdateScrollbars();
            s_frameValid = false; // 缓冲将按新尺寸重建，旧帧作废
            // 布局几何（缩放比/原点）是客户区尺寸的纯函数：尺寸一变，旧尺寸那一帧
            // 在未新露出的区域里仍是「有效」像素，不整窗失效就会留影（最大化双影）。
            // 整窗失效保留（防留影）；bErase=FALSE——WM_PAINT 在缓冲内整幅重填，
            // 旧帧仍被完整帧整体替换，不需要、也不允许系统先擦一遍（闪烁）。
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_SETCURSOR:
            if (g_ocrRegionMode && LOWORD(lp) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, IDC_CROSS));
                return TRUE;
            }
            break;
        case WM_LBUTTONDOWN:
            if (g_ocrRegionMode) {
                SetFocus(hwnd);
                g_ocrDrag = true;
                g_ocrDragA = g_ocrDragB = POINT{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                SetCapture(hwnd);
                DrawOcrDragBand(hwnd);
                return 0;
            }
            SetFocus(hwnd);
            return 0;
        case WM_MOUSEMOVE:
            if (g_ocrDrag) {
                DrawOcrDragBand(hwnd); // 擦除旧框
                g_ocrDragB = POINT{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                DrawOcrDragBand(hwnd); // 画出新框
                return 0;
            }
            break;
        case WM_RBUTTONDOWN:
            if (g_ocrRegionMode) {
                CancelOcrRegionMode();
                return 0;
            }
            break;
        case WM_CAPTURECHANGED:
            if (g_ocrDrag) { // 捕获被系统夺走：擦框并退出拖动态
                DrawOcrDragBand(hwnd);
                g_ocrDrag = false;
            }
            break;
        case WM_LBUTTONUP: {
            if (g_ocrDrag) {
                DrawOcrDragBand(hwnd); // 擦除橡皮筋
                g_ocrDrag = false;
                ReleaseCapture();
                FinishOcrRegion(g_ocrDragA, POINT{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
                return 0;
            }
            if (g_ocrRegionMode) { // 无拖拽的单击：退出框选模式
                g_ocrRegionMode = false;
                UpdateStatus();
                return 0;
            }
            // 单/双页模式：点视图左/右三分之一翻组（连续模式不翻页）
            if (g_book && !ContScroll()) {
                RECT rc;
                GetClientRect(hwnd, &rc);
                int x = GET_X_LPARAM(lp);
                int third = (rc.right - rc.left) / 3;
                bool rtl = DualLayout() && g_flipRTL;
                if (x < third) StepPage(rtl ? 1 : -1);
                else if (x > (rc.right - rc.left) - third) StepPage(rtl ? -1 : 1);
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (ContScroll()) {
                switch (wp) {
                    case VK_UP: SendMessageW(hwnd, WM_VSCROLL, SB_LINEUP, 0); return 0;
                    case VK_DOWN: SendMessageW(hwnd, WM_VSCROLL, SB_LINEDOWN, 0); return 0;
                    case VK_LEFT: StepPage(-1); return 0;
                    case VK_RIGHT: StepPage(1); return 0;
                }
            } else {
                switch (wp) {
                    case VK_LEFT: case VK_UP: StepPage(-1); return 0;
                    case VK_RIGHT: case VK_DOWN: StepPage(1); return 0;
                }
            }
            break;
        case WM_HSCROLL:
        case WM_VSCROLL: {
            RECT crc;
            GetClientRect(hwnd, &crc);
            int oldOx = 0, oldOy = 0;
            ComputeOrigin(crc.right - crc.left, crc.bottom - crc.top, oldOx, oldOy);
            int bar = msg == WM_HSCROLL ? SB_HORZ : SB_VERT;
            int& pos = msg == WM_HSCROLL ? g_sx : g_sy;
            SCROLLINFO si{sizeof(SCROLLINFO), SIF_ALL};
            GetScrollInfo(hwnd, bar, &si);
            switch (LOWORD(wp)) {
                case SB_LINEUP: pos -= 48; break;
                case SB_LINEDOWN: pos += 48; break;
                case SB_PAGEUP: pos -= static_cast<int>(si.nPage); break;
                case SB_PAGEDOWN: pos += static_cast<int>(si.nPage); break;
                case SB_THUMBTRACK: case SB_THUMBPOSITION: pos = si.nTrackPos; break;
                default: break;
            }
            int mx = std::max(0, static_cast<int>(si.nMax) - static_cast<int>(si.nPage) + 1);
            pos = std::clamp(pos, 0, mx);
            // 必须把新位置写回 si.nPos 再 SetScrollInfo：si 是 GetScrollInfo
            // 取回的旧值，SIF_ALL 含 SIF_POS，原样回设会把滚动条位置打回
            // 旧值——拇指 snap 回弹，且系统侧位置与 g_sx/g_sy 从此不一致，
            // 后续 THUMBTRACK/系统滚动反馈都以错值为基准（真机双页连滚
            // 跳动的一环；Wine 对此不敏感，真机滚动条严格按 nPos 走）。
            si.nPos = pos;
            SetScrollInfo(hwnd, bar, &si, TRUE);
            HandleScrollShift(hwnd, oldOx, oldOy); // 在缓冲内平移旧帧，只补画新露出条带
            if (ContScroll()) UpdateCurrentFromScroll();
            return 0;
        }
        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            if (wp & MK_CONTROL) {
                POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd, &pt);
                ZoomAtPoint(pt, g_scale * (delta > 0 ? 1.2 : 1.0 / 1.2));
                return 0;
            }
            RECT rc;
            GetClientRect(hwnd, &rc);
            int vh = rc.bottom - rc.top;
            int dh = static_cast<int>(g_contentH * g_scale);
            if (ContScroll() || dh > vh) {
                int oldOx = 0, oldOy = 0;
                ComputeOrigin(rc.right - rc.left, vh, oldOx, oldOy);
                // 步长：一格（delta=120）由 240px 降到 80px（原值的 1/3）——240px
                // 的整块跳变本身就显顿；配合条带渲染，每格的绘制成本也同步降到
                // 1/3。高精度滚轮/触摸板的小 delta 按比例缩放，不丢步。
                g_sy -= delta * 2 / 3;
                UpdateScrollbars();
                HandleScrollShift(hwnd, oldOx, oldOy); // 在缓冲内平移旧帧，只补画新露出条带
                if (ContScroll()) UpdateCurrentFromScroll();
            } else {
                StepPage(delta < 0 ? 1 : -1);
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------- 主窗口 ----------
LRESULT CALLBACK MainProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g_main = hwnd; // CreateWindowEx 返回前先回填，供 BuildToolbar 等用作父窗口
            // 高 DPI：以窗口实际所在屏的 DPI 为准（启动屏可能不是主屏），
            // 字体先行对齐，后建的全部控件直接吃新 DPI 的度量。
            {
                UINT wd = GetDpiForWindow(hwnd);
                if (wd > 0) g_dpi = static_cast<int>(wd);
                if (g_uiFontDpi != g_dpi) {
                    HFONT nf = CreateUiFontForDpi(g_dpi);
                    if (nf) {
                        if (g_uiFont) DeleteObject(g_uiFont);
                        g_uiFont = nf;
                        g_uiFontDpi = g_dpi;
                    }
                }
            }
            BuildToolbar();
            g_tabs = CreateWindowExW(0, WC_TABCONTROLW, nullptr,
                                     WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                                     0, 0, kPanelWidth, 100, hwnd, nullptr, g_inst, nullptr);
            TCITEMW tci{};
            tci.mask = TCIF_TEXT;
            tci.pszText = const_cast<LPWSTR>(L"目录");
            TabCtrl_InsertItem(g_tabs, 0, &tci);
            tci.pszText = const_cast<LPWSTR>(L"缩略图");
            TabCtrl_InsertItem(g_tabs, 1, &tci);
            tci.pszText = const_cast<LPWSTR>(L"书签");
            TabCtrl_InsertItem(g_tabs, 2, &tci);
            TabCtrl_SetCurSel(g_tabs, g_set.panelTab);
            g_tree = CreateWindowExW(WS_EX_CLIENTEDGE, WC_TREEVIEWW, nullptr,
                                     WS_CHILD | WS_VISIBLE | TVS_HASLINES | TVS_LINESATROOT |
                                         TVS_HASBUTTONS | TVS_SHOWSELALWAYS |
                                         TVS_NONEVENHEIGHT | TVS_NOHSCROLL,
                                     0, 0, 100, 100, hwnd, nullptr, g_inst, nullptr);
            g_thumbs = CreateWindowExW(WS_EX_CLIENTEDGE, L"UvzThumbs", nullptr,
                                       WS_CHILD | WS_VSCROLL, 0, 0, 100, 100,
                                       hwnd, nullptr, g_inst, nullptr);
            g_bmList = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTBOXW, nullptr,
                                       WS_CHILD | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | WS_VSCROLL,
                                       0, 0, 100, 100, hwnd, reinterpret_cast<HMENU>(970),
                                       g_inst, nullptr);
            SetWindowSubclass(g_bmList, BmListSubProc, 1, 0);
            g_view = CreateWindowExW(WS_EX_CLIENTEDGE, L"UvzReaderView", nullptr,
                                     WS_CHILD | WS_VISIBLE | WS_HSCROLL | WS_VSCROLL | WS_TABSTOP,
                                     0, 0, 100, 100, hwnd, nullptr, g_inst, nullptr);
            g_bookBar = CreateWindowExW(0, L"UvzBookTabs", nullptr,
                                        WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 100, kBookBarH,
                                        hwnd, nullptr, g_inst, nullptr);
            g_status = CreateStatusWindowW(WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP, L"就绪", hwnd, 900);
            SetStatusParts();
            ShowPanelTab();
            RebuildMruMenu();
            RefreshToolbarChecks();
            UpdateStatus();
            ApplyUiFont(hwnd); // 主窗口全部子控件统一字体（页签/树/列表/状态栏/工具栏）
#ifdef UVZ_ZOOM_PROBE
            SetTimer(hwnd, 0x7E01, 100, nullptr); // 探针变化采样
            ZoomProbeSample("WM_CREATE end");
#endif
            return 0;
        }
        case WM_COPYDATA: {
            // 单实例转发：第二个进程（双击 .uvz 起的）把书路径发过来，首实例
            // 在新标签页打开并回到前台。魔数不对/数据不完整直接忽略。
            auto* cds = reinterpret_cast<COPYDATASTRUCT*>(lp);
            if (cds && cds->dwData == kSingleInstanceMagic && cds->lpData &&
                cds->cbData >= sizeof(wchar_t)) {
                std::wstring path(static_cast<wchar_t*>(cds->lpData),
                                  cds->cbData / sizeof(wchar_t));
                size_t nul = path.find(L'\0');
                if (nul != std::wstring::npos) path.resize(nul);
                if (!path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    OpenBookFromPath(path);
                    ShowWindow(hwnd, SW_RESTORE);
                    SetForegroundWindow(hwnd);
                }
                return TRUE;
            }
            break;
        }
#ifdef UVZ_ZOOM_PROBE
        case WM_ACTIVATE:
            ZoomProbeSample(LOWORD(wp) ? "WM_ACTIVATE active" : "WM_ACTIVATE inactive");
            break; // 落到 switch 后的 DefWindowProc（原行为无 WM_ACTIVATE 处理）
#endif
        case WM_GETMINMAXINFO: {
            // 最小窗口尺寸（v1.4.1）：客户区宽 ≥ 按钮区自然宽 + 间隙
            // + 右侧簇最小宽（段下拉按下限 76 计），保证工具栏在任意
            // 允许宽度下不重叠；高度只保底可用。工具栏未建（创建期
            // 首查）时 ToolbarButtonsRight 给保守估计，后续查询自愈。
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            int clusterMin = Scale(6) + Scale(48) + Scale(6) + Scale(kPageUnitW96) + Scale(8) + Scale(76);
            RECT wr{0, 0, ToolbarButtonsRight() + Scale(10) + clusterMin, Scale(400)};
            AdjustWindowRectEx(&wr,
                               static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE)),
                               TRUE,
                               static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)));
            mmi->ptMinTrackSize.x = wr.right - wr.left;
            mmi->ptMinTrackSize.y = wr.bottom - wr.top;
            return 0;
        }
        case WM_SIZE:
            LayoutMain();
            RebuildLayout();
            UpdateScrollbars();
            return 0;
        case WM_TIMER:
#ifdef UVZ_ZOOM_PROBE
            if (wp == 0x7E01) { // 探针变化采样：状态（焦点/选区/文本/可见）一变就落盘
                static HWND s_f = nullptr;
                static DWORD s_s = ~0u, s_e = ~0u;
                static int s_v = -1;
                static std::wstring s_t;
                HWND f = GetFocus();
                DWORD cs = 0, ce = 0;
                if (g_zoomEdit)
                    SendMessageW(g_zoomEdit, EM_GETSEL, reinterpret_cast<WPARAM>(&cs),
                                 reinterpret_cast<LPARAM>(&ce));
                wchar_t tb[40] = L"";
                if (g_zoomCombo) GetWindowTextW(g_zoomCombo, tb, 40);
                int v = (g_zoomCombo && IsWindowVisible(g_zoomCombo)) ? 1 : 0;
                if (f != s_f || cs != s_s || ce != s_e || v != s_v || s_t != tb) {
                    s_f = f; s_s = cs; s_e = ce; s_v = v; s_t = tb;
                    ZoomProbeSample("CHANGE");
                }
                return 0;
            }
#endif
            if (wp == kPipeApplyTimer) { // 管线完成结果合并应用（100ms 一拍）
                OnPipeApplyTimer();
                return 0;
            }
            if (wp == 9 && g_fullscreen) { // 全屏：鼠标移顶唤出工具栏，离开即藏
                POINT pt;
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                if (pt.y <= 2 && !g_fsToolbarShown) {
                    g_fsToolbarShown = true;
                    LayoutMain();
                } else if (pt.y > 72 && g_fsToolbarShown) {
                    g_fsToolbarShown = false;
                    LayoutMain();
                }
            }
            return 0;
        case WM_CONTEXTMENU:
            if (reinterpret_cast<HWND>(wp) == g_toolbar) { // 工具栏右键 → 定制
                HMENU pop = CreatePopupMenu();
                AppendMenuW(pop, MF_STRING, IDM_TB_CUSTOMIZE, L"定制工具栏…");
                POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                TrackPopupMenu(pop, TPM_LEFTALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd,
                               nullptr);
                DestroyMenu(pop);
                return 0;
            }
            break;
        case WM_INITMENUPOPUP:
            RefreshOcrStatus(); // 组件包可中途放入程序目录，菜单弹出前重探
            SyncMenuState(GetMenu(hwnd));
            return 0;
        case WM_NOTIFY: {
            auto* hdr = reinterpret_cast<LPNMHDR>(lp);
            if (hdr->hwndFrom == g_tree && hdr->code == NM_CUSTOMDRAW) {
                auto* cd = reinterpret_cast<LPNMTVCUSTOMDRAW>(lp);
                if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
                if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) return TreeDrawItem(cd);
                return 0;
            }
            if (hdr->hwndFrom == g_tree && hdr->code == TVN_SELCHANGEDW) {
                auto* ntv = reinterpret_cast<LPNMTREEVIEWW>(lp);
                LPARAM idx = ntv->itemNew.lParam;
                if (g_book && idx < 0) {
                    // v1.6.6 合成前置条目：lParam = -(seg+1)，跳该段第一页。
                    int seg = static_cast<int>(-idx - 1);
                    if (seg >= 0 && seg < 8) {
                        int src = SegmentFirstPages(g_book->pages)[static_cast<size_t>(seg)];
                        int disp = src >= 0 ? SrcToDisp(src) : -1; // 段首页是源页口径，同目录目标
                        if (disp >= 0) GoToPage(disp);
                    }
                    return 0;
                }
                if (g_book && idx >= 0 && static_cast<size_t>(idx) < g_book->tocTarget.size()) {
                    int target = g_book->tocTarget[static_cast<size_t>(idx)];
                    int targetDisp = target >= 0 ? SrcToDisp(target) : -1; // 目录目标是源页口径
                    if (targetDisp >= 0) GoToPage(targetDisp);
                }
                return 0;
            }
            if (hdr->hwndFrom == g_tabs && hdr->code == TCN_SELCHANGE) {
                ShowPanelTab();
                RefreshToolbarChecks();
                return 0;
            }
            if (hdr->code == TTN_GETDISPINFO || hdr->code == TTN_NEEDTEXT) {
                auto* di = reinterpret_cast<NMTTDISPINFOW*>(lp);
                di->lpszText = const_cast<LPWSTR>(ToolbarTip(static_cast<int>(di->hdr.idFrom)));
                return 0;
            }
            return 0;
        }
        case WM_COMMAND: {
            int cmd = LOWORD(wp);
            if (cmd >= IDM_MRU_FIRST && cmd <= IDM_MRU_LAST) {
                size_t i = static_cast<size_t>(cmd - IDM_MRU_FIRST);
                if (i < g_mru.items.size()) {
                    std::wstring path = g_mru.items[i];
                    DWORD attr = GetFileAttributesW(path.c_str());
                    if (attr == INVALID_FILE_ATTRIBUTES) {
                        if (MsgBox(hwnd, (L"文件已不存在，是否从列表移除？\n" + path).c_str(),
                                        kAppTitle, MB_YESNO | MB_ICONQUESTION) == IDYES) {
                            g_mru.Remove(path);
                            PersistWarn(SaveMru(g_iniPath, g_mru));
                            RebuildMruMenu();
                        }
                    } else {
                        OpenBookFromPath(path);
                    }
                }
                return 0;
            }
            switch (cmd) {
                case IDM_MRU_CLEAR:
                    g_mru.Clear();
                    PersistWarn(SaveMru(g_iniPath, g_mru));
                    RebuildMruMenu();
                    return 0;
                case IDM_OPEN: DoOpenFile(); return 0;
                case IDM_OPENFOLDER: DoOpenFolder(); return 0;
                case IDM_CLOSE: CloseBook(); return 0;
                case IDM_EXIT: DestroyWindow(hwnd); return 0;
                case IDM_SETTINGS: DoSettings(); return 0;
                case IDM_TB_CUSTOMIZE: DoSettings(); return 0;
                case IDM_PASSWORDS: DoPasswords(); return 0;
                case IDM_SAVEPAGE: DoSavePage(); return 0;
                case IDM_PRINT: DoPrint(); return 0;
                case IDM_FULLSCREEN: SetFullscreen(!g_fullscreen); return 0;
                case IDM_FSEXIT:
                    if (g_ocrRegionMode) { // Esc 先取消框选 OCR（加速键在此统一分发）
                        CancelOcrRegionMode();
                        return 0;
                    }
                    if (g_fullscreen) SetFullscreen(false);
                    return 0;
                case IDM_VIEW_TOOLBAR:
                    g_set.showToolbar = !g_set.showToolbar;
                    LayoutMain();
                    return 0;
                case IDM_VIEW_STATUS:
                    g_set.showStatus = !g_set.showStatus;
                    LayoutMain();
                    return 0;
                case IDM_VIEW_PANEL: {
                    // 工具栏缩略图按钮与「查看-左侧面板」共用此命令：
                    // 面板开着且已在缩略图页时再点 = 收起面板；否则打开面板并切到缩略图页。
                    if (HIWORD(wp) == 0 && lp != 0) { // 来自工具栏（lParam 为按钮窗口）
                        if (g_set.showPanel && g_set.panelTab == 1) {
                            g_set.showPanel = false;
                        } else {
                            g_set.showPanel = true;
                            SelectPanelTab(1);
                        }
                    } else {
                        g_set.showPanel = !g_set.showPanel;
                    }
                    LayoutMain();
                    RefreshToolbarChecks();
                    return 0;
                }
                case IDM_ICON_SMALL: case IDM_ICON_MED: case IDM_ICON_LARGE: {
                    int px = cmd == IDM_ICON_SMALL ? 16 : cmd == IDM_ICON_LARGE ? 32 : 24;
                    SetToolbarIconSize(px);
                    LayoutMain();
                    return 0;
                }
                case IDM_FITPAGE: g_zoom = ZoomMode::FitPage; g_sx = g_sy = 0; break;
                case IDM_FITWIDTH: g_zoom = ZoomMode::FitWidth; g_sx = g_sy = 0; break;
                case IDM_FITHEIGHT: g_zoom = ZoomMode::FitHeight; g_sx = g_sy = 0; break;
                case IDM_ACTUAL: g_zoom = ZoomMode::Actual; g_sx = g_sy = 0; break;
                case IDM_ZOOMIN: ZoomStep(1.25); return 0;
                case IDM_ZOOMOUT: ZoomStep(0.8); return 0;
                case IDM_ZOOMCUSTOM: DoZoomCustom(); return 0;
                case IDM_FIRST: GoToPage(0); return 0;
                case IDM_PREV: StepPage(-1); return 0;
                case IDM_NEXT: StepPage(1); return 0;
                case IDM_LAST:
                    if (g_book) GoToPage(DispCount() - 1);
                    return 0;
                case IDM_GOTO: DoGotoPage(); return 0;
                case IDM_ROT_LEFT: SetRotation(g_rot + 3); return 0;
                case IDM_ROT_RIGHT: SetRotation(g_rot + 1); return 0;
                case IDM_ROT_180: SetRotation(g_rot + 2); return 0;
                case IDM_DISP_SINGLE: // 只改布局，滚动方式保持（组合模型）
                    g_dispMode = ContScroll() ? DispContinuous : DispSingle;
                    g_sx = g_sy = 0;
                    break;
                case IDM_DISP_DUAL: // 只改布局，滚动方式保持
                    g_dispMode = ContScroll() ? DispDualCont : DispDual;
                    g_sx = g_sy = 0;
                    break;
                case IDM_DISP_CONT: // 只切换滚动方式（连续 <-> 翻页），布局保持
                    g_dispMode = DualLayout() ? (ContScroll() ? DispDual : DispDualCont)
                                               : (ContScroll() ? DispSingle : DispContinuous);
                    GoToPage(g_cur >= 0 ? g_cur : 0);
                    RefreshToolbarChecks();
                    return 0;
                case IDM_DISP_FIRSTALONE:
                    g_firstAlone = !g_firstAlone;
                    g_sx = g_sy = 0;
                    break;
                case IDM_FLIP_LTR: g_flipRTL = false; break;
                case IDM_FLIP_RTL: g_flipRTL = true; break;
                case IDM_EXPANDALL: {
                    HTREEITEM r = TreeView_GetRoot(g_tree);
                    if (r) ExpandTree(r, true);
                    return 0;
                }
                case IDM_COLLAPSEALL: {
                    HTREEITEM r = TreeView_GetRoot(g_tree);
                    if (r) ExpandTree(r, false);
                    return 0;
                }
                case IDM_HEALTH: DoHealth(); return 0;
                case IDM_EDITINFO: DoEditInfo(); return 0;
                case IDM_EDITTOC: DoEditToc(); return 0;
                case IDM_NET_TOC: DoNetToc(); return 0;
                case IDM_EXPORTPDF: DoExportPdf(); return 0;
                case IDM_PIPE_TOGGLE: DoPipeToggle(); return 0;
                case IDM_PIPE_DLG: DoPipeDialog(); return 0;
                case IDM_EXPORTIMG: DoExportImages(); return 0;
                case IDM_OCR_PAGE: DoOcrPage(); return 0;
                case IDM_OCR_REGION: StartOcrRegionMode(); return 0;
                case IDM_OCR_BATCH: DoOcrBatch(); return 0;
                case IDM_OCR_TOCGEN: DoOcrTocGen(); return 0;
                case IDM_OCR_IGNORE: DoOcrIgnoreManager(); return 0;
                case IDM_OCR_STATUS: return 0; // 状态行（灰字）不可点，兜底吞掉
                case IDM_BM_ADD: DoAddBookmark(); return 0;
                case IDM_BM_MANAGE: DoManageBookmarks(); return 0;
                case IDT_GOBTN: {
                    wchar_t buf[32] = L"";
                    GetWindowTextW(g_pageEdit, buf, 32);
                    int n = _wtoi(buf);
                    if (g_book && n >= 1 && n <= DispCount()) {
                        GoToPage(n - 1);
                        SetFocus(g_view);
                    } else {
                        MsgBox(hwnd, L"页码超出范围", kAppTitle, MB_ICONWARNING);
                    }
                    return 0;
                }
                case IDT_SEGCOMBO:
                    if (HIWORD(wp) == CBN_SELCHANGE) {
                        LRESULT sel = SendMessageW(g_segCombo, CB_GETCURSEL, 0, 0);
                        if (sel != CB_ERR) {
                            int first = static_cast<int>(
                                SendMessageW(g_segCombo, CB_GETITEMDATA, sel, 0));
                            if (first >= 0) GoToPage(first);
                        }
                        SetFocus(g_view);
                    }
                    return 0;
                case IDT_ZOOMCOMBO: {
                    int hi = HIWORD(wp);
                    if (hi == CBN_SELCHANGE) {
                        LRESULT sel = SendMessageW(g_zoomCombo, CB_GETCURSEL, 0, 0);
                        if (sel != CB_ERR) {
                            LRESULT data = SendMessageW(g_zoomCombo, CB_GETITEMDATA, sel, 0);
                            if (data > 0) {
                                ApplyZoomPct(static_cast<int>(data)); // 预设档
                            } else {
                                // 模式项与「查看」菜单同源同命令，不另起状态。
                                int cmd = data == -1   ? IDM_ACTUAL
                                          : data == -2 ? IDM_FITPAGE
                                          : data == -3 ? IDM_FITWIDTH
                                                       : IDM_FITHEIGHT;
                                SendMessageW(hwnd, WM_COMMAND, MAKEWPARAM(cmd, 0), 0);
                            }
                        }
                        SetFocus(g_view);
                        SyncZoomCombo(); // 框内回显有效倍数（模式项不显示模式名）
                        g_zoomDropSel = true;
                        ExitZoomInteract(); // 选中即提交并回显示态（v1.4.1）
                    } else if (hi == CBN_DROPDOWN) {
                        g_zoomState = ZoomBoxTransition(g_zoomState,
                                                         ZoomBoxEvent::DropdownOpen);
                    } else if (hi == CBN_CLOSEUP) {
                        // 无选中的关闭（Esc/点外）→ 回编辑态（焦点仍在
                        // 编辑部）；已选中时 SELCHANGE 已先行回显示态。
                        if (g_zoomState == ZoomBoxState::Drop)
                            g_zoomState = ZoomBoxTransition(g_zoomState,
                                                             ZoomBoxEvent::DropdownCloseIdle);
                        g_zoomDropSel = false;
                    } else if (hi == CBN_KILLFOCUS) {
                        SyncZoomCombo(); // 未提交的键入在失焦时还原
                        ExitZoomInteract(); // 失焦即回显示态（v1.4.1）
                    }
                    return 0;
                }
                case 970: // 面板书签列表
                    if (HIWORD(wp) == LBN_DBLCLK) {
                        LRESULT sel = SendMessageW(g_bmList, LB_GETCURSEL, 0, 0);
                        if (sel != LB_ERR) {
                            size_t gi = static_cast<size_t>(
                                SendMessageW(g_bmList, LB_GETITEMDATA, sel, 0));
                            if (gi < g_bookmarks.size()) GoToPage(g_bookmarks[gi].page);
                        }
                    }
                    return 0;
                case IDM_ABOUT: {
                    ShowAboutDialog(hwnd); // v1.4.1：PDFgear 式自建关于框（代 MessageBox）
#ifdef UVZ_ZOOM_PROBE
                    ZoomProbeSample("after About closed");
#endif
                    return 0;
                }
                default: return 0;
            }
            RefreshView();
            RefreshToolbarChecks();
            return 0;
        }
        case WM_PDFPAGE_READY: {
            // PDF 异步渲染完成（渲染线程 PostMessage 过来）：取回 PNG 字节，
            // 解码入源页缓存后失效重绘；过期（书已切换）/失败结果安静丢弃。
            uint64_t cookie = static_cast<uint64_t>(wp);
            auto it = g_pdfByCookie.find(cookie);
            if (it == g_pdfByCookie.end()) return 0;
            PdfPendingInfo info = it->second;
            g_pdfByCookie.erase(it);
            g_pdfPending.erase(info.src);
            std::vector<uint8_t> bytes;
            bool ok = PdfAsyncTake(cookie, bytes) && !bytes.empty();
            if (!g_book || info.bookGen != g_pdfBookGen) return 0;
            if (!ok) {
                g_pdfFailed.insert(info.src);
                return 0;
            }
            if (info.rot != g_rot) { // 渲染期间旋转变了：按新朝向重新投递
                KickPdfRender(info.src);
                return 0;
            }
            if (InsertRawBitmapFromBytes(info.src, bytes)) {
                InvalidateViewContent(); // 占位帧在缓冲里，只失效不会换成真图（同淡带根因）
                InvalidateThumbs();
            } else {
                g_pdfFailed.insert(info.src);
            }
            return 0;
        }
        case WM_PIPEPAGE_READY: {
            // 管线异步处理完成（工作线程 PostMessage 过来，LPARAM 持有结果）：
            // 入处理缓存、擦除该页衍生缓存、尺寸变了才重排（见 OnPipePageReady）。
            OnPipePageReady(reinterpret_cast<PipeResult*>(lp));
            return 0;
        }
        case WM_DPICHANGED: {
            // PerMonitorV2：窗口跨到不同 DPI 的显示器。先按系统建议矩形
            // 落位，再全量换度量：字体重建下发、工具栏图列表按新物理尺寸
            // 重建、状态栏分栏、缩略图度量/位图作废，最后重排 + 重绘。
            // 页面缩放百分比是内容缩放，不随 DPI 变（口径不变）。
            g_dpi = static_cast<int>(HIWORD(wp));
            const RECT* sug = reinterpret_cast<const RECT*>(lp);
            if (sug)
                SetWindowPos(hwnd, nullptr, sug->left, sug->top, sug->right - sug->left,
                             sug->bottom - sug->top, SWP_NOZORDER | SWP_NOACTIVATE);
            RebuildUiFontForDpi();
            if (g_tabTip && g_uiFont)
                SendMessageW(g_tabTip, WM_SETFONT, reinterpret_cast<WPARAM>(g_uiFont), TRUE);
            for (auto& l : g_imgLists)
                if (l) {
                    ImageList_Destroy(l);
                    l = nullptr;
                }
            SetToolbarIconSize(g_set.toolbarIconSize);
            if (g_status) SetStatusParts();
            ClearThumbCache();
            LayoutMain();
            RefreshView();
            InvalidateThumbs();
            return 0;
        }
        case WM_DESTROY: {
            if (g_fullscreen) SetFullscreen(false); // 先退全屏再存窗口位置
            // 保存会话与设置：窗口位置、视图状态、当前书与页码、每书页码
            WINDOWPLACEMENT wpl{sizeof(WINDOWPLACEMENT)};
            if (GetWindowPlacement(hwnd, &wpl)) {
                g_set.maximized = wpl.showCmd == SW_SHOWMAXIMIZED;
                g_set.winX = wpl.rcNormalPosition.left;
                g_set.winY = wpl.rcNormalPosition.top;
                g_set.winW = wpl.rcNormalPosition.right - wpl.rcNormalPosition.left;
                g_set.winH = wpl.rcNormalPosition.bottom - wpl.rcNormalPosition.top;
                g_set.hasWindowRect = true;
            }
            g_set.displayMode = g_dispMode;
            g_set.flipRTL = g_flipRTL;
            g_set.firstAlone = g_firstAlone;
            g_set.zoomMode = static_cast<int>(g_zoom);
            g_set.customScalePct = static_cast<int>(g_customScale * 100 + 0.5);
            if (g_book && g_cur >= 0) {
                PersistWarn(SaveBookLastPage(g_iniPath, g_bookPath, g_cur));
                g_set.lastBook = g_bookPath;
                g_set.lastPage = g_cur;
            } else {
                g_set.lastBook.clear();
                g_set.lastPage = 0;
            }
            SaveSessionState(); // v1.1.0：多书会话（标签组 + 活动书）落盘
            SaveAllState();
            if (g_book) {
                g_book.reset();
                ClearBitmapCache();
                ClearThumbCache();
            }
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------- 无界面模式：结果写 UTF-8 日志 ----------
bool WriteLogFile(const wchar_t* logPath, const std::wstring& log) {
    std::string utf8 = EncodeUtf8(log);
    HANDLE h = CreateFileW(logPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const uint8_t bom[3] = {0xEF, 0xBB, 0xBF};
    DWORD written = 0;
    WriteFile(h, bom, 3, &written, nullptr);
    WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    CloseHandle(h);
    return true;
}

// ---------- --nettoc：无界面按 SS 从网络取目录 ----------
// --nettoc <SS> <输出前缀> <日志> [页偏移]
// 活体验收模式（v1.6.3）：走产品自身的 NetTocRunFetch 代码路径真拉一次，
// 条目写 <前缀>.txt（每行 depth \t page \t title，UTF-8），日志记状态/
// HTTP/条数/实际 URL。退出码：0=Ok 2=SS 不合法 3=网络失败 5=无目录
// 6=校验未过 7=HTTP 错误 8=响应不可解析。
int RunNetTocMode(const wchar_t* ssW, const wchar_t* outStem, const wchar_t* logPath,
                  const wchar_t* offsetArg) {
    std::string ss;
    for (const wchar_t* p = ssW; *p; ++p) {
        if (*p < L'0' || *p > L'9') {
            ss.clear();
            break;
        }
        ss += static_cast<char>(*p);
    }
    std::wstring log;
    int rc = 0;
    if (!NetTocValidSs(ss)) {
        log += L"error: invalid SS\n";
        WriteLogFile(logPath, log);
        return 2;
    }
    NetTocFetchJob job;
    job.ss = ss;
    NetTocRunFetch(job);
    log += L"status: " + std::to_wstring(static_cast<int>(job.result.status)) + L"\n";
    log += L"http: " + std::to_wstring(job.result.httpStatus) + L"\n";
    log += L"syserror: " + std::to_wstring(job.result.sysError) + L"\n";
    log += L"bodybytes: " + std::to_wstring(job.result.bodyBytes) + L"\n";
    log += L"url: " + std::wstring(job.result.url.begin(), job.result.url.end()) + L"\n";
    log += L"entries: " + std::to_wstring(job.entries.size()) + L"\n";
    switch (job.result.status) {
        case NetTocStatus::Ok: rc = 0; break;
        case NetTocStatus::EmptyToc: rc = 5; break;
        case NetTocStatus::AuthFail: rc = 6; break;
        case NetTocStatus::HttpError: rc = 7; break;
        case NetTocStatus::BadResponse: rc = 8; break;
        default: rc = 3; break;
    }
    if (job.result.status == NetTocStatus::Ok) {
        std::vector<TocEntry> entries = job.entries;
        if (offsetArg && offsetArg[0]) NetTocApplyOffset(entries, _wtoi(offsetArg));
        std::string txt;
        for (const TocEntry& e : entries) {
            txt += std::to_string(e.depth) + "\t" + std::to_string(e.page) + "\t" +
                   EncodeUtf8(e.title) + "\n";
        }
        std::vector<uint8_t> bytes(txt.begin(), txt.end());
        if (!WriteWholeFile(std::wstring(outStem) + L".txt", bytes)) rc = 4;
    }
    log += (rc == 0 ? L"ok\n" : L"done\n");
    WriteLogFile(logPath, log);
    return rc;
}

// ---------- --selftest：无界面验读链 ----------
// --ocrtest <图片> <ocrpack 目录> <输出前缀> <日志> [忽略区 x0,y0,x1,y1]
// 无头验收模式（三期第二块）：用组件包实体引擎识别一张页图，产出
// <前缀>.jsonl / .txt / .pdf（单页可搜索），日志记引擎名与行数。
// Wine 下的 CER 对照即走此路（与 GUI 同一引擎、同一管线）。
int RunOcrTestMode(const wchar_t* imgPath, const wchar_t* packDir, const wchar_t* outStem,
                   const wchar_t* logPath, const wchar_t* ignoreArg) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                     IID_PPV_ARGS(&g_wic));
    std::wstring log;
    int rc = 0;
    auto finish = [&]() {
        WriteLogFile(logPath, log);
        if (g_wic) {
            g_wic->Release();
            g_wic = nullptr;
        }
        CoUninitialize();
        return rc;
    };
    std::vector<uint8_t> bytes;
    {
        HANDLE h = CreateFileW(imgPath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            log += L"error: cannot open image\n";
            rc = 2;
            return finish();
        }
        LARGE_INTEGER sz{};
        GetFileSizeEx(h, &sz);
        bytes.assign(static_cast<size_t>(sz.QuadPart), 0);
        size_t done = 0;
        while (done < bytes.size()) {
            DWORD got = 0;
            if (!ReadFile(h, bytes.data() + done, static_cast<DWORD>(bytes.size() - done),
                          &got, nullptr) ||
                got == 0)
                break;
            done += got;
        }
        CloseHandle(h);
    }
    HBITMAP bmp = nullptr;
    int w = 0, hgt = 0;
    if (!DecodePageImage(bytes, bmp, w, hgt) || !bmp) {
        log += L"error: image decode failed\n";
        rc = 2;
        return finish();
    }
    PixImage img = BitmapToPix(bmp, w, hgt);
    DeleteObject(bmp);
    PrepareOcrInput(img);
    int variant = 4;
    if (ignoreArg && wcscmp(ignoreArg, L"v5") == 0) {
        variant = 5; // 第 6 参为 "v5" 时改测 v5 变体（此时无忽略区参）
        ignoreArg = nullptr;
    }
    PackOcrEngine engine(packDir, variant, L"1.0");
    OcrPageResult res;
    res.dispPage = 0;
    res.srcPage = 0;
    res.imgW = img.w;
    res.imgH = img.h;
    std::wstring err;
    if (!engine.Recognize(img, res, err)) {
        log += L"error: engine: " + err + L"\n";
        rc = 3;
        return finish();
    }
    res.dispPage = 0;
    res.srcPage = 0;
    res.imgW = img.w;
    res.imgH = img.h;
    if (ignoreArg && ignoreArg[0]) {
        // 验收夹具：把整页设为恒等 xform 后按千分比矩形过滤。
        res.xform.srcW = res.xform.rotW = img.w;
        res.xform.srcH = res.xform.rotH = img.h;
        std::vector<IgnoreRect> regs;
        if (ParseIgnoreRects(ignoreArg, regs) && !regs.empty()) {
            int dropped = FilterIgnoredLines(res, regs);
            log += L"dropped: " + std::to_wstring(dropped) + L"\n";
        }
    }
    SortReadingOrder(res.lines, res.vertical);
    MergeParagraphs(res);
    log += L"engine: " + res.engineName + L"\n";
    log += L"lines: " + std::to_wstring(res.lines.size()) + L"\n";
    if (!res.lines.empty()) log += L"first: " + res.lines[0].text + L"\n";
    OcrBatchPage bp;
    bp.res = res;
    bp.pageImgW = img.w;
    bp.pageImgH = img.h;
    bp.dpiX = bp.dpiY = 300.0;
    bp.variant = variant;
    std::wstring stem = outStem;
    {
        std::string jsonl = BuildJsonl({bp});
        std::vector<uint8_t> b(jsonl.begin(), jsonl.end());
        if (!WriteWholeFile(stem + L".jsonl", b)) rc = 4;
        std::string txt = EncodeUtf8(BuildPlainText(res));
        std::vector<uint8_t> tb(txt.begin(), txt.end());
        if (!WriteWholeFile(stem + L".txt", tb)) rc = 4;
    }
    {
        std::vector<uint8_t> jpg;
        std::wstring perr;
        if (EncodePixToMemory(img, GUID_ContainerFormatJpeg, 0.9f, 300.0, 300.0, jpg)) {
            PdfImageInfo info;
            if (ProbeImageInfo(jpg, info) && info.isJpeg) {
                SearchPdfPage sp;
                sp.jpeg = jpg;
                sp.info = info;
                sp.res = &res;
                if (!WriteSearchablePdf(stem + L".pdf", L"ocrtest", L"", {sp}, perr)) rc = 4;
            } else {
                rc = 4;
            }
        } else {
            rc = 4;
        }
        if (!perr.empty()) log += L"error: pdf: " + perr + L"\n";
    }
    log += L"ok\n";
    return finish();
}

int RunSelfTest(const wchar_t* pkgPath, const wchar_t* logPath) {
    std::wstring err;
    auto book = OpenBook(pkgPath, err);
    std::wstring log;
    int rc = 0;
    if (!book) {
        log += L"error: " + err + L"\n";
        rc = 2;
    } else {
        log += L"title: " + book->title + L"\n";
        log += L"pages: " + std::to_wstring(book->pages.size()) + L"\n";
        for (size_t i = 0; i < book->pages.size(); ++i) {
            log += L"page[" + std::to_wstring(i) + L"]: " + book->pages[i].name +
                   L" seg=" + std::to_wstring(static_cast<int>(book->pages[i].seg)) +
                   L" num=" + std::to_wstring(book->pages[i].number) + L"\n";
        }
        log += L"toc: " + std::to_wstring(book->toc.size()) + L"\n";
        for (size_t i = 0; i < book->toc.size(); ++i) {
            const auto& e = book->toc[i];
            log += L"toc[" + std::to_wstring(i) + L"]: depth=" + std::to_wstring(e.depth) +
                   L" page=" + std::to_wstring(e.page) +
                   L" target=" + std::to_wstring(i < book->tocTarget.size() ? book->tocTarget[i] : -1) +
                   L" title=" + e.title + L"\n";
        }
        std::vector<uint8_t> first;
        bool ok = book->ReadPage(0, first);
        log += L"page0_read: " + std::wstring(ok ? L"ok" : L"FAIL") +
               L" bytes=" + std::to_wstring(first.size()) + L"\n";
        if (!ok) rc = 3;
    }
    WriteLogFile(logPath, log);
    return rc;
}

// ---------- --health：无界面体检 ----------
int RunHealthMode(const wchar_t* path, const wchar_t* logPath) {
    HealthReport rep = RunHealthCheck(path);
    std::wstring log;
    log += L"source_ok: " + std::wstring(rep.sourceOk ? L"1" : L"0") + L"\n";
    log += L"is_zip: " + std::wstring(rep.isZip ? L"1" : L"0") + L"\n";
    log += L"pages: " + std::to_wstring(rep.pageCount) + L"\n";
    log += L"issues: " + std::to_wstring(rep.issues.size()) + L"\n";
    for (size_t i = 0; i < rep.issues.size(); ++i) {
        const auto& it = rep.issues[i];
        log += L"issue[" + std::to_wstring(i) + L"]: kind=" +
               std::to_wstring(static_cast<int>(it.kind)) +
               L" fixable=" + (it.fixable ? L"1" : L"0") +
               L" info=" + (it.informational ? L"1" : L"0") + L" detail=" + it.detail + L"\n";
    }
    log += L"renames: " + std::to_wstring(rep.renames.size()) + L"\n";
    for (size_t i = 0; i < rep.renames.size(); ++i) {
        const auto& rp = rep.renames[i];
        log += L"rename[" + std::to_wstring(i) + L"]: " + rp.from + L" -> " + rp.to +
               L" conflict=" + (rp.conflict ? L"1" : L"0") + L"\n";
    }
    WriteLogFile(logPath, log);
    return rep.sourceOk ? 0 : 2;
}

// ---------- --export：无界面整本转 PDF ----------
int RunExportMode(const wchar_t* pkgPath, const wchar_t* outPdf, const wchar_t* logPath) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
#ifndef UVZ_NO_PDFWINRT
    RegisterWinRtPdfRenderer(); // PDF 页渲染走 Windows.Data.Pdf（不可用时优雅降级）
#endif
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                     IID_PPV_ARGS(&g_wic));
    std::wstring err;
    auto book = OpenBook(pkgPath, err);
    std::wstring log;
    int rc = 0;
    if (!book) {
        log += L"error: " + err + L"\n";
        rc = 2;
    } else {
        PdfExportOptions opt;
        opt.from = 0;
        opt.to = book->pages.size() - 1;
        opt.transcode = WicTranscodeToJpeg;
        if (ExportPdf(*book, outPdf, opt, err)) {
            log += L"export: ok pages=" + std::to_wstring(book->pages.size()) + L"\n";
        } else {
            log += L"error: " + err + L"\n";
            rc = 3;
        }
    }
    WriteLogFile(logPath, log);
    if (g_wic) {
        g_wic->Release();
        g_wic = nullptr;
    }
    CoUninitialize();
    return rc;
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int show) {
    g_inst = inst;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 4 && wcscmp(argv[1], L"--selftest") == 0) {
        int rc = RunSelfTest(argv[2], argv[3]);
        LocalFree(argv);
        return rc;
    }
    if (argc >= 4 && wcscmp(argv[1], L"--health") == 0) {
        int rc = RunHealthMode(argv[2], argv[3]);
        LocalFree(argv);
        return rc;
    }
    if (argc >= 5 && wcscmp(argv[1], L"--export") == 0) {
        int rc = RunExportMode(argv[2], argv[3], argv[4]);
        LocalFree(argv);
        return rc;
    }
    if (argc >= 6 && wcscmp(argv[1], L"--ocrtest") == 0) {
        int rc = RunOcrTestMode(argv[2], argv[3], argv[4], argv[5],
                                argc >= 7 ? argv[6] : nullptr);
        LocalFree(argv);
        return rc;
    }
    if (argc >= 5 && wcscmp(argv[1], L"--nettoc") == 0) {
        int rc = RunNetTocMode(argv[2], argv[3], argv[4], argc >= 6 ? argv[5] : nullptr);
        LocalFree(argv);
        return rc;
    }

    // 单实例：文件关联双击、多次双击都只留一个窗口——第二个进程把书路径
    // 经 WM_COPYDATA 转发给首实例后退出（CLI 模式已在上面提前返回，不受影响）。
    // 互斥体由首实例持有直至进程退出（不 CloseHandle，有意为之）。
    HANDLE singleMutex = CreateMutexW(nullptr, FALSE, L"FolioZ-SingleInstance");
    if (singleMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = nullptr;
        for (int i = 0; i < 50 && !other; ++i) { // 首实例可能还在启动，等 5 秒
            other = FindWindowW(L"UvzReaderMain", nullptr);
            if (!other) Sleep(100);
        }
        if (other) {
            if (argc >= 2 && argv[1][0] != L'-') {
                COPYDATASTRUCT cds{};
                cds.dwData = kSingleInstanceMagic;
                cds.cbData = static_cast<DWORD>((wcslen(argv[1]) + 1) * sizeof(wchar_t));
                cds.lpData = argv[1];
                SendMessageW(other, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds));
            }
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
            LocalFree(argv);
            CloseHandle(singleMutex);
            return 0;
        }
        // 主窗口没找到（首实例还在启动或已异常）：兜底正常启动，不丢文件。
    }

    // 设置文件：exe 同目录 uvzreader.ini（便携口径，不写注册表）
    {
        wchar_t exePath[1024] = L"";
        GetModuleFileNameW(inst, exePath, static_cast<DWORD>(std::size(exePath)));
        std::wstring dir = exePath;
        size_t slash = dir.find_last_of(L"\\/");
        g_iniPath = (slash == std::wstring::npos ? std::wstring(L".") : dir.substr(0, slash)) +
                    L"\\uvzreader.ini";
    }
    g_set = LoadSettings(g_iniPath);
    g_mru = LoadMru(g_iniPath);
    g_bookmarks = LoadBookmarks(g_iniPath);
    g_passwords = LoadPasswords(g_iniPath);
    g_dispMode = g_set.displayMode;
    g_flipRTL = g_set.flipRTL;
    g_firstAlone = g_set.firstAlone;
    g_zoom = static_cast<ZoomMode>(g_set.zoomMode);
    g_customScale = g_set.customScalePct / 100.0;

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
#ifndef UVZ_NO_PDFWINRT
    RegisterWinRtPdfRenderer(); // PDF 页渲染走 Windows.Data.Pdf（不可用时优雅降级）
#endif
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                     IID_PPV_ARGS(&g_wic));
    Gdiplus::GdiplusStartupInput gdipInput;
    Gdiplus::GdiplusStartup(&g_gdiplusToken, &gdipInput, nullptr);
    INITCOMMONCONTROLSEX icc{sizeof(icc),
                             ICC_TREEVIEW_CLASSES | ICC_BAR_CLASSES | ICC_PROGRESS_CLASS |
                                 ICC_TAB_CLASSES};
    InitCommonControlsEx(&icc);
    g_uiFont = CreateUiFont(); // 统一 UI 字体（微软雅黑 UI 9pt 常规），进程级持有

    HICON appIcon = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(kAppIconId),
                                                  IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
    HICON appIconSm = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(kAppIconId),
                                                    IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                                    GetSystemMetrics(SM_CYSMICON), 0));
    WNDCLASSW wc{};
    wc.lpfnWndProc = MainProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"UvzReaderMain";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.hIcon = appIcon;
    RegisterClassW(&wc);
    WNDCLASSW vc{};
    vc.style = CS_HREDRAW | CS_VREDRAW; // 尺寸变更时整窗失效，与 WM_SIZE 里的 InvalidateRect 双保险
    vc.lpfnWndProc = ViewProc;
    vc.hInstance = inst;
    vc.lpszClassName = L"UvzReaderView";
    vc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&vc);
    WNDCLASSW tc{};
    tc.style = CS_HREDRAW | CS_VREDRAW;
    tc.lpfnWndProc = ThumbsProc;
    tc.hInstance = inst;
    tc.lpszClassName = L"UvzThumbs";
    tc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&tc);
    WNDCLASSW bc{};
    bc.style = CS_HREDRAW | CS_VREDRAW;
    bc.lpfnWndProc = BookTabsProc;
    bc.hInstance = inst;
    bc.lpszClassName = L"UvzBookTabs";
    bc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&bc);

    int wx = CW_USEDEFAULT, wy = CW_USEDEFAULT, ww = 1100, wh = 750;
    // 初始窗口状态（v1.4.1）：首启（无保存矩形）默认最大化；保存的
    // 矩形仅当仍在某台显示器的可见区内才采用（换显示器/拔副屏时回
    // 落默认矩形 + 最大化），判据在 viewlogic::DecideInitialShow。
    std::vector<WinRectI> mons;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
            MONITORINFO mi{sizeof(MONITORINFO)};
            if (GetMonitorInfoW(hm, &mi)) {
                auto* v = reinterpret_cast<std::vector<WinRectI>*>(lp);
                v->push_back(WinRectI{mi.rcMonitor.left, mi.rcMonitor.top,
                                      mi.rcMonitor.right - mi.rcMonitor.left,
                                      mi.rcMonitor.bottom - mi.rcMonitor.top});
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&mons));
    bool rectVis = g_set.hasWindowRect &&
                   RectVisibleOnAnyMonitor(
                       WinRectI{g_set.winX, g_set.winY, g_set.winW, g_set.winH}, mons);
    bool startMaximized =
        DecideInitialShow(g_set.hasWindowRect, g_set.maximized, rectVis) ==
        InitialShow::Maximized;
    if (rectVis) {
        wx = g_set.winX;
        wy = g_set.winY;
        ww = std::max(400, g_set.winW);
        wh = std::max(300, g_set.winH);
    }
    g_main = CreateWindowExW(0, L"UvzReaderMain", kAppTitle, WS_OVERLAPPEDWINDOW,
                             wx, wy, ww, wh, nullptr, BuildMenu(), inst, nullptr);
    if (!g_main) return 1;
    if (appIcon) SendMessageW(g_main, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(appIcon));
    if (appIconSm) SendMessageW(g_main, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(appIconSm));

    ACCEL accels[] = {
        {FCONTROL | FVIRTKEY, 'O', IDM_OPEN},
        {FCONTROL | FVIRTKEY, 'D', IDM_OPENFOLDER},
        {FCONTROL | FVIRTKEY, 'W', IDM_CLOSE},
        {FCONTROL | FVIRTKEY, 'Q', IDM_EXIT},
        {FCONTROL | FVIRTKEY, 'S', IDM_SAVEPAGE},
        {FCONTROL | FVIRTKEY, 'P', IDM_PRINT},
        {FVIRTKEY, VK_F11, IDM_FULLSCREEN},
        {FVIRTKEY, VK_ESCAPE, IDM_FSEXIT},
        {FCONTROL | FVIRTKEY, '0', IDM_FITPAGE},
        {FCONTROL | FVIRTKEY, '2', IDM_FITWIDTH},
        {FCONTROL | FVIRTKEY, '3', IDM_FITHEIGHT},
        {FCONTROL | FVIRTKEY, '4', IDM_ACTUAL},
        {FCONTROL | FVIRTKEY, 'M', IDM_ZOOMCUSTOM},
        {FCONTROL | FVIRTKEY, 'G', IDM_GOTO},
        {FVIRTKEY, VK_HOME, IDM_FIRST},
        {FVIRTKEY, VK_END, IDM_LAST},
        {FVIRTKEY, VK_PRIOR, IDM_PREV},
        {FVIRTKEY, VK_NEXT, IDM_NEXT},
    };
    HACCEL hacc = CreateAcceleratorTableW(accels, static_cast<int>(std::size(accels)));

    ShowWindow(g_main, startMaximized ? SW_SHOWMAXIMIZED : show);
    UpdateWindow(g_main);
#ifdef UVZ_ZOOM_PROBE
    ZoomProbeSample("wWinMain after ShowWindow");
#endif
    // 初始焦点显式归视图窗口：不给系统把焦点指派到工具栏控件（缩放组合
    // 框编辑部得焦点会自动全选文本）的机会；模态框关闭后的焦点恢复也
    // 只会回到这里（v1.3.0 焦点选区根治的源头一侧）。
    SetFocus(g_view);
#ifdef UVZ_ZOOM_PROBE
    ZoomProbeSample("wWinMain after SetFocus(view)");
#endif
    if (argc >= 2 && argv[1][0] != L'-') {
        OpenBookFromPath(argv[1]);
    } else if (g_set.restoreSession) {
        // v1.1.0 多书会话恢复：上次打开的一组书全部重开（文件已不存在/
        // 打开失败的静默跳过并从组里剔除），最后切到上次的活动书。
        SessionBooks sb = LoadSessionBooks(g_iniPath);
        if (!sb.paths.empty()) {
            for (const auto& p : sb.paths) {
                if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES)
                    OpenBookFromPath(p, -1, true);
            }
            if (!g_bookTabs.empty()) {
                int act = std::clamp(sb.active, 0, static_cast<int>(g_bookTabs.size()) - 1);
                SwitchBookTab(act);
            }
        } else if (!g_set.lastBook.empty() &&
                   GetFileAttributesW(g_set.lastBook.c_str()) != INVALID_FILE_ATTRIBUTES) {
            // 旧版单书会话（无 [Session] 记录时兼容）。
            OpenBookFromPath(g_set.lastBook,
                             g_set.restoreLastPage ? g_set.lastPage : 0);
        }
    }
    LocalFree(argv);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!TranslateAcceleratorW(g_main, hacc, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (g_wic) g_wic->Release();
    Gdiplus::GdiplusShutdown(g_gdiplusToken);
    CoUninitialize();
    return static_cast<int>(msg.wParam);
}
