# FolioZ 架构与技术决策

FolioZ 是自研的 Windows 电子书阅读器，面向 UVZ/ZIP 图书包生态（兼容 PDG 散页）。本文记录当前架构与已落定的关键技术决策；格式细节见《dat 格式规格》，资源管理器集成见《资源管理器集成》。

## 产品定位

- 打开即读的扫描书阅读器：UVZ/ZIP 图书包、PDG 散页文件夹、PDF、多页 TIFF；集阅读、图像处理管线、OCR、包体检与修复于一体，单 exe 绿色运行。
- 不做联网书库/在线书城，不做 EPUB/MOBI 等重排版格式；联网功能仅有用户主动触发的「从网络获取书签」（按 SS 号取回目录）。

## 总体架构

纯 Win32 / C++，无 Qt 依赖；解码优先用系统组件：WIC 管 JPEG/PNG/TIFF，Windows.Data.Pdf 管 PDF 渲染，Windows 系统 OCR 兜底。构建为 clang-cl + MSVC STL + Windows SDK、CMake + Ninja（一键脚本 `build.sh`），目标系统 Windows 10/11。

主要模块（`src/`）：

- `booksource` / `mediasource`：开书——包与散页文件夹的页序列构建、单文件（PDF/TIFF）接入；
- `datcodec`：`BookContents.dat` / `BookInfo.dat` 编解码（口径见《dat 格式规格》）；
- `imgpipe`：图像处理管线（非破坏性、参数可调、实时预览、按书预设）；
- `ocrpipe` / `ocrort` / `ocrwinrt` / `ocrbatch` / `ocrpdf`：OCR 管线调度、组件包引擎、系统引擎、整本批量、可搜索 PDF 生成；
- `nettoc`：从网络获取书签；`pdfexport` / `pdfwinrt`：转 PDF 导出与 PDF 渲染；
- `health`：包体检与修复；
- `thumb/` / `thumbreg` / `fileassoc`：资源管理器缩略图、悬停信息与文件关联（见《资源管理器集成》）。

## 关键技术决策（已落定）

- **自研 Win32 路线**：不用 Qt（运行时体积与单 exe 目标冲突）；主程序单个 exe（约 2 MB），OCR 引擎与模型独立成组件包，不进主程序。
- **dat 格式定版**：`BookContents.dat` / `BookInfo.dat` 的字段格式已定版为《dat 格式规格》，阅读器、包体检、资源管理器插件三方共用同一口径。
- **图像处理管线**：开包/解码 → 处理管线 → 显示/打印/导出/OCR。含光照不均修正、自动纠斜、曲面展平、自动裁边、墨色加深、照片区保护、双页切分、色阶与曲线、自适应二值化；处理后可整本批量导出。
- **OCR 双引擎**：系统 OCR 零体积兜底；高精度走 PP-OCR 组件包（ONNX Runtime + PP-OCR 模型，约 19 MB，解压到程序旁 `ocrpack/` 即自动启用）。默认模型 **PP-OCRv4 mobile**，PP-OCRv5 mobile 为可选升级。支持忽略区域、目录页生成目录、批量暂停/续跑与断点恢复；产物为可搜索 PDF（图文双层）、jsonl、txt、md。
- **转 PDF 本地生成**：书签直接取包内 `BookContents.dat` 本地生成，不依赖外部服务。
- **资源管理器集成走独立 DLL**：封面缩略图与悬停书目信息由 `FolioZThumb.dll`（COM）提供，仅接管 `.uvz`；文件关联同为设置内开关，均默认关。
- **产品名**：FolioZ。
