cmake_minimum_required(VERSION 3.20)
project(SoundFlowFFmpeg C)

cmake_policy(SET CMP0135 NEW)

# LAME - Set macOS Deployment Target
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "10.13")
    message(STATUS "CMAKE_OSX_DEPLOYMENT_TARGET not set. Defaulting to ${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif()

# Helper – normalise CPU names that vary between OSes / toolchains
function(normalise_arch IN OUT)
    string(TOLOWER "${IN}" _arch)
    if(_arch STREQUAL "x86_64" OR _arch STREQUAL "amd64")
        set(${OUT} "x64"      PARENT_SCOPE)
    elseif(_arch STREQUAL "i686" OR _arch STREQUAL "x86")
        set(${OUT} "x86"      PARENT_SCOPE)
    elseif(_arch MATCHES "^armv?7")
        set(${OUT} "arm"      PARENT_SCOPE)
    elseif(_arch STREQUAL "aarch64" OR _arch STREQUAL "arm64")
        set(${OUT} "arm64"    PARENT_SCOPE)
    else()
        set(${OUT} "${_arch}" PARENT_SCOPE)   # fall-through
    endif()
endfunction()

# Platform / RID detection
if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(TARGET_OS "win")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|AARCH64")
        normalise_arch("${CMAKE_SYSTEM_PROCESSOR}" TARGET_ARCH)
    elseif(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(TARGET_ARCH "x64")
    elseif(CMAKE_SIZEOF_VOID_P EQUAL 4)
        set(TARGET_ARCH "x86")
    else()
        # Fallback for any other unforeseen cases
        normalise_arch("${CMAKE_SYSTEM_PROCESSOR}" TARGET_ARCH)
    endif()

elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(TARGET_OS "linux")
    normalise_arch("${CMAKE_SYSTEM_PROCESSOR}" TARGET_ARCH)

elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(TARGET_OS "osx")
    normalise_arch("${CMAKE_SYSTEM_PROCESSOR}" TARGET_ARCH)

else()
    message(FATAL_ERROR "Unsupported platform ${CMAKE_SYSTEM_NAME}: only Windows, Linux and macOS are built.")
endif()

# Set symbolic linker flags for ELF-based systems
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(CMAKE_SHARED_LINKER_FLAGS "-Wl,-Bsymbolic")
endif()

# .NET-style RID and output layout
set(RUNTIME_ID "${TARGET_OS}-${TARGET_ARCH}")
set(OUTPUT_DIR "${CMAKE_BINARY_DIR}/runtimes/${RUNTIME_ID}/native")
set(FFMPEG_INSTALL_DIR "${CMAKE_BINARY_DIR}/ffmpeg-install")
# LAME, libogg, libvorbis and libopus go into one folder, so FFmpeg finds them all in one place.
set(CODEC_INSTALL_DIR "${CMAKE_BINARY_DIR}/codec-install")

# FFmpeg & LAME download parameters
set(FFMPEG_VERSION "8.0.4")
set(FFMPEG_URL "https://ffmpeg.org/releases/ffmpeg-${FFMPEG_VERSION}.tar.gz")
set(LAME_URL "https://downloads.sourceforge.net/project/lame/lame/3.100/lame-3.100.tar.gz")

# libogg, libvorbis and libopus are cloned at a fixed tag (its commit is in the comment) and not
# downloaded as archives, because libopus takes its version number from git.
set(OGG_GIT_URL "https://github.com/xiph/ogg.git")
set(OGG_GIT_TAG "v1.3.6")        # be05b13e98b048f0b5a0f5fa8ce514d56db5f822
set(VORBIS_GIT_URL "https://github.com/xiph/vorbis.git")
set(VORBIS_GIT_TAG "v1.3.7")     # 0657aee69dec8508a0011f47f3b69d7538e9d262
set(OPUS_GIT_URL "https://github.com/xiph/opus.git")
set(OPUS_GIT_TAG "v1.6.1")       # 22244de5a79bd1d6d623c32e72bf1954b56235be

if(NOT CMAKE_BUILD_PARALLEL_LEVEL)
    set(CMAKE_BUILD_PARALLEL_LEVEL 1)
endif()

# Common LAME Configure Flags
set(LAME_COMMON_FLAGS
    --disable-shared
    --enable-static
    --with-pic
    --disable-frontend
    --disable-decoder
)

# Common FFmpeg Configure Flags
set(FFMPEG_COMMON_FLAGS
        --disable-gpl
        --disable-nonfree

        # Build Type
        --disable-shared
        --enable-static
        --enable-pic
        --disable-symver
        

        # External codec libraries: LAME (MP3), libvorbis (Ogg Vorbis) and libopus (Opus).
        # FFmpeg has no good encoders for these of its own. The flags below switch them on and say
        # where the copies built here are (-I headers, -L library files). pkg-config, a tool that reports how
        # to use an installed library, is limited to that same folder (PKG_CONFIG_LIBDIR).
        --enable-libmp3lame
        --enable-libvorbis
        --enable-libopus
        --pkg-config-flags=--static
        "--extra-cflags=-I${CODEC_INSTALL_DIR}/include"
        "--extra-ldflags=-L${CODEC_INSTALL_DIR}/lib"
        # libvorbis's pkg-config file forgets the math library, so name it here
        --extra-libs=-lm

        # General Disables
        --disable-doc
        --disable-debug
        --disable-avdevice
        --disable-swscale
        --disable-programs
        --disable-avfilter
        --disable-network
        --disable-zlib
        --disable-lzma
        --disable-bzlib
        --disable-iconv
        --disable-libxcb
        --disable-bsfs
        --disable-filters
        --disable-parsers
        --disable-indevs
        --disable-outdevs
        --disable-encoders
        --disable-decoders
        --disable-hwaccels
        --disable-nvenc
        --disable-videotoolbox
        --disable-audiotoolbox

        # Enabled Protocols
        --disable-protocols
        --enable-protocol=file
        --enable-protocol=pipe

        # Enabled Demuxers
        --enable-demuxer=image2
        --enable-demuxer=aac
        --enable-demuxer=ac3
        --enable-demuxer=aiff
        --enable-demuxer=ape
        --enable-demuxer=asf
        --enable-demuxer=au
        --enable-demuxer=avi
        --enable-demuxer=flac
        --enable-demuxer=flv
        --enable-demuxer=matroska
        --enable-demuxer=mov
        --enable-demuxer=m4v
        --enable-demuxer=mp3
        --enable-demuxer=mpc
        --enable-demuxer=mpc8
        --enable-demuxer=ogg
        --enable-demuxer=pcm_alaw
        --enable-demuxer=pcm_mulaw
        --enable-demuxer=pcm_f64be
        --enable-demuxer=pcm_f64le
        --enable-demuxer=pcm_f32be
        --enable-demuxer=pcm_f32le
        --enable-demuxer=pcm_s32be
        --enable-demuxer=pcm_s32le
        --enable-demuxer=pcm_s24be
        --enable-demuxer=pcm_s24le
        --enable-demuxer=pcm_s16be
        --enable-demuxer=pcm_s16le
        --enable-demuxer=pcm_s8
        --enable-demuxer=pcm_u32be
        --enable-demuxer=pcm_u32le
        --enable-demuxer=pcm_u24be
        --enable-demuxer=pcm_u24le
        --enable-demuxer=pcm_u16be
        --enable-demuxer=pcm_u16le
        --enable-demuxer=pcm_u8
        --enable-demuxer=rm
        --enable-demuxer=shorten
        --enable-demuxer=tak
        --enable-demuxer=tta
        --enable-demuxer=wav
        --enable-demuxer=wv
        --enable-demuxer=xwma
        --enable-demuxer=dsf

        # Enabled Decoders
        --enable-decoder=aac
        --enable-decoder=aac_latm
        --enable-decoder=ac3
        --enable-decoder=alac
        --enable-decoder=als
        --enable-decoder=ape
        --enable-decoder=atrac1
        --enable-decoder=atrac3
        --enable-decoder=eac3
        --enable-decoder=flac
        --enable-decoder=gsm
        --enable-decoder=gsm_ms
        --enable-decoder=mp1
        --enable-decoder=mp1float
        --enable-decoder=mp2
        --enable-decoder=mp2float
        --enable-decoder=mp3
        --enable-decoder=mp3adu
        --enable-decoder=mp3adufloat
        --enable-decoder=mp3float
        --enable-decoder=mp3on4
        --enable-decoder=mp3on4float
        --enable-decoder=mpc7
        --enable-decoder=mpc8
        --enable-decoder=opus
        --enable-decoder=ra_144
        --enable-decoder=ra_288
        --enable-decoder=ralf
        --enable-decoder=shorten
        --enable-decoder=tak
        --enable-decoder=tta
        --enable-decoder=vorbis
        --enable-decoder=wavpack
        --enable-decoder=wmalossless
        --enable-decoder=wmapro
        --enable-decoder=wmav1
        --enable-decoder=wmav2
        --enable-decoder=wmavoice
        --enable-decoder=pcm_alaw
        --enable-decoder=pcm_bluray
        --enable-decoder=pcm_dvd
        --enable-decoder=pcm_f32be
        --enable-decoder=pcm_f32le
        --enable-decoder=pcm_f64be
        --enable-decoder=pcm_f64le
        --enable-decoder=pcm_lxf
        --enable-decoder=pcm_mulaw
        --enable-decoder=pcm_s8
        --enable-decoder=pcm_s8_planar
        --enable-decoder=pcm_s16be
        --enable-decoder=pcm_s16be_planar
        --enable-decoder=pcm_s16le
        --enable-decoder=pcm_s16le_planar
        --enable-decoder=pcm_s24be
        --enable-decoder=pcm_s24daud
        --enable-decoder=pcm_s24le
        --enable-decoder=pcm_s24le_planar
        --enable-decoder=pcm_s32be
        --enable-decoder=pcm_s32le
        --enable-decoder=pcm_s32le_planar
        --enable-decoder=pcm_u8
        --enable-decoder=pcm_u16be
        --enable-decoder=pcm_u16le
        --enable-decoder=pcm_u24be
        --enable-decoder=pcm_u24le
        --enable-decoder=pcm_u32be
        --enable-decoder=pcm_u32le
        --enable-decoder=dsd_lsbf
        --enable-decoder=dsd_msbf
        --enable-decoder=dsd_lsbf_planar
        --enable-decoder=dsd_msbf_planar

        # Enabled Parsers
        --enable-parser=aac
        --enable-parser=aac_latm
        --enable-parser=ac3
        --enable-parser=cook
        --enable-parser=dca
        --enable-parser=flac
        --enable-parser=gsm
        --enable-parser=mpegaudio
        --enable-parser=tak
        --enable-parser=vorbis

        # Enabled Muxers
        --enable-muxer=ac3
        --enable-muxer=adts
        --enable-muxer=aiff
        --enable-muxer=alaw
        --enable-muxer=flac
        --enable-muxer=ipod
        --enable-muxer=matroska
        --enable-muxer=mp2
        --enable-muxer=mp3
        --enable-muxer=mulaw
        --enable-muxer=ogg
        --enable-muxer=opus
        --enable-muxer=pcm_f32le
        --enable-muxer=pcm_f64le
        --enable-muxer=pcm_s16be
        --enable-muxer=pcm_s16le
        --enable-muxer=pcm_s24be
        --enable-muxer=pcm_s24le
        --enable-muxer=pcm_s32be
        --enable-muxer=pcm_s32le
        --enable-muxer=pcm_s8
        --enable-muxer=pcm_u8
        --enable-muxer=tta
        --enable-muxer=wav
        --enable-muxer=wv

        # Enabled Encoders
        # Lossy and Lossless encoders
        --enable-encoder=aac
        --enable-encoder=ac3
        --enable-encoder=alac
        --enable-encoder=eac3
        --enable-encoder=flac
        --enable-encoder=mp2
        --enable-encoder=libmp3lame
        --enable-encoder=nellymoser
        --enable-encoder=libopus
        --enable-encoder=sbc
        --enable-encoder=sonic
        --enable-encoder=tta
        --enable-encoder=libvorbis
        --enable-encoder=wavpack
        --enable-encoder=wmav1
        --enable-encoder=wmav2

        # PCM (Uncompressed) encoders
        --enable-encoder=pcm_alaw
        --enable-encoder=pcm_mulaw
        --enable-encoder=pcm_f32be
        --enable-encoder=pcm_f32le
        --enable-encoder=pcm_f64be
        --enable-encoder=pcm_f64le
        --enable-encoder=pcm_s8
        --enable-encoder=pcm_s8_planar
        --enable-encoder=pcm_s16be
        --enable-encoder=pcm_s16be_planar
        --enable-encoder=pcm_s16le
        --enable-encoder=pcm_s16le_planar
        --enable-encoder=pcm_s24be
        --enable-encoder=pcm_s24daud
        --enable-encoder=pcm_s24le
        --enable-encoder=pcm_s24le_planar
        --enable-encoder=pcm_s32be
        --enable-encoder=pcm_s32le
        --enable-encoder=pcm_s32le_planar
        --enable-encoder=pcm_s64be
        --enable-encoder=pcm_s64le
        --enable-encoder=pcm_u8
        --enable-encoder=pcm_u16be
        --enable-encoder=pcm_u16le
        --enable-encoder=pcm_u24be
        --enable-encoder=pcm_u24le
        --enable-encoder=pcm_u32be
        --enable-encoder=pcm_u32le
)

# Re-enable ffmpeg / ffprobe ONLY when we build natively
if(NOT CMAKE_CROSSCOMPILING)
    list(APPEND FFMPEG_COMMON_FLAGS
            --enable-ffmpeg
            --enable-ffprobe)
endif()

# Per-platform additions
if(TARGET_OS STREQUAL "win")
    if(TARGET_ARCH STREQUAL "x64")
        set(FFMPEG_ARCH "x86_64")
    elseif(TARGET_ARCH STREQUAL "x86")
        set(FFMPEG_ARCH "x86")
    elseif(TARGET_ARCH STREQUAL "arm64")
        set(FFMPEG_ARCH "aarch64")
    endif()

    # LAME MinGW setup
    list(APPEND LAME_COMMON_FLAGS --host=${FFMPEG_ARCH}-w64-mingw32)

    list(APPEND FFMPEG_COMMON_FLAGS
            --target-os=mingw32
            --arch=${FFMPEG_ARCH}
            "--extra-cflags=-O2 -static -static-libgcc -static-libstdc++"
            "--extra-ldflags=-static")

    if(CMAKE_CROSSCOMPILING)
        list(APPEND FFMPEG_COMMON_FLAGS --cross-prefix=${FFMPEG_ARCH}-w64-mingw32-)
    endif()

elseif(TARGET_OS STREQUAL "osx")
    if(TARGET_ARCH STREQUAL "x64")
        set(FFMPEG_ARCH "x86_64")
        set(MACOS_ARCH_CLANG "x86_64")
        set(MACOS_TARGET "x86_64-apple-darwin")
    else()
        set(FFMPEG_ARCH "aarch64")
        set(MACOS_ARCH_CLANG "arm64")
        set(MACOS_TARGET "aarch64-apple-darwin")
    endif()

    # LAME macOS setup
    list(APPEND LAME_COMMON_FLAGS
            --host=${MACOS_TARGET}
            "CFLAGS=-arch ${MACOS_ARCH_CLANG} -mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET} -Wno-implicit-function-declaration"
            "LDFLAGS=-arch ${MACOS_ARCH_CLANG} -mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}")

    list(APPEND FFMPEG_COMMON_FLAGS
            --target-os=darwin
            --arch=${FFMPEG_ARCH}
            --enable-cross-compile
            "--extra-cflags=-target ${MACOS_TARGET} -mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}"
            "--extra-ldflags=-target ${MACOS_TARGET} -mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}"
            --enable-runtime-cpudetect)

elseif(TARGET_OS STREQUAL "linux")
    if(TARGET_ARCH STREQUAL "x64")
        set(FFMPEG_ARCH "x86_64")
    elseif(TARGET_ARCH STREQUAL "arm")
        set(FFMPEG_ARCH "arm")
        set(LINUX_CROSS_PREFIX "arm-linux-gnueabihf-")
    else()
        set(FFMPEG_ARCH "aarch64")
        set(LINUX_CROSS_PREFIX "aarch64-linux-gnu-")
    endif()

    # LAME Linux setup
    if(CMAKE_CROSSCOMPILING)
        # remove the trailing dash from prefix to get the host
        string(REGEX REPLACE "-$" "" LAME_HOST "${LINUX_CROSS_PREFIX}")
        list(APPEND LAME_COMMON_FLAGS --host=${LAME_HOST})
    endif()

    list(APPEND FFMPEG_COMMON_FLAGS
            --target-os=linux
            --arch=${FFMPEG_ARCH}
            --enable-pic)

    # --pkg-config: FFmpeg would look for "<cross prefix>pkg-config", which Ubuntu does not have. The normal
    # pkg-config does the job, it is pointed at the libraries built here with PKG_CONFIG_LIBDIR below.
    if(CMAKE_CROSSCOMPILING)
        list(APPEND FFMPEG_COMMON_FLAGS
                --enable-cross-compile
                --cross-prefix=${LINUX_CROSS_PREFIX}
                --pkg-config=pkg-config)
    endif()

endif()

# External build of FFmpeg
find_program(BASH_EXECUTABLE bash REQUIRED)

find_program(MAKE_EXECUTABLE NAMES gmake make HINTS "C:/msys64/usr/bin" "/usr/bin")
if(NOT MAKE_EXECUTABLE)
    message(FATAL_ERROR "Could not find 'make' or 'gmake'. It is required to build FFmpeg/LAME via autotools.")
endif()
message(STATUS "Using Make program: ${MAKE_EXECUTABLE}")

include(ExternalProject)

# Settings shared by the three CMake based codec libraries (static, position independent, one install folder)
set(CODEC_CMAKE_ARGS
    -DCMAKE_BUILD_TYPE=Release
    -DBUILD_SHARED_LIBS=OFF
    -DBUILD_TESTING=OFF
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    -DCMAKE_INSTALL_PREFIX=${CODEC_INSTALL_DIR}
    -DCMAKE_INSTALL_LIBDIR=lib
    -DCMAKE_PREFIX_PATH=${CODEC_INSTALL_DIR}
    # libvorbis asks for CMake 2.8 and CMake 4 refuses that unless told to carry on
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5
)

# Hand the target platform on to those three builds: a toolchain file, the macOS settings, or the
# compiler of a cross build. A native build needs nothing, its defaults are right.
foreach(_var CMAKE_TOOLCHAIN_FILE
             CMAKE_OSX_ARCHITECTURES CMAKE_OSX_DEPLOYMENT_TARGET CMAKE_OSX_SYSROOT)
    if(DEFINED ${_var} AND NOT "${${_var}}" STREQUAL "")
        list(APPEND CODEC_CMAKE_ARGS "-D${_var}=${${_var}}")
    endif()
endforeach()
if(CMAKE_CROSSCOMPILING AND NOT CMAKE_TOOLCHAIN_FILE)
    list(APPEND CODEC_CMAKE_ARGS
        -DCMAKE_SYSTEM_NAME=${CMAKE_SYSTEM_NAME}
        -DCMAKE_SYSTEM_PROCESSOR=${CMAKE_SYSTEM_PROCESSOR}
        -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER})
endif()

# LOG_OUTPUT_ON_FAILURE (in every block below) prints the output of a step that failed, so the reason
# shows in the GitHub Actions log. Otherwise it only ends up in a log file there.

# LAME Dependency
ExternalProject_Add(lame_dependency
    URL               ${LAME_URL}
    PREFIX            ${CMAKE_BINARY_DIR}/lame
    INSTALL_DIR       ${CODEC_INSTALL_DIR}
    BUILD_IN_SOURCE   1
    CONFIGURE_COMMAND ${BASH_EXECUTABLE} <SOURCE_DIR>/configure
                      --prefix=${CODEC_INSTALL_DIR}
                      ${LAME_COMMON_FLAGS}
    BUILD_COMMAND     ${MAKE_EXECUTABLE} -j${CMAKE_BUILD_PARALLEL_LEVEL}
    INSTALL_COMMAND   ${MAKE_EXECUTABLE} install
    LOG_DOWNLOAD      1
    LOG_CONFIGURE     1
    LOG_BUILD         1
    LOG_INSTALL       1
    LOG_OUTPUT_ON_FAILURE 1
)

# libogg, libvorbis (Ogg Vorbis files) and libopus (Opus files)
ExternalProject_Add(ogg_dependency
    GIT_REPOSITORY    ${OGG_GIT_URL}
    GIT_TAG           ${OGG_GIT_TAG}
    GIT_SHALLOW       1
    PREFIX            ${CMAKE_BINARY_DIR}/ogg
    INSTALL_DIR       ${CODEC_INSTALL_DIR}
    CMAKE_ARGS        ${CODEC_CMAKE_ARGS} -DINSTALL_DOCS=OFF
    LOG_DOWNLOAD      1
    LOG_CONFIGURE     1
    LOG_BUILD         1
    LOG_INSTALL       1
    LOG_OUTPUT_ON_FAILURE 1
)

ExternalProject_Add(vorbis_dependency
    DEPENDS           ogg_dependency
    GIT_REPOSITORY    ${VORBIS_GIT_URL}
    GIT_TAG           ${VORBIS_GIT_TAG}
    GIT_SHALLOW       1
    PREFIX            ${CMAKE_BINARY_DIR}/vorbis
    INSTALL_DIR       ${CODEC_INSTALL_DIR}
    CMAKE_ARGS        ${CODEC_CMAKE_ARGS}
    LOG_DOWNLOAD      1
    LOG_CONFIGURE     1
    LOG_BUILD         1
    LOG_INSTALL       1
    LOG_OUTPUT_ON_FAILURE 1
)

# libopus has ARM speed-ups that do not build on two targets: 32-bit ARM Linux (its cross compiler has no
# NEON by default) and Windows ARM64 (libopus has no CPU detection there). Those two use its plain C code.
set(OPUS_EXTRA_ARGS "")
if((TARGET_OS STREQUAL "linux" AND TARGET_ARCH STREQUAL "arm") OR (TARGET_OS STREQUAL "win" AND TARGET_ARCH STREQUAL "arm64"))
    set(OPUS_EXTRA_ARGS -DOPUS_DISABLE_INTRINSICS=ON)
endif()

ExternalProject_Add(opus_dependency
    GIT_REPOSITORY    ${OPUS_GIT_URL}
    GIT_TAG           ${OPUS_GIT_TAG}
    GIT_SHALLOW       1
    PREFIX            ${CMAKE_BINARY_DIR}/opus
    INSTALL_DIR       ${CODEC_INSTALL_DIR}
    CMAKE_ARGS        ${CODEC_CMAKE_ARGS}
                      ${OPUS_EXTRA_ARGS}
                      -DOPUS_BUILD_PROGRAMS=OFF
                      -DOPUS_BUILD_TESTING=OFF
                      -DOPUS_INSTALL_PKG_CONFIG_MODULE=ON
    LOG_DOWNLOAD      1
    LOG_CONFIGURE     1
    LOG_BUILD         1
    LOG_INSTALL       1
    LOG_OUTPUT_ON_FAILURE 1
)

ExternalProject_Add(ffmpeg_dependency
        DEPENDS           lame_dependency vorbis_dependency opus_dependency
        URL               ${FFMPEG_URL}
        PREFIX            ${CMAKE_BINARY_DIR}/ffmpeg
        INSTALL_DIR       ${FFMPEG_INSTALL_DIR}
        BUILD_IN_SOURCE   1
        CONFIGURE_COMMAND ${CMAKE_COMMAND} -E env "PKG_CONFIG_LIBDIR=${CODEC_INSTALL_DIR}/lib/pkgconfig"
                          ${BASH_EXECUTABLE} <SOURCE_DIR>/configure
                          --prefix=${FFMPEG_INSTALL_DIR}
                          ${FFMPEG_COMMON_FLAGS}
        BUILD_COMMAND     ${MAKE_EXECUTABLE} -j${CMAKE_BUILD_PARALLEL_LEVEL}
        INSTALL_COMMAND   ${MAKE_EXECUTABLE} install
        LOG_DOWNLOAD      1
        LOG_CONFIGURE     1
        LOG_BUILD         1
        LOG_INSTALL       1
        LOG_OUTPUT_ON_FAILURE 1
)

# SoundFlow library
add_library(soundflow-ffmpeg SHARED
        soundflow-ffmpeg.c
        soundflow-ffmpeg.h)

add_dependencies(soundflow-ffmpeg ffmpeg_dependency)

# Naming / output
if(TARGET_OS STREQUAL "win")
    set_target_properties(soundflow-ffmpeg PROPERTIES
            PREFIX "" SUFFIX ".dll" OUTPUT_NAME "soundflow-ffmpeg")
elseif(TARGET_OS STREQUAL "linux")
    set_target_properties(soundflow-ffmpeg PROPERTIES
            PREFIX "lib" SUFFIX ".so" OUTPUT_NAME "soundflow-ffmpeg")
elseif(TARGET_OS STREQUAL "osx")
    set_target_properties(soundflow-ffmpeg PROPERTIES
            PREFIX "lib" SUFFIX ".dylib" OUTPUT_NAME "soundflow-ffmpeg")
endif()

set_target_properties(soundflow-ffmpeg PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY  "${OUTPUT_DIR}"
        LIBRARY_OUTPUT_DIRECTORY  "${OUTPUT_DIR}"
        ARCHIVE_OUTPUT_DIRECTORY  "${OUTPUT_DIR}")

# Include / link against FFmpeg
target_include_directories(soundflow-ffmpeg PRIVATE
        ${FFMPEG_INSTALL_DIR}/include)

target_link_directories(soundflow-ffmpeg PRIVATE
        ${FFMPEG_INSTALL_DIR}/lib
        ${CODEC_INSTALL_DIR}/lib)

# Link libraries by name (FFmpeg first, the codec libraries it uses after it).
target_link_libraries(soundflow-ffmpeg PRIVATE
        avformat avcodec swresample avutil
        mp3lame vorbisenc vorbis ogg opus)

# Platform system libraries
if(TARGET_OS STREQUAL "win")
    target_link_libraries(soundflow-ffmpeg PRIVATE
            bcrypt secur32 ws2_32 iphlpapi)
    target_link_options(soundflow-ffmpeg PRIVATE
            -static -static-libgcc -static-libstdc++)
elseif(TARGET_OS STREQUAL "osx")
    find_library(CORE_FOUNDATION_FRAMEWORK CoreFoundation)
    find_library(VIDEO_TOOLBOX_FRAMEWORK VideoToolbox)
    find_library(AUDIO_TOOLBOX_FRAMEWORK AudioToolbox)
    target_link_libraries(soundflow-ffmpeg PRIVATE
            m pthread
            ${CORE_FOUNDATION_FRAMEWORK}
            ${VIDEO_TOOLBOX_FRAMEWORK}
            ${AUDIO_TOOLBOX_FRAMEWORK})
elseif(TARGET_OS STREQUAL "linux")
    target_link_libraries(soundflow-ffmpeg PRIVATE m pthread)
endif()