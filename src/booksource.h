#pragma once
// BookSource：统一「书」抽象（UVZ/ZIP 包、PDG 散页文件夹）；页码 N 指正文段 %06d 为 N 的页，不叠加前置段。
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

    // 无需解码的页尺寸（PDF 按 MediaBox×渲染 DPI 推算）；返回 true 时不触发 ReadPage 渲染。
    virtual bool ProbePageSize(size_t /*seqIndex*/, int& /*outW*/, int& /*outH*/) {
        return false;
    }

    // 页图 DPI：PDF 为 150 渲染 DPI，图像页由文件元数据定；基类不提供时由 WIC 探查。
    virtual bool ProbePageDpi(size_t /*seqIndex*/, double& /*outX*/, double& /*outY*/) {
        return false;
    }

    // 页像素走异步渲染时，视图不走同步 ReadPage（导出/打印仍走同步）。
    virtual bool AsyncRenderBacked() { return false; }

    // 提交异步渲染，完成回调 notify(cookie)，结果经 PdfAsyncTake 取走；返回 0 = 不可用。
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

// 打开一本书：目录 -> 散页文件夹，文件按扩展名分发；失败返回 nullptr 并填 err。
std::unique_ptr<Book> OpenBook(const std::wstring& path, std::wstring& err);

// ZipCrypto 加密包：依次试 passwords；全落空置 passwordRequired/passwordFailed，密码为窄字节串（本地代码页）。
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
