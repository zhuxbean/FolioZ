#include "zipcrypto.h"

#include <cstring>

namespace {
uint32_t Crc32Byte(uint32_t crc, uint8_t b) {
    // ZipCrypto 密钥调度用的是原始 CRC 表更新（无进出取反）：
    // k' = table[(k ^ b) & 0xFF] ^ (k >> 8)。mz_crc32 是 zlib 口径
    //（入口/出口各取反一次），换算关系 raw(k,b) = ~mz_crc32(~k,&b,1)。
    // （条目的 CRC32 校验本身仍用 zlib 口径的 mz_crc32，与中央目录一致。）
    return ~static_cast<uint32_t>(mz_crc32(~crc, &b, 1));
}
} // namespace

void ZipCryptoKeys::Init(const char* password, size_t len) {
    k0 = 0x12345678u;
    k1 = 0x23456789u;
    k2 = 0x34567890u;
    for (size_t i = 0; i < len; ++i) Update(static_cast<uint8_t>(password[i]));
}

void ZipCryptoKeys::Update(uint8_t plain) {
    k0 = Crc32Byte(k0, plain);
    k1 = k1 + (k0 & 0xFFu);
    k1 = k1 * 134775813u + 1u;
    k2 = Crc32Byte(k2, static_cast<uint8_t>(k1 >> 24));
}

void ZipCryptoKeys::Decrypt(uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        uint8_t plain = static_cast<uint8_t>(data[i] ^ MagicByte());
        Update(plain);
        data[i] = plain;
    }
}

void ZipCryptoKeys::Encrypt(uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        uint8_t plain = data[i];
        data[i] = static_cast<uint8_t>(plain ^ MagicByte());
        Update(plain);
    }
}

bool ZipCryptoDecryptPayload(const uint8_t* data, size_t len, const std::string& password,
                             std::vector<uint8_t>& outPlain) {
    if (len < 12) return false;
    std::vector<uint8_t> buf(data, data + len);
    ZipCryptoKeys keys;
    keys.Init(password.data(), password.size());
    keys.Decrypt(buf.data(), buf.size());
    outPlain.assign(buf.begin() + 12, buf.end());
    return true;
}

void ZipCryptoEncryptPayload(const uint8_t* data, size_t len, const std::string& password,
                             uint8_t checkByte, uint8_t headerFill,
                             std::vector<uint8_t>& outCipher) {
    outCipher.assign(12, headerFill);
    outCipher[11] = checkByte;
    outCipher.insert(outCipher.end(), data, data + len);
    ZipCryptoKeys keys;
    keys.Init(password.data(), password.size());
    keys.Encrypt(outCipher.data(), outCipher.size());
}

ZipExtractError ExtractZipEntry(const uint8_t* zipBytes, size_t zipLen,
                                const mz_zip_archive_file_stat& st,
                                const std::string& password, std::vector<uint8_t>& out) {
    out.clear();
    // 本地头：签名 4 + 26 字节定长，之后是文件名/扩展字段。
    uint64_t ofs = st.m_local_header_ofs;
    if (ofs + 30 > zipLen) return ZipExtractError::Corrupt;
    const uint8_t* lh = zipBytes + ofs;
    if (lh[0] != 0x50 || lh[1] != 0x4B || lh[2] != 0x03 || lh[3] != 0x04)
        return ZipExtractError::Corrupt;
    auto rd16 = [&](size_t at) {
        return static_cast<uint32_t>(lh[at]) | (static_cast<uint32_t>(lh[at + 1]) << 8);
    };
    // WinZip AES 加密的条目在扩展字段里带 0x9901 标记（本地头与中央目录
    // 各一份，这里查本地头这份）——与 ZipCrypto 是两套算法，明确判不支持。
    if (st.m_is_encrypted) {
        const uint8_t* extra = lh + 30 + rd16(26);
        size_t extraLen = rd16(28);
        for (size_t p = 0; p + 4 <= extraLen;) {
            uint32_t tag = static_cast<uint32_t>(extra[p]) |
                           (static_cast<uint32_t>(extra[p + 1]) << 8);
            uint32_t sz = static_cast<uint32_t>(extra[p + 2]) |
                          (static_cast<uint32_t>(extra[p + 3]) << 8);
            if (tag == 0x9901) return ZipExtractError::Unsupported;
            p += 4 + sz;
        }
    }
    uint64_t dataOfs = ofs + 30 + rd16(26) + rd16(28);
    uint64_t compSize = st.m_comp_size;
    if (dataOfs + compSize > zipLen) return ZipExtractError::Corrupt;
    const uint8_t* comp = zipBytes + dataOfs;
    size_t compLen = static_cast<size_t>(compSize);

    std::vector<uint8_t> plain;
    if (st.m_is_encrypted) {
        if (password.empty()) return ZipExtractError::NeedPassword;
        if (!ZipCryptoDecryptPayload(comp, compLen, password, plain))
            return ZipExtractError::Corrupt;
    } else {
        plain.assign(comp, comp + compLen);
    }

    if (st.m_method == 0) {
        out = std::move(plain);
    } else if (st.m_method == 8) {
        out.assign(static_cast<size_t>(st.m_uncomp_size), 0);
        if (!out.empty()) {
            mz_stream strm{};
            if (mz_inflateInit2(&strm, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK)
                return ZipExtractError::Corrupt;
            strm.next_in = plain.data();
            strm.avail_in = static_cast<unsigned int>(plain.size());
            strm.next_out = out.data();
            strm.avail_out = static_cast<unsigned int>(out.size());
            int rc = mz_inflate(&strm, MZ_FINISH);
            uint64_t produced = strm.total_out;
            mz_inflateEnd(&strm);
            if (rc != MZ_STREAM_END && rc != MZ_OK) {
                // 密码错误时压缩流多半在此崩坏——但判据以 CRC 为准，这里
                // 区分不了「流坏」与「密码错」，统一按 BadPassword 上报给
                // 加密条目、Corrupt 给未加密条目（未加密走不到这条路）。
                return st.m_is_encrypted ? ZipExtractError::BadPassword
                                         : ZipExtractError::Corrupt;
            }
            out.resize(static_cast<size_t>(produced));
        }
    } else {
        return ZipExtractError::Unsupported;
    }
    if (out.size() != st.m_uncomp_size)
        return st.m_is_encrypted ? ZipExtractError::BadPassword : ZipExtractError::Corrupt;
    mz_ulong crc = mz_crc32(0, out.data(), out.size());
    if (static_cast<mz_ulong>(st.m_crc32) != crc)
        return st.m_is_encrypted ? ZipExtractError::BadPassword : ZipExtractError::Corrupt;
    return ZipExtractError::None;
}
