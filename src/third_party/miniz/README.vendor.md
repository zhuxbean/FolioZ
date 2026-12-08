# miniz（vendored）

- 版本：miniz 3.0.2（官方 release 的 amalgamated 单文件版：miniz.c 322,549 B + miniz.h 71,120 B，文件头内部注释为 3.0.0 系）
- 来源：GitHub 官方仓库 richgel999/miniz，release 附件 miniz-3.0.2.zip（https://github.com/richgel999/miniz/releases/download/3.0.2/miniz-3.0.2.zip），2026-12-04 取回，未作任何修改（同目录 LICENSE 为其原文，public domain / Unlicense）
- 用途：ZIP 读取（mz_zip_reader，STORE/DEFLATE）、zlib compress/uncompress（DatCodec 的 BookContents.dat 容器）
- 注意：miniz 不支持 ZipCrypto 解密；加密条目用 mz_zip_reader_is_file_encrypted 检出后明确报错（密码表功能在后续块实现）
