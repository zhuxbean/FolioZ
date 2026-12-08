#pragma once
// NetToc：按 SS 号从超星书目服务（cat2xml）获取目录，转换为 BookContents 条目。
//
// 协议定案（2026-12-05，抓包＋活体实证）：
//   GET http://path.ssreader.com/cat/cat2xml.dll?kid={kid}&a={a}
//   a   = MD5(SS + "f0^u94*#cD1k") 的大写十六进制（SS 的纯函数、无时效）
//   kid = SS 的 pdgpath 式路径混淆串：SS 逐字成项、第 3/7 位各插一个 '\'
//         （共 10 项），每项字符码 + 偏移 K 后拼两位十六进制，中间 7 个
//         字节为任意填充，末字节 = K 本人；服务端减末值解出 SS。
//   无 Cookie / 会话要求；kid 每次现造即可（K 随机或固定均可）。
//
// 响应（实测字节）：`<?xml version="1.0" encoding="UTF-8"?>` + <treeview>，
// <tree> 为分组节点（自带 Caption/PageNumber，子级嵌套其中），<node> 为
// 叶子；字段 id/Caption/PageNumber/InsertPageNumber/PageType。
// PageNumber 为书目记录的正文页号，与 BookContents 第 3 字段同口径
// （直指正文页号、不叠加前置段——样本书的 11 条与来源程序界面逐条
// 一致为旁证），原值直用；与具体书页序的偏移由预览框「页码偏移」对冲。
//
// 失败形态（服务端不给报错文案，必须靠形态区分）：
//   HTTP 200 + 0 字节        -> 参数校验未过（a 错/缺、kid 解不出合法 SS）
//   HTTP 200 + 空 <treeview> -> SS 合法但该书无目录数据（67 B）
//   HTTP 200 + XML 正文      -> 成功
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

// treeview XML -> 目录条目（文档序、深度 = 嵌套层级自 1 起、
// field5 = PageType - 1，与 DatCodec 存储口径一致）。解析失败返回 false。
bool NetTocParseXml(const std::vector<uint8_t>& body, std::vector<TocEntry>& entries);

enum class NetTocStatus {
    Ok,           // 拿到非空目录
    EmptyToc,     // 空 treeview：该书无目录数据
    AuthFail,     // 200 + 0 字节：参数校验未过
    HttpError,    // 非 200
    NetworkError, // 连接/DNS/超时/被取消等传输层失败
    BadResponse,  // 200 但内容不是可解析的 treeview XML
};

// 把一次 HTTP 响应分类（纯函数）：Ok 时 entries 为解析出的条目；
// EmptyToc 时 entries 为空。状态码与失败形态的对应见文件头。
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

// 同步执行获取（阻塞调用方线程）：构造 URL -> WinHTTP GET -> 分类解析。
// 返回 result.status == NetTocStatus::Ok。
bool NetTocRunFetch(NetTocFetchJob& job);
// 请求取消：置标志并关闭会话句柄，使阻塞中的传输调用立即失败返回；
// 被取消的任务结果为 NetworkError，调用方以 job.cancel != 0 区分「用户取消」。
void NetTocCancelFetch(NetTocFetchJob& job);
