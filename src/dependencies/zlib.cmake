# Bundled zlib

set(ZLIB_VERSION "1.4")
set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
if(RPI_IMAGER_SHARED_COMPRESSION_LIBS)
    set(ZLIB_BUILD_SHARED ON CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_STATIC OFF CACHE BOOL "" FORCE)
else()
    set(ZLIB_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_STATIC ON CACHE BOOL "" FORCE)
endif()
# The option zlib 1.3.2 actually reads is ZLIB_BUILD_TESTING; ZLIB_BUILD_TESTS
# and ZLIB_BUILD_EXAMPLES above are names from an older zlib and set nothing.
# Left in place for the vendored-tree fallback, which may be an older version.
set(ZLIB_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(ZLIB_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
rpi_imager_fetch_git_or_vendor(zlib
    VENDOR_DIR zlib
    VENDOR_MARKER CMakeLists.txt
    GIT_REPOSITORY https://github.com/madler/zlib.git
    GIT_TAG v${ZLIB_VERSION}
)
FetchContent_GetProperties(zlib)
if(NOT zlib_POPULATED)
    FetchContent_Populate(zlib)
    add_subdirectory(${zlib_SOURCE_DIR} ${zlib_BINARY_DIR} EXCLUDE_FROM_ALL)
endif()
rpi_imager_sbom_add_component(zlib
    VERSION "${ZLIB_VERSION}"
    SUPPLIER "zlib project"
    VCS_URL "https://github.com/madler/zlib.git"
    GIT_TAG "v${ZLIB_VERSION}"
    SOURCE_DIR "${zlib_SOURCE_DIR}"
    LICENSE "Zlib"
    PURL "pkg:github/madler/zlib@v${ZLIB_VERSION}"
    CPE "cpe:2.3:a:zlib:zlib:${ZLIB_VERSION}:*:*:*:*:*:*:*"
    USED_BY rpi-imager libarchive curl)
unset(ZLIB_BUILD_EXAMPLES)
unset(ZLIB_BUILD_SHARED)
unset(ZLIB_BUILD_STATIC)
unset(ZLIB_BUILD_TESTS)
unset(SKIP_INSTALL_ALL)

if(RPI_IMAGER_SHARED_COMPRESSION_LIBS)
    # zlib's own CMake defines ZLIB::ZLIB as an alias of the shared target.
    set(ZLIB_USE_STATIC_LIBS OFF CACHE BOOL "" FORCE)
    set(ZLIB_ROOT ${zlib_SOURCE_DIR} CACHE PATH "" FORCE)
    set(ZLIB_LIBRARY ${zlib_BINARY_DIR}/libz.so CACHE FILEPATH "" FORCE)
    set(ZLIB_LIBRARIES zlib CACHE STRING "" FORCE)
    set(ZLIB_INCLUDE_DIR ${zlib_SOURCE_DIR} CACHE PATH "" FORCE)
    set(ZLIB_INCLUDE_DIRS ${zlib_SOURCE_DIR} CACHE PATH "" FORCE)
    set(ZLIB_FOUND TRUE CACHE BOOL "" FORCE)
    rpi_imager_ship_shared_lib(zlib libz.so.1 zlib "${ZLIB_VERSION}" "zlib project"
        "pkg:github/madler/zlib@v${ZLIB_VERSION}" Zlib)
    return()
endif()

# Set zlib variables that libarchive's CMake will use
set(ZLIB_USE_STATIC_LIBS ON CACHE BOOL "" FORCE) # Prefer static
set(ZLIB_ROOT ${zlib_SOURCE_DIR} CACHE PATH "" FORCE)
# Mingw vs others library naming
if (WIN32 AND CMAKE_COMPILER_IS_GNUCXX)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
        set(ZLIB_LIBRARY ${zlib_BINARY_DIR}/libzsd.a CACHE FILEPATH "" FORCE)
        set(ZLIB_LIBRARIES ${zlib_BINARY_DIR}/libzsd.a CACHE STRING "" FORCE)
    else()
        set(ZLIB_LIBRARY ${zlib_BINARY_DIR}/libzs.a CACHE FILEPATH "" FORCE)
        set(ZLIB_LIBRARIES ${zlib_BINARY_DIR}/libzs.a CACHE STRING "" FORCE)
    endif()
else()
    set(ZLIB_LIBRARY ${zlib_BINARY_DIR}/libz.a CACHE FILEPATH "" FORCE)
    set(ZLIB_LIBRARIES ${zlib_BINARY_DIR}/libz.a CACHE STRING "" FORCE)
endif()

set(ZLIB_INCLUDE_DIR ${zlib_SOURCE_DIR} CACHE PATH "" FORCE)
set(ZLIB_INCLUDE_DIRS ${zlib_SOURCE_DIR} CACHE PATH "" FORCE)
set(ZLIB_FOUND TRUE CACHE BOOL "" FORCE)
add_library(ZLIB::ZLIB STATIC IMPORTED)
if (WIN32 AND CMAKE_COMPILER_IS_GNUCXX)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
        set(ZLIB_LIBRARY ${zlib_BINARY_DIR}/libzsd.a CACHE FILEPATH "" FORCE)
        set(ZLIB_LIBRARIES ${zlib_BINARY_DIR}/libzsd.a CACHE STRING "" FORCE)
    else()
        set(ZLIB_LIBRARY ${zlib_BINARY_DIR}/libzs.a CACHE FILEPATH "" FORCE)
        set(ZLIB_LIBRARIES ${zlib_BINARY_DIR}/libzs.a CACHE STRING "" FORCE)
    endif()
    set_target_properties(ZLIB::ZLIB PROPERTIES
        IMPORTED_LOCATION "${ZLIB_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${zlib_SOURCE_DIR};${zlib_BINARY_DIR}"
    )
    add_dependencies(ZLIB::ZLIB zlibstatic)
else()
    set_target_properties(ZLIB::ZLIB PROPERTIES
        IMPORTED_LOCATION "${zlib_BINARY_DIR}/libz.a"
        INTERFACE_INCLUDE_DIRECTORIES "${zlib_SOURCE_DIR};${zlib_BINARY_DIR}"
    )
    add_dependencies(ZLIB::ZLIB zlibstatic)
endif()

