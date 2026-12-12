cmake_minimum_required(VERSION 3.20)
project(strongholdcrusader_recomp LANGUAGES C CXX OBJCXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()
# Floating-point results must match the original x86 code bit for bit.
add_compile_options(-ffp-contract=off)

set(SHC_GAME "${CMAKE_SOURCE_DIR}/../steam_depot/40970/game" CACHE PATH "Stronghold Crusader HD folder")
set(SHC_PARTS 32 CACHE STRING "Generated files the translated code is split into")
set(SHC_GEN_OPT "-O1 -gline-tables-only" CACHE STRING "Optimization flags for the translated code")
enable_testing()

# The engine (engine/, from scimitar-recomp; see NOTICE): the x86-to-C++
# translator, the guest runtime, the platform layer with the Metal renderer,
# and the Windows layer with Direct3D 9.
set(E ${CMAKE_SOURCE_DIR}/engine)
add_library(scimitar_macho STATIC ${E}/recomp/src/macho.cpp ${E}/recomp/src/pe.cpp)
target_include_directories(scimitar_macho PUBLIC ${E}/recomp/src)

file(GLOB RUNTIME_SOURCES ${E}/runtime/src/*.cpp)
add_library(scimitar_runtime STATIC ${RUNTIME_SOURCES})
target_include_directories(scimitar_runtime PUBLIC ${E}/runtime/include)
target_link_libraries(scimitar_runtime PUBLIC scimitar_macho)

find_package(zydis REQUIRED)
# Homebrew's Zydis config links "Zycore" by bare name, so locate it explicitly.
find_library(ZYCORE_LIBRARY Zycore REQUIRED)
get_filename_component(ZYCORE_LIBDIR ${ZYCORE_LIBRARY} DIRECTORY)
add_library(recomp_core STATIC ${E}/recomp/src/flow.cpp ${E}/recomp/src/emit.cpp)
target_link_libraries(recomp_core PUBLIC scimitar_macho Zydis::Zydis)
target_link_directories(recomp_core PUBLIC ${ZYCORE_LIBDIR})
add_executable(scimitar-recomp ${E}/recomp/src/main.cpp)
target_link_libraries(scimitar-recomp PRIVATE recomp_core)
add_executable(scimitar-analyze ${E}/recomp/src/analyze_main.cpp)
target_link_libraries(scimitar-analyze PRIVATE recomp_core)

add_library(scimitar_arb_msl STATIC ${E}/platform/src/arb_msl.cpp)
target_include_directories(scimitar_arb_msl PUBLIC ${E}/platform/include)

find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
file(GLOB PLATFORM_SOURCES ${E}/platform/src/*.cpp)
list(REMOVE_ITEM PLATFORM_SOURCES ${E}/platform/src/arb_msl.cpp ${E}/platform/src/opengl_metal.cpp)
file(GLOB METAL_SOURCES ${E}/platform/src/metal/*.mm)
add_library(scimitar_platform STATIC ${PLATFORM_SOURCES} ${METAL_SOURCES})
target_include_directories(scimitar_platform PUBLIC ${E}/platform/include)
target_compile_definitions(scimitar_platform PRIVATE SCIMITAR_HAVE_FFMPEG)
set_source_files_properties(${METAL_SOURCES} PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
target_link_libraries(scimitar_platform PUBLIC scimitar_runtime scimitar_arb_msl PkgConfig::FFMPEG
    "-framework CoreFoundation" "-framework OpenGL" "-framework AudioToolbox" "-framework AudioUnit"
    "-framework CoreAudio" "-framework ApplicationServices" "-framework Metal" "-framework QuartzCore"
    "-framework Foundation")

file(GLOB WIN32_SOURCES ${E}/platform/win32/*.cpp ${E}/platform/win32/*.mm)
add_library(scimitar_win32 STATIC ${WIN32_SOURCES})
target_include_directories(scimitar_win32 PUBLIC ${E}/platform/win32 ${E}/platform/include)
target_link_libraries(scimitar_win32 PUBLIC scimitar_platform "-framework Cocoa")
foreach(src ${WIN32_SOURCES})
    if(src MATCHES "\\.mm$")
        set_source_files_properties(${src} PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    endif()
endforeach()

# Tests that need no game: the prelinker on synthetic PE files, the shader
# translator on hand-assembled shaders (drawn with OpenGL, translated to MSL),
# and the x87 arithmetic against real x87 instructions in Unicorn (optional).
add_test(NAME prelink COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_prelink.py)
add_test(NAME discovery COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_discovery.py $<TARGET_FILE:scimitar-recomp>)
add_executable(cursor_test tests/engine/cursor_test.cpp ${E}/platform/win32/cursor_file.cpp)
target_include_directories(cursor_test PRIVATE ${E}/platform/win32)
add_test(NAME cursor COMMAND cursor_test)
add_executable(d3d9_arb_test tests/engine/d3d9_arb_test.cpp)
target_link_libraries(d3d9_arb_test PRIVATE scimitar_platform "-framework OpenGL")
add_test(NAME d3d9_arb COMMAND d3d9_arb_test)
pkg_check_modules(UNICORN IMPORTED_TARGET unicorn)
if(UNICORN_FOUND)
    add_executable(x87_test tests/engine/x87_test.cpp)
    target_link_libraries(x87_test PRIVATE scimitar_runtime PkgConfig::UNICORN)
    add_test(NAME x87 COMMAND x87_test)
endif()

# The game itself, when its files are there.
if(NOT EXISTS "${SHC_GAME}/Stronghold Crusader.exe")
    message(STATUS "No Stronghold Crusader.exe in ${SHC_GAME}: building the engine and tests only")
    return()
endif()
get_filename_component(SHC_GAME "${SHC_GAME}" ABSOLUTE)

# 1. Prelink the executable and its DLL into one image (tools/prelink.py).
set(MODULES "${SHC_GAME}/Stronghold Crusader.exe" "${SHC_GAME}/Mss32.dll")
set(MERGED ${CMAKE_BINARY_DIR}/merged.exe)
add_custom_command(
    OUTPUT ${MERGED} ${CMAKE_BINARY_DIR}/modules.inc
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/prelink.py --out ${MERGED} --table ${CMAKE_BINARY_DIR}/modules.inc
            ${MODULES}
    DEPENDS ${CMAKE_SOURCE_DIR}/tools/prelink.py ${MODULES}
    COMMENT "Prelinking Stronghold Crusader's executable and DLL"
    VERBATIM)

# 2. Translate every function of the merged image.
set(GEN)
math(EXPR last "${SHC_PARTS} - 1")
foreach(k RANGE ${last})
    list(APPEND GEN ${CMAKE_BINARY_DIR}/gen/shc_${k}.cpp)
endforeach()
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/gen/shc.stamp
    BYPRODUCTS ${GEN}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/gen
    COMMAND $<TARGET_FILE:scimitar-recomp> --image ${MERGED} --all --parts ${SHC_PARTS} --weak-imports
            --out ${CMAKE_BINARY_DIR}/gen/shc.cpp
    COMMAND ${CMAKE_COMMAND} -E touch ${CMAKE_BINARY_DIR}/gen/shc.stamp
    DEPENDS ${MERGED} scimitar-recomp
    COMMENT "Translating every function of the merged image"
    VERBATIM)
add_custom_target(shc_gen DEPENDS ${CMAKE_BINARY_DIR}/gen/shc.stamp)
add_library(shc_full STATIC ${GEN})
add_dependencies(shc_full shc_gen)
target_include_directories(shc_full PRIVATE ${E}/runtime/include ${E}/recomp/src)
separate_arguments(gen_opt UNIX_COMMAND "${SHC_GEN_OPT}")
set_source_files_properties(${GEN} PROPERTIES COMPILE_OPTIONS "${gen_opt}")

# 3. The port: its entry point, on the engine's
# Windows layer (force-loaded: the game finds its shims by name).
add_executable(shc src/main.cpp ${CMAKE_BINARY_DIR}/modules.inc)
target_include_directories(shc PRIVATE ${CMAKE_BINARY_DIR})
target_compile_definitions(shc PRIVATE "SHC_DEFAULT_GAME=\"${SHC_GAME}\"" "SHC_DEFAULT_IMAGE=\"${MERGED}\"")
target_link_libraries(shc PRIVATE "LINKER:-force_load,$<TARGET_FILE:shc_full>"
                      "LINKER:-force_load,$<TARGET_FILE:scimitar_win32>" scimitar_win32)
add_dependencies(shc shc_full)
# Force-loaded libraries are linker flags to CMake: without this, a changed
# library does not relink the program.
set_target_properties(shc PROPERTIES LINK_DEPENDS "$<TARGET_FILE:shc_full>;$<TARGET_FILE:scimitar_win32>")
