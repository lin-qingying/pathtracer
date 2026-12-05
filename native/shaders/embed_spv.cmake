# 将 SPIR-V 二进制文件嵌入为 C++ uint32_t 常量数组头文件（纯 CMake 脚本，无第三方依赖）。
# 用法: cmake -DINPUT_SPV=... -DOUTPUT_HEADER=... -DVAR_NAME=... -P embed_spv.cmake

if(NOT DEFINED INPUT_SPV OR NOT DEFINED OUTPUT_HEADER OR NOT DEFINED VAR_NAME)
    message(FATAL_ERROR "embed_spv.cmake 需要 -DINPUT_SPV, -DOUTPUT_HEADER, -DVAR_NAME")
endif()

file(READ "${INPUT_SPV}" HEX_DATA HEX)
string(LENGTH "${HEX_DATA}" HEX_LEN)
math(EXPR REM "${HEX_LEN} % 8")
if(NOT REM EQUAL 0)
    message(FATAL_ERROR "SPIR-V 文件字节数不是 4 的倍数: ${INPUT_SPV}")
endif()

math(EXPR WORD_COUNT "${HEX_LEN} / 8")

set(OUT_CONTENT "// GENERATED FILE - DO NOT EDIT\n")
string(APPEND OUT_CONTENT "#pragma once\n#include <cstddef>\n#include <cstdint>\n\n")
string(APPEND OUT_CONTENT "namespace mcptracer::shaders {\n")
string(APPEND OUT_CONTENT "inline constexpr uint32_t ${VAR_NAME}[${WORD_COUNT}] = {\n")

set(IDX 0)
set(LINE_BUF "    ")
set(COL 0)
while(IDX LESS HEX_LEN)
    string(SUBSTRING "${HEX_DATA}" ${IDX} 2 B0)
    math(EXPR IDX1 "${IDX} + 2")
    string(SUBSTRING "${HEX_DATA}" ${IDX1} 2 B1)
    math(EXPR IDX2 "${IDX} + 4")
    string(SUBSTRING "${HEX_DATA}" ${IDX2} 2 B2)
    math(EXPR IDX3 "${IDX} + 6")
    string(SUBSTRING "${HEX_DATA}" ${IDX3} 2 B3)
    # Little-endian 32-bit SPIR-V word
    string(APPEND LINE_BUF "0x${B3}${B2}${B1}${B0}u, ")
    math(EXPR COL "${COL} + 1")
    if(COL EQUAL 8)
        string(APPEND OUT_CONTENT "${LINE_BUF}\n")
        set(LINE_BUF "    ")
        set(COL 0)
    endif()
    math(EXPR IDX "${IDX} + 8")
endwhile()

if(COL GREATER 0)
    string(APPEND OUT_CONTENT "${LINE_BUF}\n")
endif()

string(APPEND OUT_CONTENT "};\n")
string(APPEND OUT_CONTENT "inline constexpr size_t ${VAR_NAME}WordCount = ${WORD_COUNT};\n")
string(APPEND OUT_CONTENT "}  // namespace mcptracer::shaders\n")

file(WRITE "${OUTPUT_HEADER}" "${OUT_CONTENT}")
