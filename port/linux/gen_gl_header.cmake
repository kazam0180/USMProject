# [linux-port] Generates a C string header from a text shader file.
# Usage: cmake -DINPUT=... -DOUTPUT=... -DVAR=name_src -P gen_gl_header.cmake
file(STRINGS "${INPUT}" _lines)
set(_out "static const char ${VAR}[] =\n")
foreach(_line IN LISTS _lines)
  string(REPLACE "\\" "\\\\" _line "${_line}")
  string(REPLACE "\"" "\\\"" _line "${_line}")
  string(APPEND _out "\"${_line}\\n\"\n")
endforeach()
string(APPEND _out ";\n")
file(WRITE "${OUTPUT}" "${_out}")
