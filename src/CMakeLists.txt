cmake_minimum_required(VERSION 3.20)
project(uvzreader C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
# 函数级链接 + 链接期裁剪：vendored miniz 只保留实际用到的部分，守住体积红线
add_compile_options(/Gy /Gw)
add_link_options(/OPT:REF /OPT:ICF)

add_library(miniz STATIC third_party/miniz/miniz.c)
target_include_directories(miniz PUBLIC third_party/miniz)


add_library(uvzcore STATIC cpconv.cpp datcodec.cpp booksource.cpp ziputil.cpp health.cpp pdfexport.cpp viewlogic.cpp imgpipe.cpp zipcrypto.cpp mediasource.cpp ocr.cpp ocrpipe.cpp ocrort.cpp ocrbatch.cpp ocrpdf.cpp nettoc.cpp fileassoc.cpp)
target_include_directories(uvzcore PUBLIC .)
target_link_libraries(uvzcore PUBLIC miniz windowscodecs ole32 advapi32 shlwapi winhttp shell32)

# .rc 资源（程序图标）：本工具链无 rc.exe，用 llvm-rc。
find_program(UVZ_RC_COMPILER NAMES llvm-rc rc)
if(UVZ_RC_COMPILER)
    set(CMAKE_RC_COMPILER "${UVZ_RC_COMPILER}")
    enable_language(RC)
endif()

# VERSIONINFO（version.rc）单独直编 .res 再链入，不走 RC 语言管线：
# 管线里的 cmake_llvm_rc 包装（clang 预处理 + llvm-rc）处理不了中文
# 版本字符串——缺省代码页下 llvm-rc 对非 ASCII 直接报错，而给管线加
# -c65001 又会被包装的 depfile 参数（-clang:-MF 的 depfile 路径被
# llvm-rc 误读成 -c 的值）冲掉。直调 llvm-rc -c65001 已实测可正确
# 产出中文 UTF-16 版本串。version.rc 只含 VERSIONINFO、无文件引用。
if(UVZ_RC_COMPILER)
    add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/version.res
        COMMAND ${UVZ_RC_COMPILER} -c65001 /fo ${CMAKE_CURRENT_BINARY_DIR}/version.res
                ${CMAKE_CURRENT_SOURCE_DIR}/version.rc
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/version.rc
        COMMENT "version.res: VERSIONINFO 1.0.0")
endif()

# app.manifest（含 Common-Controls 6.0 依赖，真机工具栏图标 alpha 正常
# 显示的前提）走 app.rc 的 RT_MANIFEST 逐字节嵌入，禁止再列入源文件：
# 列入源文件会经 llvm-mt 重序列化，它把 trustInfo 子元素/属性错标成
# asm.v1 命名空间（ms_asmv1:level 等），真机 SxS 校验直接拒绝启动
# （2026-12-04「并行配置不正确」回归）。/MANIFEST:NO 关掉 lld-link 的
# 缺省清单嵌入，避免与 .rc 里这份重复。
add_executable(uvzreader WIN32 main.cpp thumbreg.cpp app.rc)
if(UVZ_RC_COMPILER)
    # .res 须标 EXTERNAL_OBJECT 才会被当作链接输入（否则只算顺序依赖）。
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/version.res
        PROPERTIES EXTERNAL_OBJECT TRUE)
    target_sources(uvzreader PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/version.res)
endif()
target_link_options(uvzreader PRIVATE "/MANIFEST:NO")
target_link_libraries(uvzreader PRIVATE uvzcore
    ole32 uuid windowscodecs comdlg32 comctl32 shell32 shlwapi gdiplus msimg32 uxtheme)

# 缩放框选区探针（调试专用，缺省关）：开启后产物带状态采样日志
# （zoomprobe.log），仅供 Wine 下定位选区问题，禁止带此选项交付。
option(UVZ_ZOOM_PROBE "zoom combo selection probe logging (debug only)" OFF)
if(UVZ_ZOOM_PROBE)
    target_compile_definitions(uvzreader PRIVATE UVZ_ZOOM_PROBE)
endif()

# pdfwinrt：WinRT 服务（Windows.Data.Pdf 渲染 + Windows.Media.Ocr 系统
# OCR，三期；C++/WinRT，仅主程序）。
# 需要 C++20 + cppwinrt 头 + 大小写影子包含目录（build.sh 里由
# tools/mkwinrtshadow.sh 预先生成到 build/winrtshadow）。缺任一条件则
# 不链接这些 TU，主程序以 UVZ_NO_PDFWINRT 编译（PDF 书可开、不能渲染
# 页图；系统 OCR 引擎同路缺失，探测恒返回不可用）。
set(UVZ_CPPWINRT "")
set(_incl $ENV{INCLUDE})
foreach(dir ${_incl})
    if(dir MATCHES "/winrt$")
        get_filename_component(_parent "${dir}" DIRECTORY)
        if(EXISTS "${_parent}/cppwinrt/winrt/base.h")
            set(UVZ_CPPWINRT "${_parent}/cppwinrt")
        endif()
    endif()
endforeach()
if(UVZ_CPPWINRT AND EXISTS "${CMAKE_BINARY_DIR}/winrtshadow/winrt")
    add_library(pdfwinrt STATIC pdfwinrt.cpp ocrwinrt.cpp)
    target_include_directories(pdfwinrt PRIVATE
        "${CMAKE_BINARY_DIR}/winrtshadow" "${UVZ_CPPWINRT}" .)
    target_compile_options(pdfwinrt PRIVATE /std:c++20 /EHsc /w)
    target_link_libraries(pdfwinrt PRIVATE windowsapp)
    target_link_libraries(uvzreader PRIVATE pdfwinrt)
    message(STATUS "pdfwinrt: enabled (cppwinrt=${UVZ_CPPWINRT})")
else()
    target_compile_definitions(uvzreader PRIVATE UVZ_NO_PDFWINRT)
    message(STATUS "pdfwinrt: disabled (cppwinrt or shadow dir missing)")
endif()

add_executable(uvztests tests/tests.cpp)
target_link_libraries(uvztests PRIVATE uvzcore)

# 资源管理器集成（缩略图 + 悬停书目信息）：COM in-proc server DLL，
# 与主程序开关共用。仅 .uvz，不碰 .pdf；HKCU per-user 注册，无需管理员。
# DLL 不链主程序逻辑（thumbcore 是 zipread/cover/infotip + zipcrypto +
# datcodec + cpconv 的独立复刻/复用，只读包、不写盘、不联网），
# 不拖 WinRT（PDF 渲染不需要）。
add_library(thumbcore STATIC
    thumb/zipread.cpp thumb/cover.cpp thumb/infotip.cpp
    zipcrypto.cpp datcodec.cpp cpconv.cpp)
target_include_directories(thumbcore PUBLIC . third_party/miniz)
target_link_libraries(thumbcore PUBLIC miniz windowscodecs ole32 shlwapi advapi32)

add_library(FolioZThumb SHARED thumb/thumb.cpp thumb/thumb.def)
target_link_libraries(FolioZThumb PRIVATE thumbcore windowscodecs ole32 uuid shlwapi advapi32)
target_link_options(FolioZThumb PRIVATE "/MANIFEST:NO")

# thumbtest：DLL 离线测试程序（不随产品发布），见 thumb/thumbtest.cpp。
add_executable(thumbtest thumb/thumbtest.cpp)
target_link_libraries(thumbtest PRIVATE thumbcore ole32 uuid shlwapi advapi32)
