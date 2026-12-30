# SPDX-License-Identifier: GPL-2.0-or-later
# The renderer's own GLSL shaders -> headers with their SPIR-V words (the scheme of shadPS4's host_shaders/CMakeLists.txt).
# Needs PORT_DIR (port/) and GLSLANG_COMPILER; a target that includes the headers needs SHADER_INCLUDE in its include folders.
set(SHADER_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/include)

# add_arico_shader(<list> <folder> <file> <name> [<define>...])
# Compiles <folder>/<file> (<folder> from port/) with the defines (NAME=VALUE) into the array <NAME> of the header "<folder>/<name>.h", and adds
# that header to the variable <list>. A change of a file the folder's shaders can include (*.glsl, and *.h and *.hlsl one folder down)
# builds all shaders of the folder again.
function(add_arico_shader LIST FOLDER FILENAME SHADER_NAME)
    set(SOURCE ${PORT_DIR}/${FOLDER}/${FILENAME})
    set(OUT ${SHADER_INCLUDE}/${FOLDER}/${SHADER_NAME}.h)
    set(FIX_HEADER ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/shader_header_include.cmake)
    file(MAKE_DIRECTORY ${SHADER_INCLUDE}/${FOLDER})
    file(GLOB INCLUDED CONFIGURE_DEPENDS ${PORT_DIR}/${FOLDER}/*.glsl ${PORT_DIR}/${FOLDER}/*/*.h ${PORT_DIR}/${FOLDER}/*/*.hlsl)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(DEFINES ${ARGN})
    list(TRANSFORM DEFINES PREPEND "-D")
    add_custom_command(OUTPUT ${OUT}
        COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -o ${OUT} --vn ${SYMBOL} ${DEFINES} ${SOURCE}
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OUT}" -P ${FIX_HEADER}
        DEPENDS ${SOURCE} ${INCLUDED} ${FIX_HEADER} VERBATIM)
    set(${LIST} ${${LIST}} ${OUT} PARENT_SCOPE)
endfunction()
