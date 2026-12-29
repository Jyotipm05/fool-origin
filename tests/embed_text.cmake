# Writes INPUT as a C++ array of raw string chunks to OUTPUT, for text built into foolc (`foolc --explain`).
# Each chunk stays under MSVC's limit for one string literal (16 KB).
file(READ "${INPUT}" text)
string(REPLACE "\r" "" text "${text}")
string(LENGTH "${text}" length)
set(out "// generated from ${INPUT} by tests/embed_text.cmake; do not edit\n")
set(start 0)
while (start LESS length)
    string(SUBSTRING "${text}" ${start} 12000 chunk)
    string(APPEND out "R\"FOOLDOC(${chunk})FOOLDOC\",\n")
    math(EXPR start "${start} + 12000")
endwhile()
file(WRITE "${OUTPUT}.tmp" "${out}")
file(COPY_FILE "${OUTPUT}.tmp" "${OUTPUT}" ONLY_IF_DIFFERENT)
