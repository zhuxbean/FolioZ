#pragma once
// NetToc：按 SS 从超星 cat2xml 取目录，转 BookContents 条目。
// GET http://path.ssreader.com/cat/cat2xml.dll?kid={kid}&a={a}；a = MD5(SS + "f0^u94*#cD1k") 大写十六进制，无时效、无需 Cookie。
// kid：SS 逐字、第 3/7 位各插 '\' 共 10 项，每项字符码+偏移 K 拼两位十六进制，中间 7 字节任意填充，末字节 = K。
// 响应为 <treeview>（<tree> 分组、<node> 叶子）；PageNumber 直指正文页号，原值直用，偏移由预览框「页码偏移」对冲。
// 失败形态：200+0 字节 = 参数校验未过；200+空 <treeview> = 无目录数据；200+XML = 成功。
#include <cstdint>
#include <string>
#include <vector>

#include "datcodec.h" // TocEntry

// MD5（RFC 1321），输出 32 位小写十六进制。
std::string Md5Hex(const void* data, size_t len);
inline std::string Md5Hex(const std::string& s) { return Md5Hex(s.data(), s.size()); }

// SS 合法性：非空、全为数字、长度 ≤16（生态内实际为 8 位）。
bool NetTocValidSs(const std::string& ss);

// kid 生成（确定性版，测试用）：filler 为中间 7 个填充字节值。
std::string NetTocKid(const std::string& ss, uint8_t k, const uint8_t filler[7]);
// kid 生成（现造版）：K 与填充取自进程内伪随机流（服务端只认解出的 SS）。
std::string NetTocKidRandom(const std::string& ss);
// a = MD5(SS + 盐）大写十六进制。
std::string NetTocA(const std::string& ss);
// 完整请求 URL（主入口 path.ssreader.com）。
std::string NetTocUrl(const std::string& ss, const std::string& kid);

// treeview XML -> 目录条目（深度自 1 起，field5 = PageType - 1）；解析失败返回 false。
bool NetTocParseXml(const std::vector<uint8_t>& body, std::vector<TocEntry>& entries);

enum class NetTocStatus {
    Ok,           // 拿到非空目录
    EmptyToc,     // 空 treeview：该书无目录数据
    AuthFail,     // 200 + 0 字节：参数校验未过
    HttpError,    // 非 200
    NetworkError, // 连接/DNS/超时/被取消等传输层失败
    BadResponse,  // 200 但内容不是可解析的 treeview XML
};

// 把 HTTP 响应分类（纯函数）；失败形态见文件头。
NetTocStatus NetTocParseResponse(long httpStatus, const std::vector<uint8_t>& body,
                                   std::vector<TocEntry>& entries);

// 页码偏移（预览框写回同口径：结果钳到 ≥0）。
void NetTocApplyOffset(std::vector<TocEntry>& entries, int offset);

struct NetTocFetchResult {
    NetTocStatus status = NetTocStatus::NetworkError;
    long httpStatus = 0;
    unsigned long sysError = 0; // 传输层失败时的 WinHTTP/Win32 错误码
    size_t bodyBytes = 0;
    std::string url; // 实际发出的请求 URL（含本次现造的 kid），供日志核对
};

// 一次获取任务（工作线程跑 NetTocRunFetch，UI 线程可 NetTocCancelFetch）。
struct NetTocFetchJob {
    std::string ss;
    NetTocFetchResult result;
    std::vector<TocEntry> entries; // status == Ok 时有效
    void* session = nullptr;       // HINTERNET（fetch 线程置入；取消方经原子交换取走关闭）
    long cancel = 0;               // Interlocked 访问：非 0 = 已请求取消
};

// 同步获取（阻塞）：构造 URL -> WinHTTP GET -> 分类解析。
bool NetTocRunFetch(NetTocFetchJob& job);
// 请求取消：置标志并关闭会话句柄；结果为 NetworkError，以 job.cancel != 0 区分用户取消。
void NetTocCancelFetch(NetTocFetchJob& job);
