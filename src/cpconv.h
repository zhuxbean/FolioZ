#pragma once
// 文本编码转换：生态内多字节文本（GBK / UTF-8）<-> UTF-16。
// 读入口径见《dat 格式规格》第 4 节：GBK 优先 + UTF-8 嗅探；写出统一 GBK。
#include <cstdint>
#include <string>
#include <vector>

// 多字节字节流 -> UTF-16。若字节流通过严格 UTF-8 校验且含多字节序列，
// 按 UTF-8 解（助手现行写出的 UTF-8 文件走这条）；否则按 GBK(CP936) 解。
std::wstring DecodeText(const uint8_t* data, size_t len);
inline std::wstring DecodeText(const std::vector<uint8_t>& v) {
    return DecodeText(v.data(), v.size());
}

// UTF-16 -> GBK 字节（不可表示字符替换为 '?'）
std::string EncodeGbk(const std::wstring& s);

// UTF-16 -> UTF-8（日志输出用）
std::string EncodeUtf8(const std::wstring& s);
