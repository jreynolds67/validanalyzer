# Embed a binary file as a byte array: cmake -DIN=<file> -DOUT=<cpp> -DNS=<namespace> -DNAME=<symbol> -P embed_bin.cmake
# Defines NS::NAME (const unsigned char[]) and NS::NAME##Size (std::size_t).
file(READ "${IN}" hex HEX)
string(LENGTH "${hex}" hexlen)
math(EXPR size "${hexlen} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
# One line per 32 bytes keeps compilers' line-length limits happy.
string(REGEX REPLACE "((0x[0-9a-f][0-9a-f],){32})" "\\1\n" bytes "${bytes}")
file(WRITE "${OUT}" "// Generated from ${IN} by embed_bin.cmake. Do not edit.\n"
  "#include <cstddef>\n"
  "namespace ${NS} {\nextern const unsigned char ${NAME}[];\nextern const std::size_t ${NAME}Size;\n"
  "const unsigned char ${NAME}[] = {\n${bytes}0x00};\n"
  "const std::size_t ${NAME}Size = ${size};\n}\n")
