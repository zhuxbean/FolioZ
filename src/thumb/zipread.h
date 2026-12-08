#pragma once
// thumb 共享的包读取层：随机读中央目录 + 单条目抽取（miniz 解压/ZipCrypto），
// 按《dat 格式规格》第 5 节 8 段规则挑封面、按基名找 BookInfo.dat，
// ZipCrypto 加密条目用密码表（uvzreader.ini [Passwords]，与主程序同口径）试解。
// 只读、不写盘、不联网、不弹界面；任何损坏都返回 false，绝不抛异常。
// v3.1.1：不再整包读入——大包（>512 MB）以前因整包上限直接放弃、只显示
// 通用图标；现只读 EOCD + 中央目录（KB 级）再抽取所需单条目。
// 旧整包读入（ReadStreamFully/ReadFileFully + ListZipMembers/
// ExtractMemberBytes）只保留作回退：流不可 Seek、或随机读失败时用，
// 仍受 512 MB 上限约束。本层不依赖 BookSource（DLL 不链主程序逻辑），
// 封面段规则是 BookSource::AssembleBook / ClassifyPage 的同口径复刻
//（见 zipread.cpp）。
#include <cstdint>
#include <string>
#include <vector>

#include <windows.h>

#include <objidl.h> // IStream

// 整包读入回退路径的上限（Explorer 进程里要快、要稳；超大包直接放弃）。
// 随机读主路径不受此限（中央目录 + 单条目才进内存）。
inline constexpr size_t kThumbMaxPackageBytes = 512u * 1024u * 1024u;
// 单条目解压上限（封面 / BookInfo 都是小文件；超限视为损坏）。
inline constexpr size_t kThumbMaxEntryBytes = 64u * 1024u * 1024u;

struct ZipMemberInfo {
    std::string name; // 原始成员名（'/' 分隔，zip 内存储的字节原样）
    uint32_t index = 0; // 中央目录顺序号
    bool encrypted = false;
    uint64_t compSize = 0;
    uint64_t uncompSize = 0;
    uint64_t localHeaderOfs = 0; // 局部头在包内的偏移（随机读抽取用）
    uint16_t method = 0; // 0 stored / 8 deflate（其余方法抽取时拒绝）
    uint32_t crc = 0;
};

// ---------- 随机读字节源（只 Seek+Read，不整包加载） ----------
// 字节源不拥有流/文件句柄之外的资源；ReadAt 必须读满 len 才返回 true。
class ZipByteSource {
public:
    virtual ~ZipByteSource() = default;
    virtual uint64_t Size() const = 0; // 0 = 未知（不可 Seek 时）
    virtual bool Seekable() const = 0;
    virtual bool ReadAt(uint64_t ofs, void* buf, size_t len) = 0;
};

// 文件路径字节源（CreateFileW + SetFilePointerEx；常规文件恒可 Seek）。
class FileZipSource : public ZipByteSource {
public:
    explicit FileZipSource(const std::wstring& path);
    ~FileZipSource() override;
    uint64_t Size() const override { return size_; }
    bool Seekable() const override { return handle_ != INVALID_HANDLE_VALUE; }
    bool ReadAt(uint64_t ofs, void* buf, size_t len) override;

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    uint64_t size_ = 0;
};

// IStream 字节源（IStream::Seek + Read；构造时探 Seek 能力并取长度）。
class StreamZipSource : public ZipByteSource {
public:
    explicit StreamZipSource(IStream* stream);
    uint64_t Size() const override { return size_; }
    bool Seekable() const override { return seekable_; }
    bool ReadAt(uint64_t ofs, void* buf, size_t len) override;

private:
    IStream* stream_ = nullptr; // 不拥有（调用方持有）
    uint64_t size_ = 0;
    bool seekable_ = false;
};

// 打开包：解析 EOCD（含 Zip64）+ 中央目录，填 members；
// 不是 ZIP、损坏、多盘包、成员数超限都返回 false。
// 只读目录区（KB 级），不读条目数据。
bool OpenZipPackage(ZipByteSource* src, std::vector<ZipMemberInfo>& members);

// 按成员取条目字节（只读该条目局部头 + 压缩数据）：未加密直接解压；
// 加密条目用 passwords 依次试解，CRC 定案（与 zipcrypto.cpp
// ExtractZipEntry 同口径）；AES 加密条目返回 false。
// 单条目解压上限 kThumbMaxEntryBytes；压缩数据异常大时也拒绝。
bool ExtractMemberFromSource(ZipByteSource* src, const ZipMemberInfo& member,
                             const std::vector<std::string>& passwords,
                             std::vector<uint8_t>& out);

// ---------- 回退路径：整包读入（流不可 Seek、或随机读失败时用） ----------
// IStream 全量读入内存（顺序读，不 Seek）；超限或读错返回 false。
bool ReadStreamFully(IStream* stream, std::vector<uint8_t>& out);
// 整文件读入内存（infotip 用 IPersistFile/IInitializeWithFile 给的是路径）。
bool ReadFileFully(const std::wstring& path, std::vector<uint8_t>& out);

// 列出包内全部成员（miniz 中央目录）；不是 ZIP 返回 false。
bool ListZipMembers(const uint8_t* zipBytes, size_t zipLen,
                    std::vector<ZipMemberInfo>& out);

// 按成员取条目字节：未加密直接解压；加密条目用 passwords 依次试解，
// CRC 定案（与 zipcrypto.cpp ExtractZipEntry 同口径）；
// AES 加密条目返回 false（暂不支持，与主程序同口径）。
bool ExtractMemberBytes(const uint8_t* zipBytes, size_t zipLen,
                        const ZipMemberInfo& member,
                        const std::vector<std::string>& passwords,
                        std::vector<uint8_t>& out);

// 密码表：DLL/程序目录下的 uvzreader.ini [Passwords] 节（Count + P0..），
// 与主程序 LoadPasswords 同口径；宽串转本地代码页窄串（ZipCrypto 按字节口径）。
std::vector<std::string> LoadThumbPasswords();

// DLL/程序所在目录（DllMain 登记的模块句柄优先，否则取当前进程 exe 目录）。
void SetThumbModuleInstance(HINSTANCE hInst);
std::wstring ThumbDataDir();

// 封面挑选：按 8 段顺序（cov/bok/leg/fow/!/正文/att/bac），段内按序号升序，
// cov002 移到末尾（与 BookSource::AssembleBook 同口径）；
// 返回 false = 包内无页图。
bool PickCoverMember(const std::vector<ZipMemberInfo>& members, ZipMemberInfo& out);

// BookInfo.dat 成员查找（基名不分大小写 == "bookinfo.dat"）。
bool FindBookInfoMember(const std::vector<ZipMemberInfo>& members, ZipMemberInfo& out);

// 供测试用的页名分类：与 BookSource::ClassifyPage 同口径
//（6 字符词干：cov/bok/leg/fow/att/bac + 3 位序号；'!' + 5 位序号为目录段；
// 6 位全数字为正文；其余非法；须带扩展名，词干大小写不敏感）。
// seg 取值 0..7（cov/bok/leg/fow/!/正文/att/bac）。
bool ClassifyThumbPageName(const std::string& baseName, int& seg, int& num);
