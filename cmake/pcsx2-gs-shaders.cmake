# Writes one C++ file with the text of every shader file: cmake -DROOT=<bin/resources> -DFILES=a,b,c -DOUT=<file.cpp> -P this
string(REPLACE "," ";" files "${FILES}")
set(text "namespace ps2::gs::pcsx2 {\nstruct ShaderFile { const char* name; const char* text; };\nextern const ShaderFile kShaderFiles[];\nconst ShaderFile kShaderFiles[] = {\n")
foreach(file ${files})
    file(READ "${ROOT}/${file}" content)
    string(APPEND text "{\"${file}\", R\"SHADER__(${content})SHADER__\"},\n")
endforeach()
file(WRITE "${OUT}" "${text}{nullptr, nullptr}};\n}\n")
