#pragma once
// ViewLogic：可测纯逻辑（双页配对、分段跳转、设置 INI、MRU、手动书签），与 GUI 解耦。
#include <array>
#include <set>
#include <string>
#include <vector>

#include "booksource.h" // PageRef / SegKind

// ---------- 高 DPI 度量缩放 ----------
// 基线 96 DPI：物理像素 = round(v × dpi / 96)（与 MulDiv 同口径）；main.cpp 的 Scale() 走此函数。页面缩放百分比不经此函数。
int DpiScaleValue(int v, int dpi);

// ---------- 双页配对 ----------
// 双页分组：firstAlone=true 时第 0 页单独成组，其余 (1,2)(3,4)…；false 时 (0,1)(2,3)…。
int DualGroupCount(int pageCount, bool firstAlone);
int DualGroupOfPage(int pageIndex, bool firstAlone);          // 页 -> 组号（0 起）
int DualGroupStartPage(int group, bool firstAlone);           // 组号 -> 组首个页下标
std::vector<int> DualGroupPages(int group, int pageCount, bool firstAlone); // 组内页（1 或 2 个）

// ---------- 右下角图片读数 ----------
// 「首显页」：单页布局=cur 本人；双页布局=cur 所在对开组的组首个页（阅读序优先）；非法返回 -1。
int FirstShownPage(int cur, int pageCount, bool dualLayout, bool firstAlone);
// 读数文案：seq=页图在全书图片序列中的序号（1 起），total=图片总数；hasDims 时尾随两空格 + W*H；非法返回空串。
std::wstring FormatImageReadout(int seq, int total, int w, int h, bool hasDims);
std::wstring FormatImageReadout(int seq, int total, int w, int h, bool hasDims,
                                double dpiX, double dpiY);
// 直接解析源图像字节的 DPI（JPEG JFIF/EXIF、PNG pHYs、TIFF IFD）：找到真实值（>0）才返回 true，未找到返回 false；无 DPI 时读数显示 "-"。
bool ParseImageDpiFromBytes(const std::vector<uint8_t>& bytes, double& dpiX, double& dpiY);

// ---------- 剪贴板导入 ----------
// 解析显SS「复制书籍信息」剪贴板文本：认 `字段名：值` 与 bookinfo.dat 的 `字段名=值` 两种格式，只认每行第一个分隔符；键值 trim，空行/节头/空值行忽略。
// 键按映射表换成 FolioZ 键后用 InfoSetKey 写进 out（未知键原样追加）；返回识别到的键名（出现顺序、去重）。
// 放 viewlogic 而非 datcodec：缩略图 DLL 只链 datcodec，不链 viewlogic。
// 内容提要写回前折成单行：BookInfo.dat 值内不得含 CR/LF（\r\n 与单独 \r/\n 各折成一个空格）。
std::wstring FlattenBookInfoValue(const std::wstring& v);
std::vector<std::wstring> ParseClipboardBookInfo(const std::wstring& text, BookInfoData& out);
// 书标签悬停提示：书名截 200 字、路径截 400 字（超出加省略号）；调用方用 std::wstring 拼接，禁止定长缓冲拼用户字符串。
std::wstring BuildTabTooltip(const std::wstring& title, const std::wstring& path);

// ---------- 分段跳转 ----------
// 8 段（SegKind 0..7）各自第一页的页序列下标；书中无该段时为 -1。
std::array<int, 8> SegmentFirstPages(const std::vector<PageRef>& pages);
const wchar_t* SegmentName(int seg); // SegKind -> 中文段名

// ---------- 目录树前置段条目合成 ----------
// 前置条目只在显示层合成（封面/书名/版权/前言/目录），绝不写回 dat、不混入 g_book->toc。
struct FrontTocItem {
    std::wstring label;
    int seg;
};
// 规则：SegKind 0..4 中实际有该段（first[seg] >= 0）且 dat 顶层无同名标题的，依次合成；标签用合成短名。
std::vector<FrontTocItem> PlanFrontTocItems(const std::array<int, 8>& first,
                                            const std::set<std::wstring>& topTitles);

// ---------- 设置（INI） ----------
struct ReaderSettings {
    bool hasWindowRect = false;
    int winX = 0, winY = 0, winW = 1100, winH = 750;
    bool maximized = false;
    int toolbarIconSize = 24; // 16 / 24 / 32 三档
    int displayMode = 0;      // 布局×滚动组合：0 单页+翻页 1 双页+翻页 2 单页+连续 3 双页+连续
    bool flipRTL = false;     // 双页右起翻页
    bool firstAlone = true;   // 双页第一页单独显示
    int zoomMode = 0;         // 0 适合页面 1 适合宽度 2 适合高度 3 实际大小 4 自定义
    int customScalePct = 100;
    bool showToolbar = true;
    bool showStatus = true;
    bool showPanel = true;
    int panelTab = 0; // 0 目录 1 缩略图 2 书签
    bool restoreSession = true;  // 启动时恢复上次会话
    bool restoreLastPage = true; // 打开书时回到该书上次页码
    std::wstring lastBook;       // 会话：上次打开的书
    int lastPage = 0;            // 会话：上次页（页序列下标）
    bool pipeOn = false; // 图像处理全局开关
    int alphaBg = 0;             // 二期：强制透明显示底：0 棋盘格 1 白 2 灰 3 黑
    bool tocShowPage = false; // 目录树节点后显示目标页码（默认关）
    std::wstring hiddenTbCmds; // 工具栏隐藏按钮的命令 ID（逗号分隔，空=全显示）
    int ocrVariant = 0; // OCR 引擎变体偏好（0=自动）
    bool explorerShell = false;  // 资源管理器集成：UVZ 封面缩略图 + 悬停书目信息（默认关）
    bool fileAssoc = false;      // 文件关联：.uvz 双击用 FolioZ 打开（默认关）
};

ReaderSettings LoadSettings(const std::wstring& iniPath);
// Save* 全系返回成败：false=至少一项写入失败，调用方须给用户可见反馈。
bool SaveSettings(const std::wstring& iniPath, const ReaderSettings& s);

// 每本书的上次页码（[LastPages] 节，键 = 书绝对路径）；无记录返回 -1。
int LoadBookLastPage(const std::wstring& iniPath, const std::wstring& bookPath);
bool SaveBookLastPage(const std::wstring& iniPath, const std::wstring& bookPath, int page);

// ---------- 图像处理预设（按书持久化） ----------
// 按书预设存 [PipeBooks] 节（键 = 书绝对路径，与 LastPages 同一口径）；无记录返回空串。
std::string LoadPipePresetForBook(const std::wstring& iniPath, const std::wstring& bookPath);
bool SavePipePresetForBook(const std::wstring& iniPath, const std::wstring& bookPath,
                           const std::string& sig);
// 缺省预设（「存为缺省」写入，新书无按书记录时套用）；无记录返回空串。
std::string LoadPipeDefault(const std::wstring& iniPath);
bool SavePipeDefault(const std::wstring& iniPath, const std::string& sig);

// ---------- OCR 忽略区域（按书持久化） ----------
// [OcrIgnore] 节（键=书绝对路径），值=源页千分比矩形串（格式见 ocrbatch.h）；无记录返回空串。
std::wstring LoadOcrIgnoreForBook(const std::wstring& iniPath, const std::wstring& bookPath);
bool SaveOcrIgnoreForBook(const std::wstring& iniPath, const std::wstring& bookPath,
                          const std::wstring& rects);

// ---------- Zip 密码表（[Passwords] 节，明文存储） ----------
std::vector<std::wstring> LoadPasswords(const std::wstring& iniPath);
bool SavePasswords(const std::wstring& iniPath, const std::vector<std::wstring>& pwds);
// 追加到密码表（已存在则不动，返回 false；新增返回 true）。
bool AddPassword(std::vector<std::wstring>& pwds, const std::wstring& pwd);

// ---------- 打印页集与版式 ----------
enum class PrintRangeMode { All, Current, Range };
enum class PrintParity { Both, Odd, Even }; // 奇/偶按 1 起页码计
// 计算要打印的页序列下标（0 起，升序）。范围自动夹紧到 [0, total)。
std::vector<int> ComputePrintPages(int total, PrintRangeMode mode, int current,
                                   int from1, int to1, PrintParity parity);
struct PrintRect {
    int x = 0, y = 0, w = 0, h = 0;
};
// 一张纸的第 slot 个版位（twoUp=false 时为整幅可用区）：可用区=纸面内缩 margin；2 拼版按长边二等分，版位间留 gap。
PrintRect PrintSlotRect(int paperW, int paperH, int margin, bool twoUp, int slot, int gap);
// 把 imgW×imgH 等比适配进 slot（居中）。
PrintRect PrintFitRect(int imgW, int imgH, const PrintRect& slot);

// ---------- 工具栏缩放组合框（Acrobat 式） ----------
// 下拉预设档（%，升序 9 档）；模式项（实际大小/适合页面等）走菜单命令，不在此列。
extern const int kZoomComboPresets[];
extern const int kZoomComboPresetCount;
// 视图缩放比的唯一实现：zoomMode 0 适页 1 适宽 2 适高 3 实际大小 4 自定义；连续滚动时适页/适高退化为适宽；内容尺寸 <=0 返回 1.0；结果不夹取（调用方夹到 [0.02, 8.0]）。
double ComputeZoomScale(int zoomMode, bool contScroll, int vw, int vh,
                        int contentW, int contentH, double customScale);
// 有效缩放比 -> 组合框显示百分比（四舍五入到整数）；非正值按 100。
int ZoomDisplayPct(double scale);
// 百分比 -> 自定义缩放比；pct 先夹到 [25, 400]。
double ZoomScaleForPct(int pct);
// 组合框键入解析：允许前后空白与一个尾随 %；其余须全为数字；成功时 outPct 夹到 [25, 400]。
bool ParseZoomPctInput(const std::wstring& text, int& outPct);
// 焦点选区判据：程序性焦点带来的自动全选须清掉，用户点入/键入带来的保留；editFocused=复查时编辑部是否仍有焦点，userTouched=本轮焦点内有无用户交互。
bool ZoomFocusClearSel(bool editFocused, bool userTouched);

// ---------- 缩放框显示/编辑状态机 ----------
// 真机 comctl32 会在内部路径重置编辑部选区，外部清选区守不住；故常态自绘只读显示（真组合框隐藏），仅用户交互时短暂亮出。
// 不变量：State==Display 时真组合框必隐藏 → 选区无从显示。
enum class ZoomBoxState { Display, Edit, Drop };
enum class ZoomBoxEvent {
    ClickText,       // 点显示态的文字区 → 进编辑
    ClickChevron,    // 点显示态的箭头区 → 直接开下拉
    DropdownOpen,    // CBN_DROPDOWN（编辑态点箭头也会触发）
    SelCommit,       // CBN_SELCHANGE（下拉选中提交）
    DropdownCloseIdle, // CBN_CLOSEUP 且无选中（Esc/点外关闭下拉）
    EditCommit,      // 编辑回车提交
    EditCancel,      // 编辑 Esc 取消
    FocusLost        // 组合框失焦（CBN_KILLFOCUS）
};
ZoomBoxState ZoomBoxTransition(ZoomBoxState s, ZoomBoxEvent e);

// ---------- 主窗口初始状态 ----------
struct WinRectI {
    int x = 0, y = 0, w = 0, h = 0;
};
// 保存的窗口矩形与任一显示器交叠宽 ≥100 且高 ≥60，即算可见。
bool RectVisibleOnAnyMonitor(const WinRectI& r, const std::vector<WinRectI>& monitors);
enum class InitialShow { Normal, Maximized };
// 首启（无保存矩形）或矩形已不可见 → 最大化；保存过最大化 → 最大化；矩形仍可见 → 普通窗口恢复。
InitialShow DecideInitialShow(bool hasSavedRect, bool savedMaximized, bool savedRectVisible);

// ---------- 连续滚动锚点补偿 ----------
// 重排布局时保持锚点页屏幕位置不动：锚点页=旧布局中第一个底边越过旧滚动位置的页；返回新 scrollY，无锚点返回 -1。
struct AnchorPlaced {
    int page = 0;
    int y = 0; // 内容坐标（未缩放）
    int h = 0;
};
double AnchorScrollY(const std::vector<AnchorPlaced>& oldLayout, double oldScale,
                     double oldScrollY, const std::vector<AnchorPlaced>& newLayout,
                     double newScale);

// ---------- 多书会话 ----------
// 上次打开的一组书（[Session] 节：Count/Active/Book0..，顺序 = 标签顺序）。
struct SessionBooks {
    std::vector<std::wstring> paths;
    int active = 0; // 活动书下标（钳制到 [0, paths.size())，空组时为 0）
};
bool SaveSessionBooks(const std::wstring& iniPath, const std::vector<std::wstring>& paths,
                      int active);
SessionBooks LoadSessionBooks(const std::wstring& iniPath);
// 路径判重键：绝对路径 + 全小写 + 反斜杠统一 + 去尾部分隔符（盘根除外）。
std::wstring NormalizePathKey(const std::wstring& path);

// ---------- MRU（最近打开） ----------
struct MruList {
    static const size_t kMax = 10;
    std::vector<std::wstring> items; // 新在前
    void Add(const std::wstring& path); // 去重后置顶，超出上限截断
    void Remove(const std::wstring& path);
    void Clear() { items.clear(); }
};
MruList LoadMru(const std::wstring& iniPath);
bool SaveMru(const std::wstring& iniPath, const MruList& mru);

// ---------- 手动书签（按书持久化） ----------
struct BookmarkItem {
    std::wstring bookPath; // 书绝对路径（隔离键）
    int page = 0;          // 页序列下标（0 起）
    std::wstring name;
};
std::vector<BookmarkItem> LoadBookmarks(const std::wstring& iniPath);
// 先探写 Count 成功才清整段重写：INI 不可写时旧书签原样保留、返回 false，绝不先删后写。
bool SaveBookmarks(const std::wstring& iniPath, const std::vector<BookmarkItem>& items);
// 同书同页已有书签则只更新名字（返回 false）；否则追加（返回 true）。
bool UpsertBookmark(std::vector<BookmarkItem>& items, const BookmarkItem& bm);
bool RemoveBookmarkAt(std::vector<BookmarkItem>& items, size_t index);
// 某本书的全部书签在 items 中的下标（保持原顺序）。
std::vector<size_t> BookmarkIndicesForBook(const std::vector<BookmarkItem>& items,
                                           const std::wstring& bookPath);
