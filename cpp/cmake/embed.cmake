# Embed a text file as a C++ string: cmake -DIN=<file> -DOUT=<cpp> -DNAME=<symbol> -P embed.cmake
file(READ "${IN}" hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
file(WRITE "${OUT}" "// Generated from ${IN} by embed.cmake. Do not edit.\n"
  "#include \"valid/web.hpp\"\n"
  "namespace valid::web {\nnamespace { const unsigned char kData[] = {${bytes}0x00}; }\n"
  "const char* const ${NAME} = reinterpret_cast<const char*>(kData);\n}\n")
