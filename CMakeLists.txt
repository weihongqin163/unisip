cmake_minimum_required(VERSION 3.16)
project(unisip CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

# ---------------------------------------------------------------------------
# pjproject
#
# We link the static libraries produced by pjproject's own configure/make,
# because pjproject 2.15.1 does not ship a usable pkg-config file from the
# plain make build. Point PJPROJECT_ROOT at the pjproject tree, or rely on the
# bundled copy under third_party/.
# ---------------------------------------------------------------------------
set(PJPROJECT_ROOT "${CMAKE_SOURCE_DIR}/third_party/pjproject"
    CACHE PATH "Path to the pjproject source/build tree")

find_package(Threads REQUIRED)

# pjproject names its output directories after the target triple.
if(NOT DEFINED PJ_TARGET_NAME)
    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        set(_pj_arch "${CMAKE_OSX_ARCHITECTURES}")
        if(NOT _pj_arch)
            execute_process(COMMAND uname -m OUTPUT_VARIABLE _pj_arch
                            OUTPUT_STRIP_TRAILING_WHITESPACE)
        endif()
        set(PJ_TARGET_NAME "${_pj_arch}-apple-darwin22.1.0")
    else()
        set(PJ_TARGET_NAME "${CMAKE_CXX_COMPILER_TARGET}")
        execute_process(COMMAND uname -m OUTPUT_VARIABLE _pj_machine
                        OUTPUT_STRIP_TRAILING_WHITESPACE)
        set(PJ_TARGET_NAME "${_pj_machine}-linux-gnu")
    endif()
endif()
set(PJ_TARGET_NAME "${PJ_TARGET_NAME}" CACHE STRING "pjproject target name")

# Locate the built static libraries. The suffix may differ, so glob it.
function(find_pj_lib out_var subdir basename)
    # pjproject appends the target triple to every archive, e.g.
    #   libpj-x86_64-unknown-linux-gnu.a
    #   libpjlib-util-x86_64-unknown-linux-gnu.a
    #   libpjsip-x86_64-unknown-linux-gnu.a
    #   libpjsip-simple-x86_64-unknown-linux-gnu.a
    #
    # A glob like `libpj*.a` therefore matches several unrelated libraries and
    # whichever sorts first wins. That silently linked libpjlib-util where libpj
    # was wanted, and libpjsip-simple where libpjsip was wanted, producing
    # undefined references to core symbols such as pjsip_param_clone.
    #
    # Match on the exact expected suffix instead of guessing: try the known
    # triples, then fall back to the sole archive whose name is exactly
    # "<basename>-<something>.a" with no extra '-' segments.
    set(_dir "${PJPROJECT_ROOT}/${subdir}/lib")
    set(_found "")

    # Preferred: exact names for the triples we build on.
    foreach(_triple
            "x86_64-unknown-linux-gnu"
            "aarch64-unknown-linux-gnu"
            "arm-apple-darwin22.1.0"
            "arm64-apple-darwin")
        if(EXISTS "${_dir}/${basename}-${_triple}.a")
            set(_found "${_dir}/${basename}-${_triple}.a")
            break()
        endif()
    endforeach()

    if(NOT _found)
        file(GLOB _candidates "${_dir}/${basename}-*.a")
        foreach(_c ${_candidates})
            get_filename_component(_name "${_c}" NAME)
            string(LENGTH "${basename}-" _prefix_len)
            string(SUBSTRING "${_name}" ${_prefix_len} -1 _rest)
            # A real triple never starts with another library's name segment.
            if(NOT _rest MATCHES "^(audiodev|videodev|codec|util|simple|ua|ua2)-")
                if(NOT _found)
                    set(_found "${_c}")
                endif()
            endif()
        endforeach()
    endif()

    if(NOT _found)
        message(FATAL_ERROR
            "pjproject library '${basename}' not found under ${_dir}. "
            "Build pjproject first (tools/build_pjproject.sh).")
    endif()
    set(${out_var} "${_found}" PARENT_SCOPE)
endfunction()

set(PJ_LIBS "")
foreach(_base
        pjsua2 pjsua pjsip-ua pjsip-simple pjsip
        pjsdp pjmedia-codec pjmedia-videodev pjmedia-audiodev pjmedia
        pjnath pjlib-util pj)
    if(_base STREQUAL "pj")
        find_pj_lib(_lib "pjlib" "libpj")
    elseif(_base STREQUAL "pjlib-util")
        # pj_cis_*, pj_base64_*, pj_dns_*, pj_xml_* live here.
        find_pj_lib(_lib "pjlib-util" "libpjlib-util")
    elseif(_base STREQUAL "pjnath")
        find_pj_lib(_lib "pjnath" "libpjnath")
    elseif(_base MATCHES "^pjsip|^pjsua")
        find_pj_lib(_lib "pjsip" "lib${_base}")
    else()
        find_pj_lib(_lib "pjmedia" "lib${_base}")
    endif()
    list(APPEND PJ_LIBS "${_lib}")
endforeach()

# Bundled third-party codecs and support libraries.
#
# These are OPTIONAL: pjproject only produces the ones its configure enabled.
# Building with --disable-libwebrtc (which tools/build_pjproject.sh does, since
# a mixer bridge needs no AEC) means libwebrtc is never created at all, and
# requiring it made a fresh clone fail to configure with
#   pjproject library 'libwebrtc' not found
# even though the build was perfectly correct. Probe, and skip what is absent.
foreach(_base srtp resample gsmcodec speex ilbccodec g7221codec yuv webrtc)
    file(GLOB _cand "${PJPROJECT_ROOT}/third_party/lib/lib${_base}-*.a")
    if(_cand)
        find_pj_lib(_lib "third_party" "lib${_base}")
        list(APPEND PJ_LIBS "${_lib}")
    else()
        message(STATUS "pjproject: lib${_base} not built, skipping")
    endif()
endforeach()

set(PJ_INCLUDE_DIRS
    "${PJPROJECT_ROOT}/pjsip/include"
    "${PJPROJECT_ROOT}/pjlib/include"
    "${PJPROJECT_ROOT}/pjlib-util/include"
    "${PJPROJECT_ROOT}/pjmedia/include"
    "${PJPROJECT_ROOT}/pjnath/include")
# NOTE: never add pjmedia/include/pjmedia-videodev to the include path. It
# contains an errno.h that shadows the system header and breaks libc++.
# Always include it as <pjmedia-videodev/videodev.h> instead.

# pjproject was configured with autoconf, so pjlib's config.h only pulls in the
# generated machine header (endianness, integer sizes, ...) when PJ_AUTOCONF is
# defined. Without it every pjlib header fails with
# "Endianness must be declared for this processor".
add_compile_definitions(PJ_AUTOCONF=1)

# ---------------------------------------------------------------------------
# unisip
# ---------------------------------------------------------------------------
add_executable(unisip
    src/main.cpp
    src/media/audio_port.cpp
    src/media/null_vid_dev.cpp
    src/sip/sip_client.cpp)

target_include_directories(unisip
    PRIVATE include
    PRIVATE ${PJ_INCLUDE_DIRS})

target_link_libraries(unisip PRIVATE ${PJ_LIBS} Threads::Threads)

if(APPLE)
    # The video device backend (metal_dev.o) and the CoreAudio device need the
    # native frameworks; pjproject's own link line lists them, so we must too.
    target_link_libraries(unisip PRIVATE
        "-framework AudioToolbox" "-framework CoreAudio"
        "-framework CoreFoundation" "-framework CoreVideo"
        "-framework VideoToolbox" "-framework AVFoundation"
        "-framework CoreMedia" "-framework CoreGraphics"
        "-framework QuartzCore" "-framework Metal" "-framework MetalKit"
        "-framework AppKit" "-framework Security"
        "-framework SystemConfiguration")

    # Third-party codecs pjmedia was built against. Discover them through
    # Homebrew when available, then fall back to plain library names.
    find_package(PkgConfig QUIET)
    foreach(_pkg ffmpeg opus vpx opencore-amrwb opencore-amrnb)
        if(PkgConfig_FOUND)
            pkg_check_modules(_pc_${_pkg} QUIET ${_pkg})
            if(_pc_${_pkg}_FOUND)
                target_include_directories(unisip PRIVATE ${_pc_${_pkg}_INCLUDE_DIRS})
                target_link_directories(unisip PRIVATE ${_pc_${_pkg}_LIBRARY_DIRS})
                target_link_libraries(unisip PRIVATE ${_pc_${_pkg}_LIBRARIES})
            endif()
        endif()
    endforeach()

    # Belt and braces: explicit names for the codecs pjmedia references.
    target_link_libraries(unisip PRIVATE
        avdevice avformat avcodec swscale avutil
        opus vpx opencore-amrnb opencore-amrwb)
    if(EXISTS "/opt/homebrew/lib")
        target_link_directories(unisip PRIVATE /opt/homebrew/lib)
        target_include_directories(unisip PRIVATE /opt/homebrew/include)
    endif()
else()
    find_package(PkgConfig REQUIRED)
    target_link_libraries(unisip PRIVATE
        ${CMAKE_DL_LIBS} m resolv)

    # The static pjproject archives were built against these libraries, so they
    # must be on the final link line too. pjproject ships no pkg-config file, so
    # discover them here rather than hard-coding names.
    #
    #   avcodec/avformat/avutil/swscale - H.264 (PJMEDIA_HAS_FFMPEG_VID_CODEC)
    #   ssl/crypto                      - SRTP, and TLS transports if enabled
    #   asound                          - ALSA audio device backend
    #   uuid                            - libuuid, used by pjlib on Linux
    foreach(_pkg libavcodec libavformat libavutil libswscale openssl alsa opus)
        pkg_check_modules(_m_${_pkg} QUIET ${_pkg})
        if(_m_${_pkg}_FOUND)
            target_include_directories(unisip PRIVATE ${_m_${_pkg}_INCLUDE_DIRS})
            target_link_directories(unisip PRIVATE ${_m_${_pkg}_LIBRARY_DIRS})
            target_link_libraries(unisip PRIVATE ${_m_${_pkg}_LIBRARIES})
        endif()
    endforeach()

    # Belt and braces for anything pkg-config did not report.
    target_link_libraries(unisip PRIVATE
        avcodec avformat avutil swscale
        ssl crypto asound uuid opus)

    find_library(UUID_LIB uuid)
    if(UUID_LIB)
        target_link_libraries(unisip PRIVATE ${UUID_LIB})
    endif()
endif()