// Windows.Data.Pdf 渲染服务（C++/WinRT，仅主程序链接）。
//
// 旧实现：每次渲染临时起一个工作线程做
// WinRT.get()，调用线程（UI 的 STA）join 等待。首个线程创建的
// PdfDocument 被缓存后由后续线程复用——跨线程复用把调用编组回已退出
// 的创建线程，永久阻塞；UI 线程又在 join 上等它，构成 AB-BA 跨线程
// 互等死锁（真机 Event 1002, HangType=Cross-thread：417 页 PDF 打开后
// 封面渲染成功、第二页起冻死）。
//
// 现架构（单向依赖，无环可死）：
// - 一条进程级专用渲染线程（懒启动，MTA），独占 PdfDocument 缓存：
// 文档只在这条线程上创建和使用，永不跨线程复用。
// - 所有 WinRT.get() 只出现在这条线程上；它从不等待本进程任何其他
// 线程（结果经事件/PostMessage 式回调送出，均为非阻塞投递）。
// - 同步通道（导出/打印/自检等非交互路径）：调用方在请求事件上等待；
// 等待带消息泵（MsgWaitForMultipleObjects），即便某种完成路径需要
// 调用方 STA 投递也能被泵到——等待方与渲染线程之间不存在互等。
// - 异步通道（视图/缩略图）：请求排队（可取消），完成后回调 notify
// （在渲染线程上调用，宿主只做 PostMessage），结果经 take 取走。
// 运行时不可用（如 Wine 无 WinRT PDF 运行时）时请求逐个失败返回，
// 书靠 mediasource 的结构解析照常打开。
#include "pdfwinrt.h"

#include <windows.h>

#include <winrt/windows.foundation.h>
#include <winrt/windows.data.pdf.h>
#include <winrt/windows.storage.h>
#include <winrt/windows.storage.streams.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "mediasource.h"

namespace {

// ---------- 渲染线程独占区（只在渲染线程上访问） ----------
struct DocCache {
std::wstring path;
winrt::Windows::Data::Pdf::PdfDocument doc{nullptr};
};
DocCache g_docCache;
bool g_apartmentOk = false;

bool RenderOnServiceThread(const std::wstring& path, int pageIndex, int destWidth,
std::vector<uint8_t>& out) {
using namespace winrt;
using namespace Windows::Data::Pdf;
using namespace Windows::Storage;
using namespace Windows::Storage::Streams;
if (!g_apartmentOk) return false;
PdfDocument doc{nullptr};
if (g_docCache.doc && g_docCache.path == path) doc = g_docCache.doc;
if (!doc) {
StorageFile file = StorageFile::GetFileFromPathAsync(hstring(path)).get();
doc = PdfDocument::LoadFromFileAsync(file).get();
g_docCache.path = path;
g_docCache.doc = doc;
}
if (pageIndex < 0 || static_cast<uint32_t>(pageIndex) >= doc.PageCount())
return false;
PdfPage page = doc.GetPage(static_cast<uint32_t>(pageIndex));
auto sz = page.Size();
double pageW = sz.Width > 0? sz.Width: 612.0;
double scale = static_cast<double>(destWidth) / pageW;
PdfPageRenderOptions opts;
opts.DestinationWidth(static_cast<uint32_t>(sz.Width * scale + 0.5));
opts.DestinationHeight(static_cast<uint32_t>(sz.Height * scale + 0.5));
InMemoryRandomAccessStream stream;
page.RenderToStreamAsync(stream, opts).get();
stream.Seek(0);
uint32_t len = static_cast<uint32_t>(stream.Size());
if (len == 0) return false;
Buffer buf(len);
stream.ReadAsync(buf, len, InputStreamOptions::None).get();
out.assign(buf.data(), buf.data() + buf.Length());
return!out.empty();
}

// ---------- 请求队列（任意线程投递，渲染线程消费） ----------
struct SyncSlot {
HANDLE doneEvent = nullptr; // 手动重置
bool ok = false;
std::vector<uint8_t> bytes;
};

struct Request {
uint64_t cookie = 0;
std::wstring path;
int pageIndex = 0;
int destWidth = 0;
bool droppable = false; // 视图请求可被 cancelPending 丢弃；同步请求永不丢
void (*notify)(uint64_t) = nullptr; // 异步完成回调（渲染线程上调用）
std::shared_ptr<SyncSlot> slot; // 同步请求的结果槽（notify 为空时用）
};

std::mutex g_qMu;
std::condition_variable g_qCv;
std::deque<Request> g_queue;
std::map<uint64_t, std::pair<bool, std::vector<uint8_t>>> g_completed; // cookie -> (ok, PNG)
uint64_t g_nextCookie = 1;
bool g_started = false;

void ServiceThreadMain() {
try {
winrt::init_apartment(winrt::apartment_type::multi_threaded);
g_apartmentOk = true;
} catch (...) {
g_apartmentOk = false; // 运行时不可用：后续请求逐个快速失败
}
for (;;) {
Request req;
{
std::unique_lock<std::mutex> lk(g_qMu);
g_qCv.wait(lk, [] { return!g_queue.empty();});
req = std::move(g_queue.front());
g_queue.pop_front();
}
std::vector<uint8_t> out;
bool ok = false;
try {
ok = RenderOnServiceThread(req.path, req.pageIndex, req.destWidth, out);
} catch (...) {
ok = false;
}
if (req.slot) {
req.slot->bytes = std::move(out);
req.slot->ok = ok;
SetEvent(req.slot->doneEvent);
} else {
{
std::lock_guard<std::mutex> lk(g_qMu);
g_completed[req.cookie] = {ok, std::move(out)};
}
if (req.notify) req.notify(req.cookie);
}
}
}

void EnsureServiceStarted() {
std::lock_guard<std::mutex> lk(g_qMu);
if (g_started) return;
g_started = true;
std::thread(ServiceThreadMain).detach();
}

uint64_t Enqueue(Request req) {
EnsureServiceStarted();
uint64_t cookie = 0;
{
std::lock_guard<std::mutex> lk(g_qMu);
cookie = g_nextCookie++;
req.cookie = cookie;
g_queue.push_back(std::move(req));
}
g_qCv.notify_one();
return cookie;
}

// 在请求事件上等待；带消息泵：等待期间照常处理本线程消息，既防 STA
// 投递型完成路径被堵，也让导出/打印进度框保持响应。无消息队列的线程
// （MsgWait 返回 WAIT_FAILED）退化为纯等待。
bool WaitSlotPumped(SyncSlot& slot) {
for (;;) {
DWORD r = MsgWaitForMultipleObjects(1, &slot.doneEvent, FALSE, INFINITE,
QS_ALLINPUT);
if (r == WAIT_OBJECT_0) return slot.ok;
if (r == WAIT_OBJECT_0 + 1) {
MSG m;
while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
TranslateMessage(&m);
DispatchMessageW(&m);
}
continue;
}
// WAIT_FAILED 等：本线程无消息队列，纯等待后返回。
WaitForSingleObject(slot.doneEvent, INFINITE);
return slot.ok;
}
}

// 同步钩子（PdfBook::ReadPage 用）：投递到渲染线程并等待结果。
// 等待对象只有渲染线程，而渲染线程永不等待调用方——单向依赖，无死锁环。
bool RenderHook(const std::wstring& path, int pageIndex, double, double, int destWidth,
std::vector<uint8_t>& out) {
auto slot = std::make_shared<SyncSlot>();
slot->doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
if (!slot->doneEvent) return false;
Request req;
req.path = path;
req.pageIndex = pageIndex;
req.destWidth = destWidth;
req.droppable = false;
req.slot = slot;
Enqueue(std::move(req));
bool ok = WaitSlotPumped(*slot);
CloseHandle(slot->doneEvent);
if (ok) out = std::move(slot->bytes);
return ok;
}

// 异步通道（视图用）：排队渲染，完成回调 notify，结果经 take 取走。
uint64_t AsyncRequest(const std::wstring& path, int pageIndex, int destWidth,
void (*notify)(uint64_t)) {
Request req;
req.path = path;
req.pageIndex = pageIndex;
req.destWidth = destWidth;
req.droppable = true;
req.notify = notify;
return Enqueue(std::move(req));
}

bool AsyncTake(uint64_t cookie, std::vector<uint8_t>& out) {
std::lock_guard<std::mutex> lk(g_qMu);
auto it = g_completed.find(cookie);
if (it == g_completed.end()) return false;
bool ok = it->second.first;
if (ok) out = std::move(it->second.second);
g_completed.erase(it);
return ok;
}

void AsyncCancelPending() {
std::lock_guard<std::mutex> lk(g_qMu);
std::deque<Request> kept;
for (auto& r: g_queue)
if (!r.droppable) kept.push_back(std::move(r));
g_queue = std::move(kept);
}

} // namespace

void RegisterWinRtPdfRenderer() {
RegisterPdfRenderer(RenderHook);
PdfAsyncHost host;
host.request = AsyncRequest;
host.take = AsyncTake;
host.cancelPending = AsyncCancelPending;
RegisterPdfAsyncHost(host);
}
