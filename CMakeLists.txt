# Copyright 2007-2026 The SABnzbd-Team (sabnzbd.org)
#
# This program is free software; you can redistribute it and/or
# modify it under the terms of the GNU General Public License
# as published by the Free Software Foundation; either version 2
# of the License, or (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.

cmake_minimum_required(VERSION 3.26...4.0)
project(sabctools LANGUAGES CXX)

# scikit-build-core sets these when it builds a wheel for the stable ABI
find_package(Python REQUIRED COMPONENTS Interpreter Development.Module ${SKBUILD_SABI_COMPONENT})
include(ExternalProject)

# Use a compiler cache if one is on PATH. Worth having: the vendored tree below
# is 32 source files that do not depend on Python at all, so every extra Python
# version built in the same CI job recompiles exactly the same objects.
#
# Note this has no effect under the Visual Studio generators, which ignore
# CMAKE_<LANG>_COMPILER_LAUNCHER - only the Makefile and Ninja generators use it.
option(SABCTOOLS_COMPILER_CACHE "Use ccache/sccache when one is available" ON)
if(SABCTOOLS_COMPILER_CACHE AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    find_program(COMPILER_CACHE NAMES sccache ccache)
    if(COMPILER_CACHE)
        message(STATUS "Using compiler cache: ${COMPILER_CACHE}")
        set(CMAKE_C_COMPILER_LAUNCHER "${COMPILER_CACHE}")
        set(CMAKE_CXX_COMPILER_LAUNCHER "${COMPILER_CACHE}")
    endif()
endif()

# The version is declared in pyproject.toml and compiled in below, so there is
# only ever one to bump. scikit-build-core hands us the metadata version it
# resolved; a bare cmake invocation has to read the same file itself. Anchored at
# the line start so it cannot match cmake.version or target-version.
if(DEFINED SKBUILD_PROJECT_VERSION)
    set(SABCTOOLS_VERSION "${SKBUILD_PROJECT_VERSION}")
else()
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/pyproject.toml" PYPROJECT)
    string(REGEX MATCH "[\r\n]version = \"([^\"]+)\"" _ "${PYPROJECT}")
    set(SABCTOOLS_VERSION "${CMAKE_MATCH_1}")
endif()
if(NOT SABCTOOLS_VERSION)
    message(FATAL_ERROR "could not determine the version from pyproject.toml")
endif()
message(STATUS "sabctools version: ${SABCTOOLS_VERSION}")

# ---------------------------------------------------------------------------
# Vendored dependencies
# ---------------------------------------------------------------------------
# ParPar and rapidyenc are built as nested projects rather than
# add_subdirectory(): each sets global compile options and its own C++
# standard, and the extension itself builds at C++20. rapidyenc's is its
# upstream CMake, so its per-ISA flag matrix and probes stay upstream's problem;
# ParPar ships none, so cmake/parpar/ holds ours.
#
# ExternalProject inherits this project's generator, so the sub-build targets
# the same toolchain the extension does - and on Windows it inherits the
# environment that decides which toolchain that is. Note CMake's own compiler
# search runs "CC c++ g++ aCC cl ...", so under Ninja both c++ and g++ outrank
# cl: whatever GNU-ish compiler happens to be on PATH wins, be that MinGW gcc or
# the clang Visual Studio ships as c++.exe, and neither links against MSVC-built
# objects. CI therefore names cl.exe outright; see .github/actions/msvc-ninja.
# Build locally without any of that and CMake defaults to Visual Studio, which is
# equally fine here.

# A macOS universal2 build has to be sliced. Configured with several -arch flags
# at once, CMake reports a single CMAKE_SYSTEM_PROCESSOR - so the vendored CMake
# picks just one of IS_X86 / IS_ARM - and, worse, CHECK_CXX_COMPILER_FLAG probes
# with every -arch together, so -mavx2 and -march=armv8-a+crc both fail and are
# dropped for *all* slices. Such a build loses essentially all of its SIMD.
# Build one tree per architecture instead, and lipo the archives together.
set(SLICE_ARCHES "")
list(LENGTH CMAKE_OSX_ARCHITECTURES architecture_count)
if(APPLE AND architecture_count GREATER 1)
    set(SLICE_ARCHES ${CMAKE_OSX_ARCHITECTURES})
    message(STATUS "Slicing vendored libraries per architecture: ${SLICE_ARCHES}")
endif()

# Multi-config generators - Visual Studio, CMake's default on Windows unless
# something asks for Ninja - put their output in a per-config subdirectory.
get_property(IS_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
set(CONFIG_SUBDIR "")
if(IS_MULTI_CONFIG)
    set(CONFIG_SUBDIR "Release/")
endif()

# Build one vendored CMake project and set <NAME>_ARCHIVES in the caller's scope:
# the static libraries produced, in the order given. Also leaves a target named
# <NAME>_built to depend on.
#
#   NAME        logical name, and the build directory under the binary dir
#   SOURCE_DIR  the vendored tree
#   SUBDIR      where in its build tree the archives land, "" for the top
#   LIBRARIES   archive base names, in link order: a static library only
#               satisfies symbols already demanded to its left
#   CMAKE_ARGS  extra configure arguments
function(add_vendored_project)
    cmake_parse_arguments(V "" "NAME;SOURCE_DIR;SUBDIR" "LIBRARIES;CMAKE_ARGS" ${ARGN})

    set(common_args
        -DCMAKE_BUILD_TYPE=Release
        # These static libraries end up inside a shared object
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON
        ${V_CMAKE_ARGS}
    )
    if(CMAKE_OSX_DEPLOYMENT_TARGET)
        list(APPEND common_args -DCMAKE_OSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET})
    endif()

    # A nested project inherits nothing from this cache, so a compiler cache has
    # to be handed down explicitly - and this sub-build is the whole reason to
    # want one, being 32 source files against our six.
    foreach(launcher C_COMPILER_LAUNCHER CXX_COMPILER_LAUNCHER)
        if(CMAKE_${launcher})
            list(APPEND common_args -DCMAKE_${launcher}=${CMAKE_${launcher}})
        endif()
    endforeach()

    # One build per slice, or a single build targeting whatever we were told to
    set(slices ${SLICE_ARCHES})

    set(slice_targets "")
    set(slice_archives "")  # flat list, slice-major
    foreach(arch IN LISTS slices)
        _vendored_build(
            "${V_NAME}" "${V_SOURCE_DIR}" "${V_SUBDIR}" "${V_LIBRARIES}"
            "${common_args}" "${arch}" archives target
        )
        list(APPEND slice_targets ${target})
        list(APPEND slice_archives ${archives})
    endforeach()

    if(NOT slices)
        # Not slicing: one build, and CMAKE_OSX_ARCHITECTURES (if any) is
        # already inherited from the parent by ExternalProject.
        _vendored_build(
            "${V_NAME}" "${V_SOURCE_DIR}" "${V_SUBDIR}" "${V_LIBRARIES}"
            "${common_args}" "" archives target
        )
        set(${V_NAME}_ARCHIVES ${archives} PARENT_SCOPE)
        add_custom_target(${V_NAME}_built DEPENDS ${target})
        return()
    endif()

    # Merge slice by slice: lipo one fat archive per library
    set(merged_dir "${CMAKE_BINARY_DIR}/${V_NAME}-universal")
    file(MAKE_DIRECTORY "${merged_dir}")

    list(LENGTH V_LIBRARIES library_count)
    list(LENGTH slices slice_count)
    set(merged_archives "")
    math(EXPR last_library "${library_count} - 1")
    math(EXPR last_slice "${slice_count} - 1")
    foreach(index RANGE ${last_library})
        list(GET V_LIBRARIES ${index} library)
        set(merged "${merged_dir}/${CMAKE_STATIC_LIBRARY_PREFIX}${library}${CMAKE_STATIC_LIBRARY_SUFFIX}")

        # Pick this library's archive out of each slice. slice_archives holds
        # every slice's libraries end to end, in the order LIBRARIES gave them.
        set(inputs "")
        foreach(slice_index RANGE ${last_slice})
            math(EXPR flat "${slice_index} * ${library_count} + ${index}")
            list(GET slice_archives ${flat} input)
            list(APPEND inputs "${input}")
        endforeach()

        add_custom_command(
            OUTPUT "${merged}"
            COMMAND lipo -create ${inputs} -output "${merged}"
            DEPENDS ${slice_targets}
            COMMENT "Merging ${library} for ${slices}"
            VERBATIM
        )
        list(APPEND merged_archives "${merged}")
    endforeach()

    add_custom_target(${V_NAME}_built DEPENDS ${merged_archives})
    set(${V_NAME}_ARCHIVES ${merged_archives} PARENT_SCOPE)
endfunction()

# One ExternalProject. arch is "" for a plain build, or a single architecture.
# Sets out_archives and out_target in the caller's scope.
function(_vendored_build name source_dir subdir libraries cmake_args arch out_archives out_target)
    set(target "${name}")
    set(extra_args "")
    if(arch)
        set(target "${name}-${arch}")
        # CMAKE_SYSTEM_PROCESSOR alone is ignored: only setting the system name
        # as well puts CMake into cross-compiling mode, which is what makes it
        # honour the processor we hand it. nzbget's cmake/par2-turbo.cmake
        # passes the same pair for the same reason.
        set(extra_args
            -DCMAKE_OSX_ARCHITECTURES=${arch}
            -DCMAKE_SYSTEM_NAME=Darwin
            -DCMAKE_SYSTEM_PROCESSOR=${arch}
        )
        # CFLAGS and friends reach a sub-build through the environment, so a
        # universal2 CFLAGS - which is how a universal2 wheel is usually asked for -
        # has the compiler emit both architectures while this slice asks for one, and
        # CMake rejects the mismatch before it compiles anything. Pass the flags on
        # without their -arch, which also stops the environment being consulted at all.
        foreach(language C CXX)
            string(REGEX REPLACE "-arch[ \t]+[^ \t]+" "" sliced "${CMAKE_${language}_FLAGS}")
            list(APPEND extra_args "-DCMAKE_${language}_FLAGS=${sliced}")
        endforeach()
        string(REGEX REPLACE "-arch[ \t]+[^ \t]+" "" sliced "${CMAKE_EXE_LINKER_FLAGS}")
        list(APPEND extra_args "-DCMAKE_EXE_LINKER_FLAGS=${sliced}")
    endif()

    set(binary_dir "${CMAKE_BINARY_DIR}/${target}")

    set(archives "")
    foreach(library IN LISTS libraries)
        list(APPEND archives
            "${binary_dir}/${subdir}${CONFIG_SUBDIR}${CMAKE_STATIC_LIBRARY_PREFIX}${library}${CMAKE_STATIC_LIBRARY_SUFFIX}")
    endforeach()

    ExternalProject_Add(${target}
        SOURCE_DIR "${source_dir}"
        BINARY_DIR "${binary_dir}"
        CMAKE_ARGS ${cmake_args} ${extra_args}
        BUILD_BYPRODUCTS ${archives}
        # Nothing to fetch, patch or install: the tree is already fetched and
        # the archives are consumed straight out of the build directory.
        DOWNLOAD_COMMAND ""
        UPDATE_COMMAND ""
        INSTALL_COMMAND ""
        # Without this the build step is governed by a stamp file that knows
        # nothing about the sources, so moving a pin would silently
        # link the previous build's objects. Always hand off to the sub-build
        # and let its own generator decide what is out of date - that costs a
        # no-op ninja invocation when nothing changed.
        BUILD_ALWAYS ON
    )

    set(${out_archives} ${archives} PARENT_SCOPE)
    set(${out_target} ${target} PARENT_SCOPE)
endfunction()

# ---------------------------------------------------------------------------
# Fetched dependencies
# ---------------------------------------------------------------------------
# Each is fetched at a pinned commit, which Renovate (.github/renovate.json)
# moves to the latest commit of the default branch each week; keep every
# fetch_source() call in the form it matches. Configuring for a source distribution
# copies them into extern/, and a tree there fetched at the same commit is used
# instead of fetching. FETCHCONTENT_SOURCE_DIR_<NAME> points the build at a
# local checkout of one instead.
include(FetchContent)

# Fetch name and set <name>_SOURCE_DIR in the caller's scope
function(fetch_source name repository commit)
    string(TOUPPER "${name}" upper)
    set(bundled "${CMAKE_CURRENT_SOURCE_DIR}/extern/${name}")
    set(stamp "${bundled}/.sabctools-hash")

    if(FETCHCONTENT_SOURCE_DIR_${upper})
        if(SKBUILD_STATE STREQUAL "sdist")
            message(FATAL_ERROR "A source distribution carries the pinned ${name}, unset FETCHCONTENT_SOURCE_DIR_${upper}")
        endif()
    elseif(EXISTS "${stamp}")
        file(READ "${stamp}" bundled_hash)
        if(bundled_hash STREQUAL commit)
            set(FETCHCONTENT_SOURCE_DIR_${upper} "${bundled}")
        endif()
    endif()

    # SOURCE_SUBDIR names a directory without a CMakeLists.txt, so that
    # FetchContent_MakeAvailable() only populates
    FetchContent_Declare(${name}
        GIT_REPOSITORY "${repository}"
        GIT_TAG ${commit}
        SOURCE_SUBDIR do-not-add
    )
    FetchContent_MakeAvailable(${name})

    if(SKBUILD_STATE STREQUAL "sdist" AND NOT ${name}_SOURCE_DIR STREQUAL bundled)
        file(REMOVE_RECURSE "${bundled}")
        file(COPY "${${name}_SOURCE_DIR}/" DESTINATION "${bundled}" PATTERN .git EXCLUDE)
        file(WRITE "${stamp}" "${commit}")
    endif()
    set(${name}_SOURCE_DIR "${${name}_SOURCE_DIR}" PARENT_SCOPE)
endfunction()

fetch_source(par2cmdline
    https://github.com/Parchive/par2cmdline.git
    9d32519f7fffd58c4ad75bad466d21015cdd2a4b
)
fetch_source(parpar
    https://github.com/animetosho/ParPar.git
    f4fe1cee823b77da4bb04a8fb122fb0082917518
)
fetch_source(rapidyenc
    https://github.com/animetosho/rapidyenc.git
    eddee0d0b9e589ae7b88c6d8acebb40fa85f5285
)

# Nothing is built for a source distribution
if(SKBUILD_STATE STREQUAL "sdist")
    return()
endif()

# par2 is built by its own CMake, as a part of this build rather than a nested
# project: it probes nothing per instruction set, so a universal2 build needs no
# slicing. Not being the top-level project, it leaves its tool, tests and install
# rules off, and EXCLUDE_FROM_ALL builds only the library the glue links.
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
add_subdirectory("${par2cmdline_SOURCE_DIR}" par2cmdline EXCLUDE_FROM_ALL)

# These static libraries end up inside a shared object
set_target_properties(libpar2 PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ParPar ships no CMake, so cmake/parpar/ holds ours. It is still built as a
# nested project, so that a universal2 build gets one per architecture.
add_vendored_project(
    NAME parpar
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/cmake/parpar"
    SUBDIR ""
    LIBRARIES parpar
    CMAKE_ARGS "-DPARPAR_DIR=${parpar_SOURCE_DIR}"
)

# Only the static library is wanted; the shared one and the CLI tools would be
# built for nothing. Its archive lands in a subdirectory of its own, set by a
# target property upstream that an output-directory variable cannot override.
add_vendored_project(
    NAME rapidyenc
    SOURCE_DIR "${rapidyenc_SOURCE_DIR}"
    SUBDIR "rapidyenc_static/"
    LIBRARIES rapidyenc
    CMAKE_ARGS -DDISABLE_SHARED=ON -DDISABLE_TOOL=ON
)

# ---------------------------------------------------------------------------
# Compiler flags for our own sources
# ---------------------------------------------------------------------------
# Nothing ISA-specific is decided here: every SIMD kernel lives in a vendored
# tree with its own architecture detection and per-file flag probes.
if(MSVC)
    # LTCG not enabled due to issues seen with code generation where different
    # ISA extensions are selected for specific files
    set(SABCTOOLS_FLAGS /O2 /GS- /Gy /sdl- /Oy /Oi)
    set(SABCTOOLS_LINK_FLAGS /OPT:REF /OPT:ICF)
else()
    # TODO: consider -flto - may require some extra testing
    set(SABCTOOLS_FLAGS
        -Wall -Wextra -Wno-unused-function -Wno-unused-parameter
        -fomit-frame-pointer -fno-rtti -fno-exceptions -O3 -fwrapv
    )
    set(SABCTOOLS_LINK_FLAGS "")
endif()

# C++20 where the compiler has it, C++17 otherwise: STANDARD_REQUIRED OFF makes
# CMake decay to the newest standard the compiler actually supports.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Nothing here uses C++20 modules, so scanning every translation unit for them
# is wasted work - and with GCC it adds -fmodules-ts -fdeps-format=p1689r5,
# which ccache cannot parse ("to generate dependencies you must specify either
# -M or -MM"). CMake only turns scanning on for C++20 and above, which is why
# this bites our own sources but not the C++17 glue or the vendored trees.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# ---------------------------------------------------------------------------
# The par2 glue
# ---------------------------------------------------------------------------
# Built with exceptions, as it catches par2's, and at par2's C++17, which
# ParPar's gfmat_inv.h also needs under libc++
add_library(par2_glue OBJECT src/par2.cc src/par2_parpar.cc)

set_target_properties(par2_glue PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)

# Only par2's public header, which is self-contained
target_include_directories(par2_glue PRIVATE src "${parpar_SOURCE_DIR}")
if(SKBUILD_SABI_VERSION)
    string(REGEX MATCH "^([0-9]+)\\.([0-9]+)" _ "${SKBUILD_SABI_VERSION}")
    math(EXPR LIMITED_API "(${CMAKE_MATCH_1} << 24) | (${CMAKE_MATCH_2} << 16)" OUTPUT_FORMAT HEXADECIMAL)
    target_link_libraries(par2_glue PRIVATE par2::par2 Python::SABIModule)
    target_compile_definitions(par2_glue PRIVATE Py_LIMITED_API=${LIMITED_API})
else()
    target_link_libraries(par2_glue PRIVATE par2::par2 Python::Module)
endif()

# ParPar's headers change with these, so they have to match its build
target_compile_definitions(par2_glue PRIVATE PARPAR_ENABLE_HASHER_MD5CRC PARPAR_INVERT_SUPPORT PARPAR_SLIM_GF16)

if(MSVC)
    # /EHsc because the glue catches par2's exceptions and the defaults omit it;
    # /utf-8 to match how the par2 libraries were compiled.
    target_compile_options(par2_glue PRIVATE /O2 /GS- /Gy /Oy /Oi /utf-8 /EHsc)
else()
    target_compile_options(par2_glue PRIVATE
        -Wno-unused-function -Wno-unused-parameter
        -fomit-frame-pointer -fno-rtti -O3 -fwrapv -pthread
    )
endif()

# ---------------------------------------------------------------------------
# The extension
# ---------------------------------------------------------------------------
set(SABCTOOLS_SABI "")
if(SKBUILD_SABI_VERSION)
    set(SABCTOOLS_SABI USE_SABI ${SKBUILD_SABI_VERSION})
endif()
python_add_library(sabctools MODULE ${SABCTOOLS_SABI} WITH_SOABI
    src/sabctools.cc
    src/yenc.cc
    src/crc32.cc
    src/sparse.cc
    src/filewriter.cc
    src/writebehind.cc
    src/utils.cc
    src/unlocked_ssl.cc
    $<TARGET_OBJECTS:par2_glue>
)

add_dependencies(sabctools parpar_built rapidyenc_built)

target_include_directories(sabctools PRIVATE src "${rapidyenc_SOURCE_DIR}")
target_compile_options(sabctools PRIVATE ${SABCTOOLS_FLAGS})
target_compile_definitions(sabctools PRIVATE SABCTOOLS_VERSION="${SABCTOOLS_VERSION}")

if(NOT MSVC)
    target_compile_options(sabctools PRIVATE -Wno-missing-field-initializers)
endif()

# Catches std::thread failing to start a writer
if(MSVC)
    set_source_files_properties(src/writebehind.cc PROPERTIES COMPILE_OPTIONS /EHsc)
else()
    set_source_files_properties(src/writebehind.cc PROPERTIES COMPILE_OPTIONS -fexceptions)
endif()

# The vendored archives go last: a static library only satisfies symbols already
# demanded to its left, and it is our own objects that demand them.
target_link_libraries(sabctools PRIVATE
    par2::par2
    ${parpar_ARCHIVES}
    ${rapidyenc_ARCHIVES}
    ${CMAKE_DL_LIBS}  # dlopen, for the unlocked SSL reads
)

if(SABCTOOLS_LINK_FLAGS)
    target_link_options(sabctools PRIVATE ${SABCTOOLS_LINK_FLAGS})
endif()

if(WIN32)
    target_link_libraries(sabctools PRIVATE ws2_32)
endif()

# May need to link libatomic
include(CheckCXXSourceCompiles)
set(atomic_probe "
#include <atomic>
#include <cstdint>
int main() {
    std::atomic<uint64_t> counter{0};
    counter.fetch_add(1, std::memory_order_relaxed);
    return (int)counter.load(std::memory_order_relaxed);
}
")
check_cxx_source_compiles("${atomic_probe}" ATOMIC64_WITHOUT_LIBATOMIC)
if(NOT ATOMIC64_WITHOUT_LIBATOMIC)
    set(CMAKE_REQUIRED_LIBRARIES atomic)
    check_cxx_source_compiles("${atomic_probe}" ATOMIC64_WITH_LIBATOMIC)
    unset(CMAKE_REQUIRED_LIBRARIES)
    if(NOT ATOMIC64_WITH_LIBATOMIC)
        message(FATAL_ERROR "64-bit atomics are unavailable with and without libatomic")
    endif()
    target_link_libraries(sabctools PRIVATE atomic)
endif()

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
# Named explicitly rather than installing src/ as a package: that directory is
# mostly C++ sources, none of which belong in the wheel.
install(TARGETS sabctools DESTINATION sabctools)
install(
    FILES
        src/__init__.py
        src/py.typed
        src/sabctools.pyi
    DESTINATION sabctools
)
