# Common helper to generate build-time resources with fallback
include(cmake/GeneratedResource.cmake)
# SPDX-License-Identifier: Apache-2.0
# Copyright (C) 2020-2025 Raspberry Pi Ltd

cmake_minimum_required(VERSION 3.22)
OPTION (ENABLE_CHECK_VERSION "Check for version updates" ON)
OPTION (ENABLE_TELEMETRY "Enable sending telemetry" ON)
OPTION (BUILD_EMBEDDED "Build for Embedded Imager" OFF)
OPTION (BUILD_CLI_ONLY "Build CLI-only version without GUI components" OFF)
# Test-only hooks, for src/test/embedded_scaling to drive and photograph the UI.
# They give anything that can set the process environment a screen capture
# written to a path of its choosing, in a binary the embedded image runs as
# root, so they are compiled out unless a test build asks for them.
OPTION (ENABLE_TEST_HOOKS "Build test-only UI hooks (screenshot capture). Never enable for a release build." OFF)

# We use FetchContent_Populate() instead of FetchContent_MakeAvailable() to allow EXCLUDE_FROM_ALL
# This prevents the dependencies from being built by default, which is our desired behavior
# CMP0169 warns about this usage, but we intentionally want the old behavior
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()

# OVERRIDE_FIND_PACKAGE is only available in CMake 3.24+
# Create a variable to conditionally use it
if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.24")
    set(USE_OVERRIDE_FIND_PACKAGE "OVERRIDE_FIND_PACKAGE")
else()
    set(USE_OVERRIDE_FIND_PACKAGE "")
endif()

set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "Which macOS architectures to build for")

# Nothing in a compile command names the macOS SDK: CMAKE_OSX_SYSROOT is left
# empty, so no -isysroot is emitted and clang resolves the SDK itself. An OS
# upgrade therefore changes no command line, nothing rebuilds, and the tree goes
# on linking objects built against the old SDK beside ones built against the new
# -- a "conflicting values" warning per object, and a mixed build nobody chose.
# The build system cannot notice this, so notice it here.
if(APPLE)
    execute_process(COMMAND xcrun --show-sdk-version
                    OUTPUT_VARIABLE RPI_IMAGER_SDK_VERSION
                    OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET)
    if(RPI_IMAGER_SDK_VERSION)
        if(DEFINED RPI_IMAGER_CONFIGURED_SDK AND
           NOT RPI_IMAGER_SDK_VERSION STREQUAL RPI_IMAGER_CONFIGURED_SDK)
            message(FATAL_ERROR
                "macOS SDK changed since this build tree was configured "
                "(${RPI_IMAGER_CONFIGURED_SDK} -> ${RPI_IMAGER_SDK_VERSION}). "
                "Delete the build directory and configure again -- the build "
                "system cannot see the SDK, so it will not rebuild for it.")
        endif()
        set(RPI_IMAGER_CONFIGURED_SDK "${RPI_IMAGER_SDK_VERSION}" CACHE INTERNAL
            "macOS SDK version this build tree was configured against")
    endif()
endif()

project(rpi-imager LANGUAGES CXX C)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # 32-bit off_t wraps at 2 GiB and fails every larger device write (#1801).
    # Set through the flags so the vendored trees' configure probes see it too.
    #
    # _TIME_BITS is deliberately left at the toolchain default: time_t crosses
    # into the distribution's GnuTLS (via curl), so it must match the ABI
    # those libraries were built with -- 32-bit on bookworm, 64-bit on trixie.
    string(APPEND CMAKE_C_FLAGS " -D_FILE_OFFSET_BITS=64")
    string(APPEND CMAKE_CXX_FLAGS " -D_FILE_OFFSET_BITS=64")
endif()

find_package(Git QUIET)

# Build-time version: re-runs `git describe` on every build so that dirty
# state and new commits are detected without needing to re-configure.
# Generates:
#   imager_version.h          — C++ header with #define IMAGER_VERSION_STR
#   imager_version_vars.cmake — CMake include file for build-time template substitution
set(IMAGER_VERSION_VARS "${CMAKE_CURRENT_BINARY_DIR}/imager_version_vars.cmake")
add_custom_target(generate_version ALL
    COMMAND ${CMAKE_COMMAND}
        -DGIT_EXECUTABLE=${GIT_EXECUTABLE}
        -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateVersion.cmake
    BYPRODUCTS
        ${CMAKE_CURRENT_BINARY_DIR}/imager_version.h
        ${CMAKE_CURRENT_BINARY_DIR}/imager_version_vars.cmake
    COMMENT "Checking build-time version via git describe"
    VERBATIM
)

# Path to the generic build-time template substitution script
set(CONFIGURE_VERSIONED_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ConfigureVersionedFile.cmake")

# Make the generated header includable; C++ code uses:
#   #include "imager_version.h"
# instead of relying on a -D compile definition.
include_directories(${CMAKE_CURRENT_BINARY_DIR})
set(CMAKE_INCLUDE_CURRENT_DIR ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# One place to define the Windows callback IPC port
set(IMAGER_CALLBACK_PORT "49629" CACHE STRING "TCP port for rpi-imager callback relay on Windows")

# Is this an instrumented build? Asked once, here, because both the
# optimisation level and LTO below have to yield to it.
#
# The fuzzers count. Their -fsanitize flags are set per target rather than in
# CMAKE_CXX_FLAGS, so the probe below cannot see them -- and leaving LTO on
# builds the vendored archives as bitcode, which the link then cannot read
# ("file format not recognized") because a target without -flto gets no
# plugin. Declared here rather than beside add_subdirectory(test/fuzz) so that
# it is known before this decision is made.
option(RPI_IMAGER_FUZZERS "Build the libFuzzer harnesses (requires Clang)" OFF)

string(FIND "${CMAKE_CXX_FLAGS} ${CMAKE_C_FLAGS}" "-fsanitize" _rpi_sanitised)
if(_rpi_sanitised GREATER_EQUAL 0 OR RPI_IMAGER_FUZZERS)
    set(_rpi_instrumented TRUE)
else()
    set(_rpi_instrumented FALSE)
endif()

# GNU ld exports an executable's symbols that a linked DSO imports, so the
# bundled static zlib 1.4 interposed part of the AppImage's libz.so.1 and
# libpng crashed mixing the two. Sanitiser runtimes are static archives that
# must export, hence the exception.
function(rpi_imager_hide_static_symbols target)
    if(UNIX AND NOT APPLE AND _rpi_sanitised LESS 0)
        target_link_options(${target} PRIVATE "LINKER:--exclude-libs,ALL")
    endif()
endfunction()

# Apply optimization flags globally to all targets (including bundled dependencies)
if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo" OR CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
    # Use -Os instead of -O3 for better code size vs performance balance
    # Enable function and data sections for dead code elimination
    #
    # Except under a sanitiser. GCC 14 at -Os with -fsanitize=undefined calls
    # std::__shared_ptr<std::filesystem::_Dir>'s defaulted constructor without
    # emitting it, so anything reaching for a directory_iterator fails to
    # link. -O1 sidesteps the bug and suits a sanitiser run better anyway.
    if(NOT _rpi_instrumented)
        add_compile_options(-Os)
    else()
        add_compile_options(-O1)
        message(STATUS "Instrumented build: -O1 in place of -Os")
    endif()
    add_compile_options(-ffunction-sections -fdata-sections)
    
    # Enable dead code elimination at link time (for executables and shared libraries only)
    if(APPLE)
        # macOS uses -dead_strip instead of --gc-sections
        add_link_options(-Wl,-dead_strip)
    elseif(UNIX)
        # Linux uses --gc-sections
        add_link_options(-Wl,--gc-sections)
    elseif(WIN32)
        # Windows with MinGW uses --gc-sections
        add_link_options(-Wl,--gc-sections)
    endif()
    
    # Enable Link Time Optimization (LTO) for non-Windows targets.
    #
    # Not under a sanitiser. This is set unconditionally rather than as a
    # cache entry, so it overrode -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF on
    # the command line and the vendored libraries were still built as LTO
    # objects; linking them then needs the plugin that -fno-lto suppresses.
    # The effect was that no sanitiser build could be configured at all,
    # which is why UndefinedBehaviorSanitizer had never been run against
    # this tree.
    if(NOT WIN32 AND NOT _rpi_instrumented)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
    elseif(_rpi_instrumented)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION FALSE)
        message(STATUS "Instrumented build: LTO disabled")
    endif()
    
    # Only add build-type specific flags (optimization and sections flags are already added globally above)
    set(CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE} -DNDEBUG")
    set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} -DNDEBUG")
    set(CMAKE_C_FLAGS_MINSIZEREL "${CMAKE_C_FLAGS_MINSIZEREL} -DNDEBUG")
    set(CMAKE_CXX_FLAGS_MINSIZEREL "${CMAKE_CXX_FLAGS_MINSIZEREL} -DNDEBUG")
    # RelWithDebInfo keeps debug info, so no -DNDEBUG for that build type
endif()

#add_compile_options("-fsanitize=address")
#add_link_options("-fsanitize=address")

# Coverage instrumentation. Off by default; when on, test/ grows a `coverage`
# target that runs the CTest suite and renders an HTML report.
#
# Deliberately global rather than per-target. Most of what we would want a gap
# report for has no test binary of its own -- downloadthread.cpp is reached
# only from the app -- and a translation unit with no .gcno is silently absent
# from the report rather than showing up at 0%, which is the opposite of what a
# gap report is for. Instrumenting the app target too costs build time and
# nothing else; test/RunCoverage.cmake decides what actually gets reported.
option(RPI_IMAGER_COVERAGE "Build with gcov instrumentation and add a `coverage` target" OFF)

if(RPI_IMAGER_COVERAGE)
    if(MSVC)
        message(FATAL_ERROR "RPI_IMAGER_COVERAGE needs a GCC/Clang-style driver")
    endif()
    if(NOT BUILD_TESTING)
        message(WARNING
            "RPI_IMAGER_COVERAGE is set but BUILD_TESTING is off, so there is no suite "
            "to run and no `coverage` target will be created. Configure with "
            "-DBUILD_TESTING=ON.")
    endif()
    # LTO rewrites the call graph that coverage counts are attributed to, and
    # any optimisation folds away the very branches the report exists to
    # distinguish. Both have to go, whatever the build type asked for.
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION FALSE)

    # Which instrumentation depends on the compiler, and it is not a detail.
    #
    # --coverage under clang produces gcov data that counts an edge for every
    # call that could throw. GCC's gcov marks those "(throw)" and gcovr drops
    # them with --exclude-throw-branches; clang's emits no marker, so the flag
    # is a silent no-op and they all land in the denominator. The same tree
    # read 69.5% of 20,016 branches under GCC and 40.6% of 32,009 under clang
    # -- close to the same branches actually taken, measured against half as
    # many again. downloadthread.cpp alone: 1,958 branches there, 2,784 here,
    # 1,583 of the extra never taken and none of them a decision in the source.
    #
    # Clang's own source-based coverage counts conditions rather than edges,
    # so it does not have the problem to begin with. Use it where it exists.
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_compile_options(-fprofile-instr-generate -fcoverage-mapping -O0 -g)
        add_link_options(-fprofile-instr-generate)
        message(STATUS "Coverage instrumentation enabled "
                       "(clang source-based, forcing -O0, LTO off)")
    else()
        # -fprofile-update=atomic matters here specifically: the write path is
        # threaded, and the default non-atomic counter increments lose updates
        # under concurrency, which shows up as branches wrongly reported as cold.
        add_compile_options(--coverage -O0 -g -fprofile-update=atomic)
        add_link_options(--coverage)
        message(STATUS "Coverage instrumentation enabled (gcov, forcing -O0, LTO off)")
    endif()
endif()

# Leave empty by default so we don't inject the wrong path on other platforms. (changing on every QT version)
# Users/Kits can set Qt6_ROOT or CMAKE_PREFIX_PATH externally.
set(Qt6_ROOT "" CACHE PATH "Path to Qt6 (optional; leave empty if using CMAKE_PREFIX_PATH)")

# If provided, use it to help CMake find Qt
if(Qt6_ROOT)
  list(PREPEND CMAKE_PREFIX_PATH "${Qt6_ROOT}")
endif()

if (WIN32)
  # Only seed the cache if not already provided by the user/kit
  if(NOT DEFINED MINGW64_ROOT OR MINGW64_ROOT STREQUAL "")
    # Try to guess from the C compiler location (…/mingwXXXX_64/bin/gcc.exe)
    get_filename_component(_cc_bin_dir "${CMAKE_C_COMPILER}" DIRECTORY)
    get_filename_component(_guess_root  "${_cc_bin_dir}" DIRECTORY)  # one level up from bin/

    set(_candidate "")
    if(EXISTS "${_guess_root}/bin/g++.exe")
      set(_candidate "${_guess_root}")
    elseif(EXISTS "C:/Qt/Tools/mingw1310_64/bin/g++.exe")
      set(_candidate "C:/Qt/Tools/mingw1310_64")
    endif()

    set(MINGW64_ROOT "${_candidate}" CACHE PATH "Your MinGW64 root path, likely provided by QtCreator")
    unset(_cc_bin_dir)
    unset(_guess_root)
    unset(_candidate)
  endif()

  set(IMAGER_SIGNED_APP OFF CACHE BOOL "Sign Imager and its installer as part of the build. Requires a valid Code Signing certificate.")
endif()

if (APPLE)
    set(IMAGER_SIGNED_APP OFF CACHE BOOL "Perform signing of the Imager .app as part of the build")
    set(IMAGER_SIGNING_IDENTITY "" CACHE STRING "The Developer Identity to use for signing.")
    set(IMAGER_NOTARIZE_APP OFF CACHE BOOL "Perform notarization of the Imager .dmg as part of the build")
    set(IMAGER_NOTARIZE_KEYCHAIN_PROFILE "" CACHE STRING "The name of the Keychain item containing your notarization credentials")

    # Per CMake Bug 21918, if you do not use the following block, CMake will automatically include homebrew libraries.
    # This is undesirable, as on macOS/Apple Silicon, you may find newer versions of Qt will pull in new dependencies
    # - breaking your x86_64 build prematurely. Regardless, this is desirable behaviour to make the build more predictable.
    set(CMAKE_IGNORE_PATH)
    foreach(_prefix /sw /opt/local /usr/local /opt/homebrew)
      list(APPEND CMAKE_IGNORE_PATH ${_prefix}/bin ${_prefix}/include ${_prefix}/lib)
      list(APPEND CMAKE_SYSTEM_IGNORE_PATH ${_prefix}/bin ${_prefix}/include ${_prefix}/lib)
    endforeach()
endif(APPLE)

# Bundled code will occasionally use identical options - eg, BUILD_TESTING.
# Save our BUILD_TESTING value before forcing it OFF for dependencies
if(DEFINED BUILD_TESTING)
    set(_IMAGER_BUILD_TESTING ${BUILD_TESTING})
endif()
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BUILD_STATIC_LIBS ON)
set(BUILD_SHARED_LIBS OFF)

# Linux packaging: ship our zlib and zstd as the tree's libz.so.1 and
# libzstd.so.1, so Qt and libpng use them rather than a second, older set from
# the build root. Off otherwise: an install to /usr would replace the system's.
option(RPI_IMAGER_SHARED_COMPRESSION_LIBS
    "Build bundled zlib and zstd shared and install them with the app (Linux packaging)" OFF)
if(RPI_IMAGER_SHARED_COMPRESSION_LIBS AND (APPLE OR WIN32))
    message(FATAL_ERROR "RPI_IMAGER_SHARED_COMPRESSION_LIBS is for Linux packaging only")
endif()
set(RPI_IMAGER_OWN_SHARED_LIBS_TSV "${CMAKE_BINARY_DIR}/sbom/own-shared-libs.tsv")
file(REMOVE "${RPI_IMAGER_OWN_SHARED_LIBS_TSV}")

# Installs a bundled shared library under its soname and records it, so the
# package SBOM credits our component rather than the build root's namesake.
function(rpi_imager_ship_shared_lib target soname name version supplier purl licence)
    install(FILES "$<TARGET_FILE:${target}>" DESTINATION lib RENAME "${soname}"
            COMPONENT rpi_imager_shared_libs)
    file(APPEND "${RPI_IMAGER_OWN_SHARED_LIBS_TSV}"
         "${soname}\t${name}\t${version}\t${supplier}\t${purl}\t${licence}\n")
endfunction()

include(FetchContent)
# Before any dependency, so each can register itself for the SBOM.
include(cmake/sbom.cmake)
include(dependencies/fetch-vendor.cmake)

# Bundled liblzma
include(dependencies/xz.cmake)

# Bundled zstd
include(dependencies/zstd.cmake)

# Remote nghttp2
include(dependencies/nghttp2.cmake)

# Bundled yescrypt
include(dependencies/yescrypt.cmake)


# Bundled zlib
include(dependencies/zlib.cmake)

# Bundled libarchive
include(dependencies/libarchive.cmake)

# libcurl
if(APPLE)
    # In version 8.15.0, libcurl dropped support for Secure Transport, because it
    # does not implement TLS 1.3. Unfortunately, there was no replacement Network.framework implementation,
    # so on macOS we're forced to use the macOS SDK version of libcurl, including libcurl's own OpenSSL-analogue.
    find_package(CURL REQUIRED)
    # Normalize variable naming used later in include_directories
    set(CURL_INCLUDE_DIR ${CURL_INCLUDE_DIRS})
    # No CPE: the version is the SDK stub's, not the installed macOS's
    # Apple-patched library, so scanners would report CVEs it does not have.
    rpi_imager_sbom_add_component(curl-macos-sdk
        NAME "libcurl (macOS SDK)"
        VERSION "${CURL_VERSION_STRING}"
        SUPPLIER "Apple Inc."
        LICENSE "curl"
        ORIGIN "system library from the macOS SDK"
        DESCRIPTION "Not bundled: /usr/lib/libcurl.4.dylib from the installed macOS, which Apple maintains; the version is the build SDK's")
    
    # Note: No need to find OpenSSL on macOS - we use native Security.framework
    # for RSA operations and CommonCrypto for hashing
else()
    include(dependencies/curl.cmake)
endif()


# Bundled libusb (for rpiboot Compute Module support)
include(dependencies/libusb.cmake)

# Add dependencies
if (APPLE)
    include(mac/Platform.cmake)
elseif (UNIX)
    include(linux/Platform.cmake)
elseif (WIN32)
    include(windows/Platform.cmake)
endif()

include_directories(BEFORE .)

# Native Windows privileged helper (phase 3; design doc §14). Built by default;
# set RPI_IMAGER_DISABLE_WINDOWS_HELPER=ON to omit rpi-imager-writer.exe, the
# WindowsUacBackend, and the WindowsHelperFileOperations adapter. Opt out at
# runtime with RPI_IMAGER_USE_LEGACY_INPROCESS=1 or RPI_IMAGER_USE_WINDOWS_HELPER=0.
option(RPI_IMAGER_DISABLE_WINDOWS_HELPER
    "Omit the native Windows privileged helper (rpi-imager-writer, UAC backend)" OFF)

# Native Linux privileged helper (phase 2; design doc §12). Built by default;
# set RPI_IMAGER_DISABLE_LINUX_HELPER=ON to omit LinuxPolkitBackend and
# rpi-imager-writer. LinuxEmbedded (in-process when already root) is always
# compiled on Linux. Opt out at runtime with RPI_IMAGER_USE_LEGACY_INPROCESS=1
# or RPI_IMAGER_USE_LINUX_HELPER=0.
option(RPI_IMAGER_DISABLE_LINUX_HELPER
    "Omit the native Linux privileged helper (rpi-imager-writer, polkit backend)" OFF)

# Migrate deprecated ENABLE_* cache entries from older configure runs.
if(DEFINED CACHE{RPI_IMAGER_ENABLE_WINDOWS_HELPER})
    if(NOT RPI_IMAGER_ENABLE_WINDOWS_HELPER)
        set(RPI_IMAGER_DISABLE_WINDOWS_HELPER ON CACHE BOOL
            "Omit the native Windows privileged helper (rpi-imager-writer, UAC backend)" FORCE)
        message(STATUS "RPI_IMAGER_ENABLE_WINDOWS_HELPER is deprecated; applied DISABLE_WINDOWS_HELPER=ON")
    else()
        message(STATUS "RPI_IMAGER_ENABLE_WINDOWS_HELPER is deprecated; helpers are on by default — remove it from your cache")
    endif()
    unset(RPI_IMAGER_ENABLE_WINDOWS_HELPER CACHE)
endif()
if(DEFINED CACHE{RPI_IMAGER_ENABLE_LINUX_HELPER})
    if(NOT RPI_IMAGER_ENABLE_LINUX_HELPER)
        set(RPI_IMAGER_DISABLE_LINUX_HELPER ON CACHE BOOL
            "Omit the native Linux privileged helper (rpi-imager-writer, polkit backend)" FORCE)
        message(STATUS "RPI_IMAGER_ENABLE_LINUX_HELPER is deprecated; applied DISABLE_LINUX_HELPER=ON")
    else()
        message(STATUS "RPI_IMAGER_ENABLE_LINUX_HELPER is deprecated; helpers are on by default — remove it from your cache")
    endif()
    unset(RPI_IMAGER_ENABLE_LINUX_HELPER CACHE)
endif()

# Shipping identity (publisher org, Windows client exe name, …). Shared by C++
# (rpi_imager_identity.h), VERSIONINFO, and the Inno Setup template. Included
# after helper/signing options so auto-discovery can read them.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rpi_imager_identity.cmake)
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/rpi_imager_identity.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/rpi_imager_identity.h
    @ONLY)

# Privileged I/O Platform Abstraction Layer (Qt-free; see
# doc/privileged-helper-plan.md). Builds a static `privileged_io` library
# that the main binary links against, and that future helper binaries
# (rpi-imager-writer) will reuse.
add_subdirectory(privileged_io)

# Privileged helper binary. macOS-only at present; the subdirectory's
# CMakeLists no-ops on other platforms. See design doc §8a / §12.
add_subdirectory(writer)

# Test if we need libatomic
include(CheckCXXSourceCompiles)
check_cxx_source_compiles("
    #include <atomic>
    #include <stdint.h>
    int main() {
        std::atomic<int64_t> x;
        x = 1;
        return (int) x;
    }"
    atomicbuiltin)

if (NOT atomicbuiltin)
        find_library(ATOMIC_LIBRARY NAMES atomic libatomic.so.1)
        if (NOT ATOMIC_LIBRARY)
                message( FATAL_ERROR "Missing libatomic while architecture does need it" )
        endif()
endif()

include(TestBigEndian)
test_big_endian(IS_BIG_ENDIAN)
if( IS_BIG_ENDIAN )
    message( FATAL_ERROR "We currently only support 'little endian' CPU architectures" )
endif( IS_BIG_ENDIAN )

# Base sources common to all builds
set(SOURCES_BASE ${PLATFORM_SOURCES} "main.cpp"
    "drivelistitem.cpp" "drivelistmodel.cpp" "drivelistmodelpollthread.cpp" "downloadthread.cpp" "downloadextractthread.cpp"
    "devicewrapper.cpp" "devicewrapperblockcacheentry.cpp" "devicewrapperpartition.cpp" "devicewrapperfatpartition.cpp"
    "driveformatthread.cpp" "localfileextractthread.cpp" "downloadstatstelemetry.cpp" "dependencies/sha256crypt/sha256crypt.c" "cli.cpp"
    "disk_formatter.cpp" "bootimgcreator.cpp" "file_operations.cpp" "cachemanager.cpp" "systemmemorymanager.cpp" "imageadvancedoptions.cpp"
    "customization_generator.cpp" "platformhelper.cpp" "suspend_inhibitor.cpp" "secureboot.cpp" "secureboot_crypto_common.cpp" "asynccachewriter.cpp" "ringbuffer.cpp"
    "performancestats.cpp" "curlnetworkconfig.cpp" "curlfetcher.cpp" "writeprogresswatchdog.cpp"
    "oslistparser.cpp" "imagesizeparser.cpp" "model_row_diff.cpp" "network_poll_action.cpp" "github_keys.cpp" "connect_device_signin.cpp" "dependencies/qrcodegen/qrcodegen.cpp" "eeprom_repo_override.cpp"
    "local_shim_backend.cpp" "privileged_io_glue.cpp" "helper_failure_text.cpp"
    "privileged_helper_diagnostic.cpp"
    "file_operations_benchmark.cpp")

rpi_imager_sbom_add_component(qrcodegen
    NAME "QR Code generator library (C++)"
    SUPPLIER "Project Nayuki"
    VCS_URL "https://github.com/nayuki/QR-Code-generator.git"
    COMMIT "3c6d0b3cefb4"
    LICENSE "MIT"
    PURL "pkg:github/nayuki/QR-Code-generator@3c6d0b3cefb4"
    ORIGIN "source copy in src/dependencies/qrcodegen")
rpi_imager_sbom_add_component(sha256crypt
    NAME "SHA-crypt (SHA-256)"
    SUPPLIER "Person: Ulrich Drepper"
    DOWNLOAD_LOCATION "https://www.akkadia.org/drepper/SHA-crypt.txt"
    LICENSE "LicenseRef-Public-Domain"
    LICENSE_TEXT "Released into the public domain by its author."
    ORIGIN "source copy in src/dependencies/sha256crypt")

# Add GUI-specific sources only for non-CLI builds
if(BUILD_CLI_ONLY)
    # CLI builds need imagewriter but not the GUI components
    set(SOURCES ${SOURCES_BASE} "imagewriter.cpp" "hwlistmodel.cpp" "oslistmodel.cpp")
else()
    set(SOURCES ${SOURCES_BASE} "qml.qrc" "nativefiledialog.cpp" "iconimageprovider.cpp" "iconmultifetcher.cpp")
endif()

if(ENABLE_TEST_HOOKS)
    add_definitions(-DIMAGER_ENABLE_TEST_HOOKS=1)
    message(WARNING
        "ENABLE_TEST_HOOKS is ON: this binary will honour RPI_IMAGER_SCREENSHOT and "
        "write a capture of its window to a caller-chosen path. Do not ship this build.")
endif()

if(BUILD_EMBEDDED)
    add_definitions(-DBUILD_EMBEDDED=1)
    set(SOURCES ${SOURCES} "embedded/device_info.cpp")
else()
    set(SOURCES ${SOURCES} "device_info.cpp")
endif()

# rpiboot and fastboot sources (Compute Module imaging)
set(SOURCES ${SOURCES}
    "rpiboot/libusb_transport.cpp"
    "rpiboot/bootcode_loader.cpp"
    "rpiboot/file_server.cpp"
    "rpiboot/bootfiles.cpp"
    "rpiboot/rpiboot_protocol.cpp"
    "rpiboot/firmware_manager.cpp"
    "rpiboot/rpiboot_scanner.cpp"
    "rpiboot/secure_boot_provisioner.cpp"
    "rpiboot/bootloader_image.cpp"
    "rpibootthread.cpp"
    "fastboot/fastboot_protocol.cpp"
    "fastboot/bmap.cpp"
    "fastboot/sparse_encoder.cpp"
    "fastboot/write_manifest.cpp"
    "fastboot/pieeprom.cpp"
    "fastboot/eeprom_signer.cpp"
    "fastbootflashthread.cpp"
    "connect_device_registrar.cpp"
    "settings_permissions.cpp"
    "settings_secrets.cpp"
)

# Find Qt components - different requirements for CLI-only vs GUI builds
if(BUILD_CLI_ONLY)
    # CLI-only build: need ONLY Core and Network for downloading
    find_package(Qt6 6.9 COMPONENTS Core Network OPTIONAL_COMPONENTS LinguistTools)
else()
    # Regular GUI build: need Core, Quick, Svg, Network, Gui
    # DBus is used on Linux for the suspend inhibitor, portal file dialogs,
    # NetworkManager WiFi credentials and the Pi Connect URI handler. The
    # embedded (linuxfb netboot) target has no session bus and must not pull
    # libdbus/libsystemd, so it is built without DBus; the QT_DBUS_LIB guards in
    # the platform code then compile those paths out (see linux/Platform.cmake).
    if(UNIX AND NOT APPLE AND NOT BUILD_EMBEDDED)
        find_package(Qt6 6.9 COMPONENTS Core Gui Quick Svg Network DBus OPTIONAL_COMPONENTS LinguistTools)
    else()
        find_package(Qt6 6.9 COMPONENTS Core Gui Quick Svg Network OPTIONAL_COMPONENTS LinguistTools)
    endif()
endif()
if (Qt6_FOUND)
    set(QT Qt6)
    if (APPLE)
        set(CMAKE_OSX_DEPLOYMENT_TARGET "14.4" CACHE STRING "" FORCE)
    endif()
else()
    message(FATAL_ERROR "Missing suitable Qt library (must be at least version 6.9)" )
endif()
if(${QT}WinExtras_FOUND)
    set(EXTRALIBS ${EXTRALIBS} ${QT}::WinExtras)
endif()

# Keep in step with the target_link_libraries() calls below.
if(BUILD_CLI_ONLY)
    rpi_imager_sbom_add_qt(Core Network)
elseif(UNIX AND NOT APPLE AND NOT BUILD_EMBEDDED)
    rpi_imager_sbom_add_qt(Core Gui Qml Quick Svg Network DBus)
else()
    rpi_imager_sbom_add_qt(Core Gui Qml Quick Svg Network)
endif()
if(NOT BUILD_CLI_ONLY)
    rpi_imager_sbom_add_component(roboto
        NAME "Roboto"
        SUPPLIER "Google LLC"
        VCS_URL "https://github.com/googlefonts/roboto.git"
        LICENSE "Apache-2.0"
        TYPE data
        ORIGIN "font files in src/fonts, compiled into the Qt resources")
endif()

# Find all translation files automatically
file(GLOB TRANSLATIONS CONFIGURE_DEPENDS "i18n/*.ts")

# Embedded mode does not have support for Korean
if (BUILD_EMBEDDED)
    list(REMOVE_ITEM TRANSLATIONS "${CMAKE_CURRENT_SOURCE_DIR}/i18n/rpi-imager_ko.ts")
    list(REMOVE_ITEM TRANSLATIONS "${CMAKE_CURRENT_SOURCE_DIR}/i18n/rpi-imager_bn.ts")
    list(REMOVE_ITEM TRANSLATIONS "${CMAKE_CURRENT_SOURCE_DIR}/i18n/rpi-imager_ja.ts")
    list(REMOVE_ITEM TRANSLATIONS "${CMAKE_CURRENT_SOURCE_DIR}/i18n/rpi-imager_zh.ts")
    list(REMOVE_ITEM TRANSLATIONS "${CMAKE_CURRENT_SOURCE_DIR}/i18n/rpi-imager_zh-TW.ts")
endif()
qt_add_translation(QM_FILES ${TRANSLATIONS})

# Auto Generate translations.qrc
set(QRC_FILE_ENTRIES "")
foreach(qm_file IN LISTS QM_FILES)
    get_filename_component(qm_basename "${qm_file}" NAME)
    list(APPEND QRC_FILE_ENTRIES "        <file>${qm_basename}</file>")
endforeach()
string(JOIN "\n" QM_FILES_FOR_QRC ${QRC_FILE_ENTRIES})

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/i18n/translations.qrc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/translations.qrc"
    @ONLY
)

set(SOURCES ${SOURCES} "${CMAKE_CURRENT_BINARY_DIR}/translations.qrc" ${QM_FILES})

# Generate timezone list from IANA data
# To disable automatic timezone generation, set -DGENERATE_TIMEZONES_FROM_IANA=OFF
# To update timezone data version, change TZDATA_VERSION below
option(GENERATE_TIMEZONES_FROM_IANA "Generate timezone list from latest IANA data" ON)

if(GENERATE_TIMEZONES_FROM_IANA)
    set(TZDATA_VERSION "2025c") # Update this to get newer timezone data
    set(TZDATA_URL "https://data.iana.org/time-zones/releases/tzdata${TZDATA_VERSION}.tar.gz")

    # The generator script handles fallback internally - it downloads from API
    # and falls back to the source file if the download fails (offline builds)
    add_generated_resource_with_fallback(GENERATED_TZ_QRC GENERATE_TIMEZONES_TGT timezones
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateTimezones.cmake
        timezones_generated.txt timezones.txt
        ${CMAKE_CURRENT_SOURCE_DIR}/timezones.txt
        EXTRA_CMAKE_ARGS 
            -DTZDATA_URL=${TZDATA_URL}
            -DTZDATA_DIR=${CMAKE_CURRENT_BINARY_DIR}/tzdata
    )
    list(APPEND SOURCES "${GENERATED_TZ_QRC}")
    rpi_imager_sbom_add_component(tzdata
        NAME "tzdata"
        VERSION "${TZDATA_VERSION}"
        SUPPLIER "IANA"
        DOWNLOAD_LOCATION "${TZDATA_URL}"
        LICENSE "LicenseRef-Public-Domain"
        LICENSE_TEXT "Released into the public domain by its author."
        TYPE data
        DESCRIPTION "Time zone names, or the source-tree list when the download fails")
endif()

option(GENERATE_COUNTRIES_FROM_REGDB "Generate countries list from latest wireless-regdb" ON)

if(GENERATE_COUNTRIES_FROM_REGDB)
    set(REGDB_URL "https://git.kernel.org/pub/scm/linux/kernel/git/wens/wireless-regdb.git/plain/db.txt")

    # The generator script handles fallback internally - it downloads from API
    # and falls back to the source file if the download fails (offline builds)
    add_generated_resource_with_fallback(GENERATED_COUNTRIES_QRC GENERATE_COUNTRIES_TGT countries
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateRegdbCountries.cmake
        countries_generated.txt countries.txt
        ${CMAKE_CURRENT_SOURCE_DIR}/countries.txt
        EXTRA_CMAKE_ARGS -DREGDB_URL=${REGDB_URL}
    )
    list(APPEND SOURCES "${GENERATED_COUNTRIES_QRC}")
    rpi_imager_sbom_add_component(wireless-regdb
        NAME "wireless-regdb"
        SUPPLIER "wireless-regdb maintainers"
        DOWNLOAD_LOCATION "${REGDB_URL}"
        VCS_URL "https://git.kernel.org/pub/scm/linux/kernel/git/wens/wireless-regdb.git"
        LICENSE "ISC"
        TYPE data
        DESCRIPTION "Country list from db.txt at build time, or the source-tree list when the download fails")
endif()

# Create the application target before tools reference it
if (WIN32)
    # Adding WIN32 prevents a console window being opened on Windows
    add_executable(${PROJECT_NAME} WIN32 ${SOURCES} ${DEPENDENCIES})

    # Inject the callback port macro for Windows builds
    target_compile_definitions(${PROJECT_NAME}
            PRIVATE RPI_IMAGER_CALLBACK_PORT=${IMAGER_CALLBACK_PORT})

    # Ensure the relay builds with the app
    add_dependencies(${PROJECT_NAME} rpi-imager-callback-relay)
else()
    add_executable(${PROJECT_NAME} ${SOURCES} ${DEPENDENCIES})
    rpi_imager_hide_static_symbols(${PROJECT_NAME})
endif()

# Ensure version header is generated before compiling
add_dependencies(${PROJECT_NAME} generate_version)

# Set output name based on build type
if(BUILD_CLI_ONLY)
    set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME "rpi-imager-cli")
endif()

# Create an rpi-imager_lupdate target
qt_add_lupdate(TS_FILES ${TRANSLATIONS} SOURCE_TARGETS ${PROJECT_NAME} OPTIONS -no-obsolete -locations none)

set_property(TARGET ${PROJECT_NAME} PROPERTY AUTOMOC ON)
set_property(TARGET ${PROJECT_NAME} PROPERTY AUTORCC ON)
set_property(TARGET ${PROJECT_NAME} PROPERTY AUTOUIC ON)

# Add timezone generation dependency if enabled
if(GENERATE_TIMEZONES_FROM_IANA AND DEFINED GENERATE_TIMEZONES_TGT)
    add_dependencies(${PROJECT_NAME} ${GENERATE_TIMEZONES_TGT})
    # Make sure autogen (rcc) also waits on timezone generation
    set_property(TARGET ${PROJECT_NAME} APPEND PROPERTY AUTOGEN_TARGET_DEPENDS ${GENERATE_TIMEZONES_TGT})
endif()

# Ensure countries list is generated before building resources
if(GENERATE_COUNTRIES_FROM_REGDB AND DEFINED GENERATE_COUNTRIES_TGT)
    add_dependencies(${PROJECT_NAME} ${GENERATE_COUNTRIES_TGT})
    # Make sure autogen (rcc) also waits on countries generation
    set_property(TARGET ${PROJECT_NAME} APPEND PROPERTY AUTOGEN_TARGET_DEPENDS ${GENERATE_COUNTRIES_TGT})
endif()

# Note: Icon Composer compilation for macOS dark mode icons is handled in
# mac/PlatformPackaging.cmake as a POST_BUILD step after macdeployqt runs

if(ENABLE_TELEMETRY)
    add_definitions(-DTELEMETRY_ENABLED_DEFAULT=true)
else()
    add_definitions(-DTELEMETRY_ENABLED_DEFAULT=false)
endif()

if(ENABLE_CHECK_VERSION)
    add_definitions(-DCHECK_VERSION_DEFAULT=true)
else()
    add_definitions(-DCHECK_VERSION_DEFAULT=false)
endif()

if(BUILD_CLI_ONLY)
    add_definitions(-DCLI_ONLY_BUILD)
endif()

# Qt policies only needed for GUI builds
if(NOT BUILD_CLI_ONLY)
    qt_policy(SET QTP0001 NEW)

    if (QT_KNOWN_POLICY_QTP0004)
        qt_policy(SET QTP0004 NEW)
    endif()

    set(QT_QML_GENERATE_QMLLS_INI ON)

    set(IMAGER_QML_FILES
        main.qml
        CommonStrings.qml
        ConfirmationPolicy.qml
        Style.qml
        wizard/dialogs/ConfirmUnfilterDialog.qml
        wizard/dialogs/ConfirmSystemDriveDialog.qml
        wizard/dialogs/KeychainPermissionDialog.qml
        wizard/dialogs/PrivilegedHelperDialog.qml
        wizard/dialogs/FullDiskAccessDialog.qml
        wizard/dialogs/UpdateAvailableDialog.qml
        wizard/dialogs/PasswordlessSudoWarningDialog.qml
        wizard/dialogs/RepositoryDialog.qml
        wizard/dialogs/AppOptionsDialog.qml
        wizard/dialogs/DebugOptionsDialog.qml
        wizard/dialogs/ConfirmOtpProgramDialog.qml
        wizard/LanguageSelectionStep.qml
        qmlcomponents/BaseDialog.qml
        qmlcomponents/ImButton.qml
        qmlcomponents/ImButtonRed.qml
        qmlcomponents/ImCheckBox.qml
        qmlcomponents/ImComboBox.qml
        qmlcomponents/FocusableText.qml
        qmlcomponents/FocusableHeading.qml
        qmlcomponents/ImFileDialog.qml
        qmlcomponents/ImSaveFileDialog.qml
        qmlcomponents/ImRadioButton.qml
        qmlcomponents/ImOptionPill.qml
        qmlcomponents/ImOptionButton.qml
        qmlcomponents/ImTextField.qml
        qmlcomponents/ImPasswordField.qml
        qmlcomponents/ImToggleTab.qml
        qmlcomponents/MarqueeText.qml
        qmlcomponents/SelectionListView.qml
        qmlcomponents/OSSelectionListView.qml
        wizard/WizardStepBase.qml
        wizard/WizardContainer.qml
        wizard/DeviceSelectionStep.qml
        wizard/OSSelectionStep.qml
        wizard/EulaAcceptanceStep.qml
        wizard/StorageSelectionStep.qml
        wizard/HostnameCustomizationStep.qml
        wizard/IfAndFeaturesCustomizationStep.qml
        wizard/LocaleCustomizationStep.qml
        wizard/UserCustomizationStep.qml
        wizard/WifiCustomizationStep.qml
        wizard/RemoteAccessStep.qml
        wizard/SecureBootCustomizationStep.qml
        wizard/PiConnectCustomizationStep.qml
        wizard/WritingStep.qml
        wizard/DoneStep.qml
        wizard/components/WizardSectionContainer.qml
        wizard/components/WizardFormLabel.qml
        wizard/components/WizardFormGrid.qml
        wizard/components/WizardDescriptionText.qml
        wizard/components/SshKeyManager.qml
        wizard/components/QrCode.qml
    )

    set_source_files_properties(Style.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
    set_source_files_properties(CommonStrings.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
    set_source_files_properties(ConfirmationPolicy.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)

    # C++ types exposed to QML
    set(IMAGER_QML_CPP_TYPES
        imagewriter.cpp
        hwlistmodel.cpp
        oslistmodel.cpp
        urlfmt.cpp
        clipboardhelper.cpp
        platformhelper.cpp
    )
endif()

# Only create QML module for GUI builds
if(NOT BUILD_CLI_ONLY)
    # CACHEGEN is left enabled (the default): qmlcachegen compiles our QML to
    # bytecode at build time and embeds it in the binary, so the engine skips
    # the per-launch lex/parse/compile step. This uses the FOSS qmlcachegen
    # (the C++-emitting qmlsc is not required and is not shipped with the
    # open-source Qt we build against).
    qt_add_qml_module(${PROJECT_NAME}
        URI RpiImager
        VERSION 1.0
        QML_FILES ${IMAGER_QML_FILES}
        SOURCES ${IMAGER_QML_CPP_TYPES}
        OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/RpiImager
        DEPENDENCIES QtQuick
        NO_PLUGIN
    )
endif()

# Defined before packaging so the platform hooks can depend on it.
rpi_imager_sbom_add_target(${PROJECT_NAME})

# Because dependencies are typically not available by default on Windows, build bundled code
if (WIN32)
    include(windows/PlatformPackaging.cmake)
elseif(APPLE)
    include(mac/PlatformPackaging.cmake)
else()
    include(linux/PlatformPackaging.cmake)
endif()

add_dependencies(${PROJECT_NAME} yescrypt usb-1.0-static)
if(TARGET zlibstatic)
    add_dependencies(${PROJECT_NAME} zlibstatic)
endif()
include_directories(${CURL_INCLUDE_DIR} ${LibArchive_INCLUDE_DIR} ${LIBLZMA_INCLUDE_DIRS} ${LIBDRM_INCLUDE_DIRS} ${ZLIB_INCLUDE_DIRS} ${ZSTD_INCLUDE_DIR} ${YESCRYPT_INCLUDE_DIR} ${LIBUSB_INCLUDE_DIR})

# Link different Qt components based on build type
# rpiboot link libraries (libusb)
set(RPIBOOT_LIBS ${LIBUSB_LIBRARIES})

if(BUILD_CLI_ONLY)
    # CLI-only build: link Core, Network and essential libraries
    target_link_libraries(${PROJECT_NAME} PRIVATE ${QT}::Core ${QT}::Network ${CURL_LIBRARIES} ${LibArchive_LIBRARIES} ${ZSTD_LIBRARIES} ${LIBLZMA_LIBRARIES} ${ZLIB_LIBRARIES} ${YESCRYPT_LIBRARIES} ${LIBDRM_LIBRARIES} ${ATOMIC_LIBRARY} ${RPIBOOT_LIBS} ${EXTRALIBS})
else()
    # Regular GUI build: link all GUI components
    # DBus on Linux for suspend inhibitor, portal file dialogs and URI handler;
    # excluded for embedded (no session bus on the netboot image).
    if(UNIX AND NOT APPLE AND NOT BUILD_EMBEDDED)
        target_link_libraries(${PROJECT_NAME} PRIVATE ${QT}::Core ${QT}::Gui ${QT}::Quick ${QT}::Svg ${QT}::Network ${QT}::DBus ${CURL_LIBRARIES} ${LibArchive_LIBRARIES} ${ZSTD_LIBRARIES} ${LIBLZMA_LIBRARIES} ${ZLIB_LIBRARIES} ${YESCRYPT_LIBRARIES} ${LIBDRM_LIBRARIES} ${ATOMIC_LIBRARY} ${RPIBOOT_LIBS} ${EXTRALIBS})
    else()
        target_link_libraries(${PROJECT_NAME} PRIVATE ${QT}::Core ${QT}::Gui ${QT}::Quick ${QT}::Svg ${QT}::Network ${CURL_LIBRARIES} ${LibArchive_LIBRARIES} ${ZSTD_LIBRARIES} ${LIBLZMA_LIBRARIES} ${ZLIB_LIBRARIES} ${YESCRYPT_LIBRARIES} ${LIBDRM_LIBRARIES} ${ATOMIC_LIBRARY} ${RPIBOOT_LIBS} ${EXTRALIBS})
    endif()
endif()

# Privileged I/O PAL — the same library is linked into every variant.
target_link_libraries(${PROJECT_NAME} PRIVATE privileged_io)

# When the experimental Windows helper is enabled, the client (this target)
# compiles the WindowsHelperFileOperations adapter and selects it from
# file_operations_windows.cpp's factory under this define. It is scoped to the
# client target so the helper binary never inherits it (§14.6).
if(WIN32 AND NOT RPI_IMAGER_DISABLE_WINDOWS_HELPER)
    target_compile_definitions(${PROJECT_NAME} PRIVATE RPI_IMAGER_ENABLE_WINDOWS_HELPER)
endif()

if(UNIX AND NOT APPLE AND NOT RPI_IMAGER_DISABLE_LINUX_HELPER)
    target_compile_definitions(${PROJECT_NAME} PRIVATE RPI_IMAGER_ENABLE_LINUX_HELPER)
    if(TARGET rpi_imager_writer_linux)
        target_link_libraries(${PROJECT_NAME} PRIVATE rpi_imager_writer_linux)
    endif()
endif()

# Bundle the privileged helper into RpiImager.app on macOS. The
# rpi-imager-writer target is added in src/writer/CMakeLists.txt; we
# wire the post-build copy here, after the main rpi-imager target
# exists, because POST_BUILD on rpi-imager-writer doesn't fire when
# the helper itself is up-to-date.
if(APPLE AND TARGET rpi-imager-writer)
    add_dependencies(${PROJECT_NAME} rpi-imager-writer)

    # Bundle copy. Earlier shape attached this as a POST_BUILD of
    # ${PROJECT_NAME}, which left a stale helper in the bundle whenever
    # only writer sources changed (the main app didn't re-link, so its
    # POST_BUILD didn't fire). Use OUTPUT-driven custom commands instead
    # so ninja tracks the bundled paths as real files with the helper
    # binary + plist as their inputs: refresh whenever EITHER input is
    # newer than the bundled copy.
    add_custom_command(
        OUTPUT "${RPI_IMAGER_WRITER_BUNDLED_HELPER_PATH}"
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "${CMAKE_BINARY_DIR}/rpi-imager.app/Contents/MacOS"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:rpi-imager-writer>"
            "${RPI_IMAGER_WRITER_BUNDLED_HELPER_PATH}"
        DEPENDS rpi-imager-writer
        COMMENT "Bundling rpi-imager-writer into RpiImager.app"
        VERBATIM
    )
    add_custom_command(
        OUTPUT "${RPI_IMAGER_WRITER_BUNDLED_PLIST_PATH}"
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "${CMAKE_BINARY_DIR}/rpi-imager.app/Contents/Library/LaunchDaemons"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${RPI_IMAGER_WRITER_SMAPP_PLIST_GENERATED}"
            "${RPI_IMAGER_WRITER_BUNDLED_PLIST_PATH}"
        DEPENDS "${RPI_IMAGER_WRITER_SMAPP_PLIST_GENERATED}"
        COMMENT "Bundling SMAppService plist into RpiImager.app"
        VERBATIM
    )
    add_custom_target(rpi_imager_bundle_helper ALL
        DEPENDS
            "${RPI_IMAGER_WRITER_BUNDLED_HELPER_PATH}"
            "${RPI_IMAGER_WRITER_BUNDLED_PLIST_PATH}"
    )
    add_dependencies(${PROJECT_NAME} rpi_imager_bundle_helper)
endif()

# Testing
# Restore our testing option after dependencies are configured
if(DEFINED _IMAGER_BUILD_TESTING)
    set(BUILD_TESTING ${_IMAGER_BUILD_TESTING} CACHE BOOL "Build the testing tree" FORCE)
else()
    option(BUILD_TESTING "Build the testing tree" OFF)
endif()

if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(test)
endif()

# libFuzzer harnesses for the parsers that read input nobody vetted. Kept out
# of BUILD_TESTING on purpose: they need Qt6::Core and the parser sources, not
# Catch2 and the whole test tree, and asking for one should not build the
# other. The option itself is declared above, where LTO is decided.
if(RPI_IMAGER_FUZZERS)
    add_subdirectory(test/fuzz)
endif()
