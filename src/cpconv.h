#pragma once
// 文本编码转换（GBK / UTF-8 <-> UTF-16）：读入 GBK 优先 + UTF-8 嗅探，写出统一 GBK。
#include <cstdint>
#include <string>
#include <vector>

// 多字节 -> UTF-16：严格 UTF-8 校验通过且含多字节序列时按 UTF-8 解，否则按 GBK(CP936) 解。
std::wstring DecodeText(const uint8_t* data, size_t len);
inline std::wstring DecodeText(const std::vector<uint8_t>& v) {
    return DecodeText(v.data(), v.size());
}

// UTF-16 -> GBK 字节（不可表示字符替换为 '?'）
std::string EncodeGbk(const std::wstring& s);

// UTF-16 -> UTF-8（日志输出用）
std::string EncodeUtf8(const std::wstring& s);
