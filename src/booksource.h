#pragma once
// BookSource：统一「书」抽象。本块实现两种来源：UVZ/ZIP 包、PDG 散页文件夹。
// 页序列按《dat 格式规格》第 5 节 8 段规则构建；目录页码 -> 页图映射按规格第 6 节
// 实测定案：页码 N = 正文段 %06d 号为 N 的那一页（不叠加前置段）。
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "datcodec.h"

enum class SegKind : int { Cov = 0, Bok, Leg, Fow, Toc, Body, Att, Bac };

struct PageRef {
    std::wstring name; // 成员名/文件名（含扩展名，展示用）
    SegKind seg = SegKind::Body;
    int number = 0; // 段内序号；正文段为文件名号本身
};

class Book {
public:
    virtual ~Book() = default;

    std::wstring title; // BookInfo 书名；无则由 OpenBook 回填为文件/文件夹名
    BookInfoData info;
    bool hasInfo = false;
    bool hasContentsDat = false; // 包内确有可解析的 BookContents.dat
    std::vector<PageRef> pages;  // 完整页序列（8 段顺序）
    std::vector<TocEntry> toc;   // 目录（解析所得，或无 dat 时的平铺回退）
    std::vector<int> tocTarget;  // 与 toc 等长：点击跳转的目标页序列下标，-1 = 不可达

    virtual bool ReadPage(size_t seqIndex, std::vector<uint8_t>& out) = 0;

    // 无需解码即可确定的页像素尺寸（PDF 按 MediaBox×渲染 DPI 推算）：
    // 返回 true 时布局探尺寸直接采用，绝不触发 ReadPage 渲染整页。
    virtual bool ProbePageSize(size_t /*seqIndex*/, int& /*outW*/, int& /*outH*/) {
        return false;
    }

    // 页图密度（DPI）元数据探查（v1.6.7，状态栏读数用）。三态：
    // - Unknown：本来源的 ReadPage 返回的是页图文件原始字节，调用方
    //   可自行按文件头解析（ZIP/文件夹来源的缺省口径）；
    // - Has：已从来源自身元数据取得密度（outDpiX/outDpiY 有效）；
    // - None：确定无密度可报——ReadPage 返回的是渲染/转码字节（其
    //   内嵌分辨率是转码参数而非文件元数据，报出来即编造），或来源
    //   自查后确认该页无密度标签。调用方不得再对该页字节做解析。
    enum class DensityProbe { Unknown, Has, None };
    virtual DensityProbe ProbePageDensity(size_t /*seqIndex*/, int& /*outDpiX*/,
                                          int& /*outDpiY*/) {
        return DensityProbe::Unknown;
    }

    // 本来源的页像素走异步渲染通道（视图先占位、完成回调后贴图）：
    // 返回 true 时视图层不调用同步 ReadPage 取图（导出/打印等非交互
    // 路径仍走同步 ReadPage）。
    virtual bool AsyncRenderBacked() { return false; }

    // 提交一页的异步渲染；完成时（任意线程）回调 notify(cookie)，
    // 结果经宿主的 take 通道取走（见 mediasource.h 的 PdfAsyncTake）。
    // 返回 0 = 通道不可用。
    virtual uint64_t RequestPageAsync(size_t /*seqIndex*/,
                                      void (* /*notify*/)(uint64_t)) {
        return 0;
    }

    // 正文号 -> 页序列下标；不存在返回 -1。
    int FindBodyPage(int bodyNumber) const {
        for (size_t i = 0; i < pages.size(); ++i)
            if (pages[i].seg == SegKind::Body && pages[i].number == bodyNumber)
                return static_cast<int>(i);
        return -1;
    }
};

// 打开一本书：path 为目录 -> 散页文件夹；为文件 -> 按扩展名分发
// （UVZ/ZIP 包、TIFF、PDF、DjVu，其余按 ZIP 试开）。
// 失败返回 nullptr，err 填用户可读的中文说明（不崩）。
std::unique_ptr<Book> OpenBook(const std::wstring& path, std::wstring& err);

// 带密码候选的打开（ZipCrypto 加密包）：依次用 passwords 试解探针条目，
// 命中即开。全部落空时 passwordRequired=true（passwordFailed 表示试过
// 候选但都不对），err 给出明确说明。密码为窄字节串（本地代码页口径）。
struct OpenBookOptions {
    std::vector<std::string> passwords;
    bool passwordRequired = false;
    bool passwordFailed = false;
    std::string usedPassword;
};
std::unique_ptr<Book> OpenBook(const std::wstring& path, std::wstring& err,
                               OpenBookOptions* opt);

// ---- 命名分类（规格第 5 节）：体检/修复与 BookSource 共用同一口径 ----
// baseName 为成员基名（含扩展名）。符合页图规则返回 true 并给出段与序号。
bool ClassifyPageName(const std::wstring& baseName, SegKind& seg, int& num);

enum class DatNameKind { None, Contents, ContentsAlt, Info };
DatNameKind ClassifyDatName(const std::wstring& baseName);

// 成员名 -> 基名（去掉 '/' 或 '\\' 之前的目录部分）。
std::wstring MemberBaseName(const std::wstring& name);
