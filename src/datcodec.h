#pragma once
// DatCodec：BookContents.dat / BookInfo.dat 的解析与写出。
// 严格按《dat 格式规格》（files/dat格式规格.md）实现；解析失败降级为「无目录」，不抛异常。
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct TocEntry {
    std::wstring title; // 字段 1：标题原文
    int depth = 1;      // 字段 2：深度 = 路径码长度 / 2（数字内容不解析）
    int page = 0;       // 字段 3：页码 atoi 原值（直指正文页号，规格第 6 节）
    int field5 = 0;     // 字段 5：存储值 = 原始值 - 1（语义未定，写出时 +1 还原）
    bool operator==(const TocEntry& o) const {
        return title == o.title && depth == o.depth && page == o.page && field5 == o.field5;
    }
};

struct BookContentsResult {
    bool ok = false; // false = 容器/解压失败，调用方降级为无目录
    std::vector<TocEntry> entries;
};

// data/len = BookContents.dat 整个文件的字节。
BookContentsResult ParseBookContents(const uint8_t* data, size_t len);

// 体检用诊断：区分「过短 / 解压失败 / 解出但无条目 / 正常」，out 同 ParseBookContents。
enum class ContentsDiag { Ok, TooShort, ZlibFail, Empty };
ContentsDiag DiagnoseBookContents(const uint8_t* data, size_t len, BookContentsResult& out);

// 写出：助手常量头（规格 1.3）+ zlib compress(GBK 文本)，行尾 CRLF。
std::vector<uint8_t> WriteBookContents(const std::vector<TocEntry>& entries);

// 给全部条目统一加页码偏移（钳到 >= 0）。目录预览框「写回」共用此一处：
// **只动 page，绝不碰 field5**——field5 是 PageType 存储值（真实书恒 5，
// 即原始值 6），与页码无关；v1.6.3 前预览写回误把 field5 改成页码，
// v1.6.4 起以此函数为唯一偏移实现并有往返测试守住。
void ApplyTocPageOffset(std::vector<TocEntry>& entries, int offset);

struct BookInfoData {
    // 文件顺序的键值对全集（含未知键，原样保留，规格 3.3）
    std::vector<std::pair<std::wstring, std::wstring>> kv;
    std::wstring Get(const std::wstring& key) const {
        for (const auto& p : kv)
            if (p.first == key) return p.second;
        return L"";
    }
    bool Has(const std::wstring& key) const {
        for (const auto& p : kv)
            if (p.first == key) return true;
        return false;
    }
};

// ---------- 目录树编辑（一期收尾「编辑目录」）：对扁平条目表的操作 ----------
// 子树 = 条目 i 起、后续深度 > depth(i) 的连续条目。返回子树尾后下标（exclusive）。
size_t TocSubtreeEnd(const std::vector<TocEntry>& e, size_t i);
// 同级交换：与上一个/下一个同深度兄弟的子树整体互换位置；无同级兄弟返回 false。
bool TocMoveUp(std::vector<TocEntry>& e, size_t i);
bool TocMoveDown(std::vector<TocEntry>& e, size_t i);
// 升/降级：整棵子树深度 -1（最低 1）/ +1（降级要求前面有条目可作父级）。
bool TocPromote(std::vector<TocEntry>& e, size_t i);
bool TocDemote(std::vector<TocEntry>& e, size_t i);
// 删除整棵子树。
void TocDeleteSubtree(std::vector<TocEntry>& e, size_t i);

// ---------- BookInfo 表单编辑（一期收尾） ----------
// 已知键（《dat 格式规格》3.2 的 16 键，表单顺序即此序）。
const std::vector<std::wstring>& KnownInfoKeys();
// 设键值：已有键原位改值（保序），没有则按已知键顺序插到合适位置（未知键原样保留）。
void InfoSetKey(BookInfoData& info, const std::wstring& key, const std::wstring& value);

BookInfoData ParseBookInfo(const uint8_t* data, size_t len);

// 写出 BookInfo.dat：GBK 编码、CRLF、单节 [General Information]，键序按 kv 原序
//（含未知键原样保留，规格 3.2/3.3）。
std::vector<uint8_t> WriteBookInfo(const BookInfoData& info);
