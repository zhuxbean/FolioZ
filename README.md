# FolioZ

轻量、快速的 Windows 电子书阅读器，面向 UVZ/ZIP 图书包生态：打开即读。

当前版本 **v3.1.6**，可从本仓库的 [Releases](https://github.com/zhuxbean/FolioZ/releases) 下载 `FolioZ.exe`（主程序）与 `FolioZThumb.dll`（资源管理器缩略图组件，可选）。纯 Win32 / C++ 实现，单文件绿色运行，无需安装。

## 支持格式

- **UVZ / ZIP 包**：内含 `BookContents.dat`（目录）与 `BookInfo.dat`（书目）的图书包，支持 ZipCrypto 加密包（密码表）。
- **PDF**：经 Windows 内置 PDF 渲染（WinRT）显示，支持页尺寸探测与导出。
- **TIFF**：多页 TIFF 单文件。
- **PDG 散页文件夹**：按段序（封面/书名页/版权页/前言/目录/正文/附属页/封底）组织的文件夹。

## 功能概览

- 多书标签页、会话恢复、每书书签与阅读位置记忆
- 单页/双页 × 翻页/连续 四种显示模式，PerMonitorV2 高 DPI
- 状态栏图片序号读数（当前页在全书图片序列中的序号 / 总数与页图原生像素尺寸）
- 图像处理管线：光照不均修正、自动纠斜、曲面展平（实验）、自动裁边、墨色加深、照片区保护、双页切分、色阶与曲线（Photoshop 式五参/锚点曲线）、OpenCV 式自适应阈值二值化等，含预设与逐项可调对话框
- OCR：本页/框选识别与整本批量 OCR（可暂停续跑、断点恢复），双引擎——Windows 系统 OCR 与组件包引擎（PP-OCR，另行下载放置于程序旁）；产物含可搜索 PDF（图文双层）、jsonl、txt、md；支持忽略区域与「目录页生成目录」（识别目录页后预览校订、写回 BookContents.dat）
- 从网络获取书签：按书的 SS 号从书目服务取回目录，预览校订后写回图书包（写回不生成备份文件）
- 包体检与修复、目录（BookContents.dat）编辑、BookInfo 表单/原文编辑——保存后原地刷新；BookInfo 编辑支持「从剪贴板导入」（粘贴详情页复制的书目文本自动填表）与内容提要通栏大框
- 导出 PDF、打印、另存页面图
- 资源管理器集成（可选，默认关）：`.uvz` 文件在资源管理器中显示封面缩略图，悬停显示书名/作者等书目信息；双击 `.uvz` 用 FolioZ 打开（单实例，新标签页，见 `docs/资源管理器集成.md`）

## 仓库结构

- `src/` — 全部源码（纯 Win32 / C++，无 Qt 依赖）；`src/third_party/miniz/` 为 vendored 的 miniz（public domain，许可见其目录内 LICENSE）；`src/third_party/onnxruntime/` 仅含 ONNX Runtime 的官方头文件，运行时在组件包中动态加载 `onnxruntime.dll`，不静态链接
- `docs/` — 《dat 格式规格》（`BookContents.dat` / `BookInfo.dat` 的定版规格）、《架构与技术决策》（总体架构与已落定的技术决策，即 `docs/开发计划_新版UVZ阅读器.md`）、《资源管理器集成》
- `samples/` — `test-wp0.uvz`：全合成的最小测试包（自制的目录、书目与标注页图），可直接用 FolioZ 打开验证
- `FolioZ.svg` — 程序图标的**矢量母版**（图标各档位帧均由它经渲染管线生产；工具栏图标的 SVG 源与渲染脚本在 `src/icons/`）
- `build.sh` — 一键构建脚本；`tools/` — 构建辅助脚本

## 构建

环境要点（Windows 目标，交叉构建亦可）：

- 编译器：clang-cl（LLVM 19 量级）+ MSVC STL + Windows SDK；CMake ≥ 3.20 + Ninja
- PDF 渲染与系统 OCR 需要 C++/WinRT 头文件；`tools/mkwinrtshadow.sh` 会预先为 `pdfwinrt.cpp` 与 `ocrwinrt.cpp` 生成大小写影子包含目录，缺失时自动降级（可打开 PDF 但不渲染页图、系统 OCR 引擎不可用）
- 一键构建：`bash build.sh`（工具链路径默认 `$HOME/workspace/build-env`，可用环境变量 `UVZ_BUILD_ENV` 覆盖），产物为 `dist/FolioZ.exe`，原生测试为 `build/uvztests.exe`
- 等价手动流程：`cmake -S src -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=<toolchain> -DCMAKE_BUILD_TYPE=Release && ninja -C build`
- OCR 组件包为可选的独立分发物（ONNX Runtime 运行时 + PP-OCR 模型），解压到程序旁的 `ocrpack/` 目录即被自动探测启用；不放组件包时仍可使用系统 OCR（取决于操作系统是否提供）

## 测试

`uvztests.exe <样本目录> <test-wp0.uvz 路径>`：样本目录需自备 `bookcontents_sample.dat`、`bookinfo_sample.dat` 两个 dat 样本（格式见 `docs/dat格式规格.md`，可用 `samples/test-wp0.uvz` 内的同名成员代替）；其余用例为自包含的合成数据（含虚构书目的网络目录解析样本）。

程序自带冒烟开关：`FolioZ.exe --selftest <图书包路径> <日志路径>`（无界面验读链，退出码 0 为通过）。

## 版权

By Brianvinzhu

Copyright © 2026 FolioZ. All rights reserved.

本项目代码以 MIT 协议授权（见仓库根目录 `LICENSE`）；`src/third_party/` 下第三方组件各自适用其许可。

## Code signing policy

Free code signing provided by [SignPath.io](https://about.signpath.io), certificate by [SignPath Foundation](https://signpath.org).

Team roles (GitHub repository zhuxbean/FolioZ):

- Authors (committers) and reviewers: the repository owner [zhuxbean](https://github.com/zhuxbean). Contributions from non-committers are reviewed by the owner before merging.
- Approvers for signing requests: [zhuxbean](https://github.com/zhuxbean) (repository owner).

Privacy policy: This program will not transfer any information to other networked systems unless specifically requested by the user or the person installing or operating it. (The only network features are user-initiated, e.g. fetching a book's table of contents from the public catalogue service.)
