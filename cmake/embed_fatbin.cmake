# Writes ${OUT}: the fatbin ${IN} (nvcc -fatbin of src/gpuconv.cu) as a C array the playout loads
# with cuModuleLoadData (gpu.cpp).
file(READ "${IN}" hex HEX)
string(LENGTH "${hex}" n)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," body "${hex}")
math(EXPR bytes "${n} / 2")
file(WRITE "${OUT}" "// Generated from ${IN} (${bytes} bytes).\n#pragma once\nalignas(64) static const unsigned char mtp_gpuconv_fatbin[] = {${body}};\n")
