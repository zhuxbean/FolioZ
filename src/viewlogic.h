#pragma once
// ViewLogic：一期第三块的可测纯逻辑——双页配对、分段跳转映射、
// 设置 INI 读写、MRU、手动书签持久化。与 GUI 解耦，供原生测试直接调用。
#include <array>
#include <set>
#include <string>
#include <vector>

#include "booksource.h" // PageRef / SegKind

// ---------- 高 DPI 度量缩放 ----------
// 设计基线 96 DPI：物理像素 = round(v × dpi / 96)（四舍五入，与 Win32
// MulDiv 同口径）。main.cpp 的 Scale() 即走此函数——单一缩放入口，
// 原生测试覆盖的即是实码。页面缩放百分比是内容缩放，不经此函数。
int DpiScaleValue(int v, int dpi);

// ---------- 双页配对 ----------
// 双页模式把页序列切成组：firstAlone=true 时第 0 页单独成组，其余 (1,2)(3,4)…
// firstAlone=false 时 (0,1)(2,3)…。单页模式每页一组（调用方区分，这里只管双页规则）。
int DualGroupCount(int pageCount, bool firstAlone);
int DualGroupOfPage(int pageIndex, bool firstAlone);          // 页 -> 组号（0 起）
int DualGroupStartPage(int group, bool firstAlone);           // 组号 -> 组首个页下标
std::vector<int> DualGroupPages(int group, int pageCount, bool firstAlone); // 组内页（1 或 2 个）

// ---------- 右下角图片读数（v1.6.2，对照原版） ----------
// 「首显页」：单页布局（含单页连续）= cur 本人；双页布局（含双页连续）
// = cur 所在对开组的组首个页（阅读序）。原版取对开的左页——左起装订时
// 组首即左页；右起装订时组首在右侧槽位，仍取组首（阅读序优先）。
// cur/pageCount 非法（无书、越界）返回 -1。
int FirstShownPage(int cur, int pageCount, bool dualLayout, bool firstAlone);
// 读数文案：seq = 当前页图在全书图片序列中的序号（1 起，含封面/书名/
// 目录等全部段），total = 全书图片总数；hasDims 时尾随两空格 + W*H
// （该页图原生像素尺寸，原版同式样）；v1.6.7 起 hasDpi 时再尾随
// 两空格 + DPI 段（X==Y 显示「300 DPI」，不一致显示「300x299 DPI」）。
// DPI 段只在 hasDims 时出现；无密度元数据时整段不出现（不占位）。
// seq/total 非法返回空串。
std::wstring FormatImageReadout(int seq, int total, int w, int h, bool hasDims,
                                int dpiX, int dpiY, bool hasDpi);

// ---------- 页图密度（DPI）元数据解析（v1.6.7） ----------
// 只读文件头部元数据，不解码像素。各格式口径：
// - JPEG：JFIF APP0 的 density（unit=1 即 DPI；unit=2 为每厘米，
//   ×2.54 取整）；JFIF 无绝对密度（unit=0）或缺失时看 EXIF APP1 的
//   XResolution/YResolution；两者都有绝对值时 JFIF 优先（业内常规）。
// - PNG：pHYs（unit=1 时为 pixels/meter，DPI = ppm × 0.0254 取整）。
// - TIFF：XResolution/YResolution（RATIONAL），按 ResolutionUnit
//   换算（2=英寸直接用，3=厘米 ×2.54；单位标签缺失时按 TIFF/EXIF
//   规范缺省作英寸；单位=1（无绝对单位）视为无密度）。
// - BMP：BITMAPINFOHEADER 的 ppm 字段，同 PNG 换算。
// X 有值而 Y 缺失时 Y 取 X（TIFF/EXIF 的通行解释）。换算后四舍五入，
// 落在 [1, 100000] 之外视为无效。无任何密度元数据返回 false——
// 调用方据此整段不显示 DPI，绝不估算、不借用默认值。
bool ParseImageDensity(const uint8_t* data, size_t size, int& dpiX, int& dpiY);
// TIFF 多帧版：沿 IFD 链走到第 frameIndex 帧（0 起）取其密度；
// EXIF 块即单帧 TIFF 结构，ParseImageDensity 内部按 frame 0 调用。
bool ParseTiffDensity(const uint8_t* data, size_t size, int frameIndex,
                      int& dpiX, int& dpiY);

// ---------- 状态栏读数分栏几何（v1.6.7） ----------
// 第 3 栏（右下角读数）的起始边界：读数文字在栏内为左对齐绘制，
// 故按实测文字宽反算——start + textInset + textWidth + rightMargin
// == statusWidth 时文字右端恰贴状态栏右缘内侧 rightMargin 处。
// 窄窗口下限：start 不得小于 minStart（= 第 2 栏右界 + 最小间距，
// 保前三栏不被挤没；此时文字向右溢出至右缘，优先保右贴齐与前栏）。
// textWidth<=0（无读数）按 0 计；statusWidth<=0 返回 0。
int StatusReadoutPartStart(int statusWidth, int minStart, int textWidth,
                            int textInset, int rightMargin);
// 书标签悬停提示文案：书名 + 换行 + 全路径。书名（来自书文件，无长度
// 约束）截 200 字、路径截 400 字（超出加省略号）——调用方据此用
// std::wstring 拼接，禁止再拿定长缓冲 swprintf_s 拼用户字符串
// （v1.6.2 定案的 UCRT 约束违反类，v1.6.4 修 A3 时抽为纯函数）。
std::wstring BuildTabTooltip(const std::wstring& title, const std::wstring& path);

// ---------- 分段跳转 ----------
// 8 段（SegKind 0..7）各自第一页的页序列下标；书中无该段时为 -1。
std::array<int, 8> SegmentFirstPages(const std::vector<PageRef>& pages);
const wchar_t* SegmentName(int seg); // SegKind -> 中文段名

// ---------- 目录树前置段条目合成（v1.6.6） ----------
// 原版的目录树会在 dat 条目之前按段结构合成「封面/书名/
// 版权/前言/目录」前置条目（dat 本身不含这些条目）。FolioZ 同样只在显示
// 层合成（BuildTree），绝不写回 dat、不混入 g_book->toc。
// 一条待合成的前置条目：树标签（原版短名）+ 段号（SegKind 0..4）。
struct FrontTocItem {
    std::wstring label;
    int seg;
};
// 纯函数：由各段第一页（SegmentFirstPages 结果，源页下标，-1 = 无该段）
// 与 dat 顶层（深度 1）标题集合决定要合成哪些前置条目。规则：SegKind
// 0..4 中书里实际有该段（first[seg] >= 0）且 dat 顶层无同名标题的，
// 依次合成；标签用原版短名（与 SegmentName 的「书名页/版权页」不同）。
std::vector<FrontTocItem> PlanFrontTocItems(const std::array<int, 8>& first,
                                            const std::set<std::wstring>& topTitles);

// ---------- 设置（INI） ----------
struct ReaderSettings {
    bool hasWindowRect = false;
    int winX = 0, winY = 0, winW = 1100, winH = 750;
    bool maximized = false;
    int toolbarIconSize = 24; // 16 / 24 / 32（Judy 规格三档）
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
    bool pipeOn = false;         // 二期：图像处理全局开关
    int alphaBg = 0;             // 二期：强制透明显示底：0 棋盘格 1 白 2 灰 3 黑
    bool tocShowPage = false;    // 一期收尾：目录树节点后显示目标页码（v1.6.6 起默认关，与原版一致）
    std::wstring hiddenTbCmds;   // 一期收尾：工具栏隐藏按钮的命令 ID（逗号分隔，空 = 全显示）
    int ocrVariant = 0;          // 三期：OCR 引擎变体偏好（OcrVariantPref 的 int 值，0=自动）
};

ReaderSettings LoadSettings(const std::wstring& iniPath);
// v1.6.4（C1）起 Save* 全系返回成败：INI 不可写时不再静默丢失，调用方
// 须接住返回值给用户可见反馈。false = 至少一项写入失败。
bool SaveSettings(const std::wstring& iniPath, const ReaderSettings& s);

// 每本书的上次页码（[LastPages] 节，键 = 书绝对路径）；无记录返回 -1。
int LoadBookLastPage(const std::wstring& iniPath, const std::wstring& bookPath);
bool SaveBookLastPage(const std::wstring& iniPath, const std::wstring& bookPath, int page);

// ---------- 二期：图像处理预设（序列化串，格式见 imgpipe PipeParams::Signature） ----------
// 按书预设存 [PipeBooks] 节（键 = 书绝对路径，与 LastPages 同一口径）；无记录返回空串。
std::string LoadPipePresetForBook(const std::wstring& iniPath, const std::wstring& bookPath);
bool SavePipePresetForBook(const std::wstring& iniPath, const std::wstring& bookPath,
                           const std::string& sig);
// 缺省预设（「存为缺省」写入，新书无按书记录时套用）；无记录返回空串。
std::string LoadPipeDefault(const std::wstring& iniPath);
bool SavePipeDefault(const std::wstring& iniPath, const std::string& sig);

// ---------- 三期：OCR 忽略区域（按书持久化） ----------
// [OcrIgnore] 节（键 = 书绝对路径），值 = 源页千分比矩形串
// （格式见 ocrbatch.h 的 FormatIgnoreRects）；无记录返回空串。
std::wstring LoadOcrIgnoreForBook(const std::wstring& iniPath, const std::wstring& bookPath);
bool SaveOcrIgnoreForBook(const std::wstring& iniPath, const std::wstring& bookPath,
                          const std::wstring& rects);

// ---------- Zip 密码表（[Passwords] 节，明文存储，与原版口径一致） ----------
std::vector<std::wstring> LoadPasswords(const std::wstring& iniPath);
bool SavePasswords(const std::wstring& iniPath, const std::vector<std::wstring>& pwds);
// 追加到密码表（已存在则不动，返回 false；新增返回 true）。
bool AddPassword(std::vector<std::wstring>& pwds, const std::wstring& pwd);

// ---------- 打印页集与版式（一期收尾） ----------
enum class PrintRangeMode { All, Current, Range };
enum class PrintParity { Both, Odd, Even }; // 奇/偶按 1 起页码计
// 计算要打印的页序列下标（0 起，升序）。范围自动夹紧到 [0, total)。
std::vector<int> ComputePrintPages(int total, PrintRangeMode mode, int current,
                                   int from1, int to1, PrintParity parity);
struct PrintRect {
    int x = 0, y = 0, w = 0, h = 0;
};
// 一张纸的第 slot 个版位（twoUp=false 时恒为整幅可用区）。可用区为纸面
// [0,0,paperW,paperH] 内缩 margin 后的矩形；2 拼版按纸面长边方向二等分，
// 两版位间留 gap。
PrintRect PrintSlotRect(int paperW, int paperH, int margin, bool twoUp, int slot, int gap);
// 把 imgW×imgH 等比适配进 slot（居中，不放大超过原尺寸由调用方决定，此处只等比）。
PrintRect PrintFitRect(int imgW, int imgH, const PrintRect& slot);

// ---------- 工具栏缩放组合框（Acrobat 式） ----------
// 下拉预设档（%，升序 9 档）；列表尾部的模式项（实际大小/适合页面/适合
// 宽度/适合高度）走既有菜单命令 IDM_ACTUAL/IDM_FITPAGE/...，不在此列。
extern const int kZoomComboPresets[];
extern const int kZoomComboPresetCount;
// 视图缩放比的唯一实现（main.cpp RebuildLayout 与测试共用同一口径）：
// zoomMode 0 适合页面 1 适合宽度 2 适合高度 3 实际大小 4 自定义；
// 连续滚动时适页/适高无语义，退化为适宽。内容尺寸 <=0 时返回 1.0；
// 结果不夹取（调用方按既有口径夹到 [0.02, 8.0]）。
double ComputeZoomScale(int zoomMode, bool contScroll, int vw, int vh,
                        int contentW, int contentH, double customScale);
// 有效缩放比 -> 组合框显示百分比（四舍五入到整数）；非正值按 100。
int ZoomDisplayPct(double scale);
// 百分比 -> 自定义缩放比（预设档/键入提交的状态机落点：自定义模式 +
// 此 scale）；pct 先夹到 [25, 400]。
double ZoomScaleForPct(int pct);
// 组合框键入解析：允许前后空白与一个尾随 %（% 前可有空白）；其余必须
// 全为数字。成功返回 true 且 outPct 已夹到 [25, 400]；非法返回 false。
bool ParseZoomPctInput(const std::wstring& text, int& outPct);
// 缩放组合框编辑部获得焦点后的选区处置判据（v1.3.0）：组合框会在编辑部
// 获得焦点时自动全选文本，而焦点可能由程序性路径到达（启动指派、模态
// 框关闭后的焦点恢复）——那种全选必须清掉；用户点入/键入带来的焦点则
// 保留全选（点入即可键入覆盖，Acrobat 口径）。editFocused = 复查时刻
// 编辑部是否仍持有焦点；userTouched = 本轮焦点内编辑部收到过用户交互
// （鼠标按下/按键，或焦点到达瞬间 Tab/鼠标键处于按下态）。
bool ZoomFocusClearSel(bool editFocused, bool userTouched);

// ---------- 缩放框显示/编辑状态机（v1.4.1 兜底形态） ----------
// 背景：真机 comctl32 组合框会在内部路径上（重新）置上编辑部选区，
// v1.2.0 同步清选区、v1.3.0 焦点路径延迟清两版外部修法均未守住
// （Wine 的 comctl 不实现该内部行为，状态级探针下全生命周期选区恒
// 为空——分歧在控件内部）。兜底：常态为自绘只读显示（无编辑部、无
// 选区概念，真组合框隐藏），仅用户主动交互时短暂亮出真组合框。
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

// ---------- 主窗口初始状态（v1.4.1） ----------
struct WinRectI {
    int x = 0, y = 0, w = 0, h = 0;
};
// 保存的窗口矩形是否在任一显示器上有足够可见面积（标题栏可抓取）：
// 与每块显示器的交叠宽 ≥100 且高 ≥60 即算可见。
bool RectVisibleOnAnyMonitor(const WinRectI& r, const std::vector<WinRectI>& monitors);
enum class InitialShow { Normal, Maximized };
// 首启（无保存矩形）→ 最大化（Judy 每版换新目录放 exe，INI 全新，
// 首启默认即她的实际体验）；保存过最大化 → 最大化；保存矩形仍可见
// → 普通窗口恢复矩形；矩形已不可见（换显示器等）→ 回落最大化。
InitialShow DecideInitialShow(bool hasSavedRect, bool savedMaximized, bool savedRectVisible);

// ---------- 连续滚动锚点补偿 ----------
// 连续模式下重排布局（页尺寸估计被实测值修正、缓存命中来源切换、窗口
// 尺寸变化等）时，保持锚点页的屏幕位置不动：锚点页 = 旧布局中第一个
// 底边越过旧滚动位置的页。返回重排后应设的 scrollY（像素）；无锚点
// （旧布局为空 / 未滚动 / 锚点页在新布局中消失）返回 -1 = 不补偿。
struct AnchorPlaced {
    int page = 0;
    int y = 0; // 内容坐标（未缩放）
    int h = 0;
};
double AnchorScrollY(const std::vector<AnchorPlaced>& oldLayout, double oldScale,
                     double oldScrollY, const std::vector<AnchorPlaced>& newLayout,
                     double newScale);

// ---------- 多书会话（v1.1.0 底部标签栏） ----------
// 上次打开的一组书（[Session] 节：Count/Active/Book0..，顺序 = 标签顺序）。
struct SessionBooks {
    std::vector<std::wstring> paths;
    int active = 0; // 活动书下标（钳制到 [0, paths.size())，空组时为 0）
};
bool SaveSessionBooks(const std::wstring& iniPath, const std::vector<std::wstring>& paths,
                      int active);
SessionBooks LoadSessionBooks(const std::wstring& iniPath);
// 路径判重键：绝对路径 + 全小写 + 反斜杠统一 + 去尾部分隔符（盘根除外）。
// 同一本书经不同写法（相对路径/大小写/尾随斜杠）打开时归一为同一键。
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
// 失败保护：先探写 Count 成功才清整段重写——INI 完全不可写时旧书签
// 原样保留、返回 false，绝不先删后写把用户积累数据带走（v1.6.4 B1）。
bool SaveBookmarks(const std::wstring& iniPath, const std::vector<BookmarkItem>& items);
// 同书同页已有书签则只更新名字（返回 false）；否则追加（返回 true）。
bool UpsertBookmark(std::vector<BookmarkItem>& items, const BookmarkItem& bm);
bool RemoveBookmarkAt(std::vector<BookmarkItem>& items, size_t index);
// 某本书的全部书签在 items 中的下标（保持原顺序）。
std::vector<size_t> BookmarkIndicesForBook(const std::vector<BookmarkItem>& items,
                                           const std::wstring& bookPath);
