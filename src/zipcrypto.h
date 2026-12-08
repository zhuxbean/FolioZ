#pragma once
// ZipCrypto（传统 PKZIP 流密码）加解密 + 按 stat 从整包字节抽取条目。
// miniz 不支持加密条目解压，阅读/成员读取遇到加密包时走这里：
// 本地头定位 -> （加密则）解密压缩流 -> inflate/直拷 -> CRC32 定案校验。
// 密码对错的最终判据是解出数据的 CRC32 与中央目录一致（头部校验字节
// 只有 1/256 误报率且数据描述符文件的校验字节是时间高字节，不单独作准）。
#include <cstdint>
#include <string>
#include <vector>

#include "miniz.h"

// ZipCrypto 密钥流（加/解密共用：update 永远喂明文字节）。
struct ZipCryptoKeys {
    uint32_t k0 = 0x12345678u, k1 = 0x23456789u, k2 = 0x34567890u;
    void Init(const char* password, size_t len);
    uint8_t MagicByte() const {
        uint32_t t = (k2 & 0xFFFFu) | 2u;
        return static_cast<uint8_t>((t * (t ^ 1u)) >> 8);
    }
    void Update(uint8_t plain);
    // 就地解密一段密文（out 与 in 可同缓冲）。
    void Decrypt(uint8_t* data, size_t len);
    // 就地加密一段明文。
    void Encrypt(uint8_t* data, size_t len);
};

// 解密一个完整的加密条目载荷（12 字节加密头 + 密文）。
// checkByte = 加密头最后一字节的期望值（通常为 CRC 高字节）；仅作快速
// 判错参考，函数本身不因它失败——返回 false 仅当长度不足 12。
// out 返回去掉加密头的明文（仍是压缩态，若条目为 deflate）。
bool ZipCryptoDecryptPayload(const uint8_t* data, size_t len, const std::string& password,
                             std::vector<uint8_t>& outPlain);

// 加密（供测试夹具与写出加密夹具包）：headerFill 填充加密头前 11 字节，
// 第 12 字节由调用方给 checkByte。out = 12 字节头 + 密文。
void ZipCryptoEncryptPayload(const uint8_t* data, size_t len, const std::string& password,
                             uint8_t checkByte, uint8_t headerFill,
                             std::vector<uint8_t>& outCipher);

enum class ZipExtractError { None, NeedPassword, BadPassword, Corrupt, Unsupported };

// 从整包字节按中央目录 stat 抽取一个条目（未加密或 ZipCrypto；方法 0/8）。
// password 为窄字节串（调用方按本地代码页从宽字符转换）。
ZipExtractError ExtractZipEntry(const uint8_t* zipBytes, size_t zipLen,
                                const mz_zip_archive_file_stat& st,
                                const std::string& password, std::vector<uint8_t>& out);
