cmake_minimum_required(VERSION 3.16)
project(frogger_pc C ASM)

set(CMAKE_C_STANDARD 99)

set(REPO ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(GAME_SRC ${REPO}/source)
set(ENGINE_SRC ${REPO}/source/API.SRC)

# The PSX is a 32-bit machine. Build the port as 32-bit x86 so baked PSX data
# structures (.MWI index, MOF/map/texture assets) have the same 4-byte-pointer
# layout the game data was compiled for. Applies to C, ASM and linking.
# On Windows we build with a MinGW i686 toolchain that is already 32-bit, so
# -m32 (a multilib flag) is only needed on Unix.
if(NOT WIN32)
    add_compile_options(-m32)
    add_link_options(-m32)
endif()

# SDL2 + GL. On Windows use the vendored MinGW i686 SDL2 under third_party/;
# on Unix use the system 32-bit SDL2 (multiarch) and libGL.
if(WIN32)
    set(SDL2_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/third_party/SDL2)
    set(SDL2_INCLUDE_DIR ${SDL2_ROOT}/include/SDL2)
    set(SDL2_LIBS ${SDL2_ROOT}/lib/libSDL2.dll.a)
    set(GL_LIBS opengl32)
else()
    set(SDL2_INCLUDE_DIR /usr/include/SDL2)
    set(SDL2_LIBS SDL2)
    set(GL_LIBS GL m)
endif()

# Include order: our inline-GTE overrides, then the authentic PsyQ headers.
set(PORT_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/psyq/include
    ${REPO}/include
    ${GAME_SRC}
    ${ENGINE_SRC})

set(PORT_DEFS __psx __psx__ _PSYQ _LANGUAGE_C LANGUAGE_C __EXTENSIONS__ BUILDING_ON_LINUX)
# On Windows the PSX stddef.h typedefs wchar_t as 4-byte `unsigned long` (guard
# _WCHAR_T), while MinGW's corecrt.h would redefine it as 2-byte `unsigned short`
# (guard _WCHAR_T_DEFINED) when a runtime TU pulls a system header like <math.h>.
# Pre-define MinGW's guard so it keeps the PSX definition and the two never clash.
# wchar_t is unused in the game's baked data, so the width choice is immaterial.
if(WIN32)
    list(APPEND PORT_DEFS _WCHAR_T_DEFINED)
endif()
# -x c: the repo's sources use an upper-case .C extension, which GCC would
# otherwise compile as C++ (e.g. PLAYXA.C). Force the C front end explicitly.
set(PORT_COPTS -x c -funsigned-char -fcommon -w -fno-stack-protector -g
    -Wno-error=incompatible-pointer-types -Wno-error=int-conversion
    -Wno-error=implicit-function-declaration -Wno-error=implicit-int
    "SHELL:-include stdio.h" "SHELL:-include stdlib.h" "SHELL:-include string.h")

# --- exact translation-unit set from source/linux/Makefile ---
set(GAME_TU
    main sprdata project gamefont stream formlib gamesys mapload mapdisp library
    mapview camera entity form options frog grid path zone collide misc mapdebug
    entlib scripts scripter playxa sound memcard ent_des ent_swp ent_sub ent_sky
    ent_org ent_jun ent_gen ent_for ent_cav ent_arn ent_vol hud score froguser
    tempopt effects xalist select model hsview froganim hsinput credits loadsave
    particle water pause tasbot)
set(ENGINE_TU
    mr_anim mr_anim2 mr_anim3 mr_coll mr_debug mr_disp mr_file mr_font mr_frame
    mr_fx mr_input mr_light mr_math mr_mem mr_mesh mr_misc mr_mof mr_obj mr_ot
    mr_over mr_part mr_pres mr_sound mr_splin mr_sprt mr_stat mr_view mr_vram
    mr_phlf3 mr_phlf4 mr_quat
    # C mesh-polygon emitters (replace the hand-written .S that we stubbed).
    mr_p_f3 mr_p_f4 mr_p_ft3 mr_p_ft4 mr_p_g3 mr_p_g4 mr_p_gt3 mr_p_gt4
    mr_p_e3 mr_p_e4 mr_p_ge3 mr_p_ge4)

# Resolve TU basenames to real files, matching case-insensitively so the build
# works whether the source is upper-case (as in the repo, e.g. MAIN.C) or has
# been lower-cased by setup-linux.sh -- on both case-sensitive and -insensitive
# filesystems. Build a lower-case-basename -> path map from a directory listing.
function(resolve_tus out_var dir)
    file(GLOB _all ${dir}/*)
    set(_acc "")
    foreach(tu ${ARGN})
        set(_found "")
        foreach(f ${_all})
            get_filename_component(_ext ${f} LAST_EXT)
            string(TOLOWER "${_ext}" _extl)
            if(_extl STREQUAL ".c")
                get_filename_component(_b ${f} NAME_WE)
                string(TOLOWER "${_b}" _bl)
                if(_bl STREQUAL "${tu}")
                    get_filename_component(_found "${f}" REALPATH)
                    break()
                endif()
            endif()
        endforeach()
        if(_found)
            list(APPEND _acc ${_found})
        else()
            message(WARNING "TU not found: ${tu} in ${dir}")
        endif()
    endforeach()
    set(${out_var} ${_acc} PARENT_SCOPE)
endfunction()

resolve_tus(GAME_FILES   ${GAME_SRC}   ${GAME_TU})
resolve_tus(ENGINE_FILES ${ENGINE_SRC} ${ENGINE_TU})

# The repo's sources use an upper-case .C extension. CMake classifies .C as C++
# on some hosts; with no CXX language enabled it would silently drop such a file
# from the target (this bit PLAYXA.C). Force every game/engine TU to build as C.
set_source_files_properties(${GAME_FILES} ${ENGINE_FILES} PROPERTIES LANGUAGE C)

# Host backend: real system headers + 32-bit SDL2 (headers are arch-independent;
# -m32 makes the linker pick /usr/lib/i386-linux-gnu via multiarch).
add_library(porthost STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/psyq/src/host_video.c
    ${CMAKE_CURRENT_SOURCE_DIR}/psyq/src/port_cd.c
    ${CMAKE_CURRENT_SOURCE_DIR}/psyq/src/port_audio.c
    ${CMAKE_CURRENT_SOURCE_DIR}/psyq/src/port_xa.c
    ${CMAKE_CURRENT_SOURCE_DIR}/psyq/src/port_fmv.c)
target_include_directories(porthost PRIVATE ${SDL2_INCLUDE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party)   # stb_image.h for port_fmv.c
target_compile_options(porthost PRIVATE -w)

# Embedded baked binaries (frogpsx_mwi / card_image). Pass the repo root to the
# preprocessor (-I) and the assembler (-Wa,-I) so .incbin resolves
# "merge/FROGPSX.MWI" etc. from the build dir.
add_library(portbin OBJECT ${CMAKE_CURRENT_SOURCE_DIR}/psyq/src/port_binaries.S)
target_compile_options(portbin PRIVATE -I${REPO} "-Wa,-I,${REPO}")

set(RUNTIME_SRC
    ${CMAKE_CURRENT_SOURCE_DIR}/psyq/src/port_runtime.c
    ${CMAKE_CURRENT_SOURCE_DIR}/psyq/src/port_gte.c
    ${CMAKE_CURRENT_SOURCE_DIR}/psyq/src/port_stubs.c)

add_executable(frogger-pc ${GAME_FILES} ${ENGINE_FILES} ${RUNTIME_SRC}
    $<TARGET_OBJECTS:portbin>)
target_include_directories(frogger-pc PRIVATE ${PORT_INCLUDES})
target_compile_definitions(frogger-pc PRIVATE ${PORT_DEFS})
target_compile_options(frogger-pc PRIVATE ${PORT_COPTS})
# Link SDL2 + GL. On Unix -rdynamic exports symbols for the SIGSEGV backtrace
# handler; MinGW has no such flag.
target_link_libraries(frogger-pc PRIVATE porthost ${SDL2_LIBS} ${GL_LIBS})
if(NOT WIN32)
    target_link_options(frogger-pc PRIVATE -rdynamic)
endif()
set_target_properties(frogger-pc PROPERTIES LINKER_LANGUAGE C)

# On Windows the game runs from a folder holding SDL2.dll; copy it next to the
# executable so it launches in place.
if(WIN32)
    add_custom_command(TARGET frogger-pc POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${SDL2_ROOT}/bin/SDL2.dll $<TARGET_FILE_DIR:frogger-pc>
        VERBATIM)
endif()

# Community controller mappings (the "all controllers" long tail); copied next
# to the exe so SDL_GameControllerAddMappingsFromFile finds it at runtime.
add_custom_command(TARGET frogger-pc POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_CURRENT_SOURCE_DIR}/gamecontrollerdb.txt $<TARGET_FILE_DIR:frogger-pc>
    VERBATIM)
