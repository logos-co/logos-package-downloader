cmake_minimum_required(VERSION 3.14)
project(PackageDownloaderLib LANGUAGES CXX)

include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Find nlohmann_json
find_package(nlohmann_json QUIET)
if(NOT nlohmann_json_FOUND)
    include(FetchContent)
    FetchContent_Declare(json
        URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    )
    FetchContent_MakeAvailable(json)
endif()

# Find libcurl
find_package(CURL REQUIRED)

# std::thread: repository metadata and index fetches run one thread per
# repository.
find_package(Threads REQUIRED)

# Find lgx library (logos-package). Used post-download to verify a
# fetched .lgx against the catalog entry — see verifyDownloadAgainstIndex
# in package_downloader_lib.cpp.
if(NOT DEFINED LGX_ROOT)
    message(FATAL_ERROR "LGX_ROOT must be set to the logos-package library path")
endif()
message(STATUS "Using lgx library at: ${LGX_ROOT}")
find_library(LGX_LIB lgx PATHS ${LGX_ROOT}/lib NO_DEFAULT_PATH REQUIRED)
message(STATUS "Found lgx library: ${LGX_LIB}")

# Root certificates compiled in (PEM; nix/default.nix passes nixpkgs' cacert).
# Windows trusts them on top of its own store, which a fresh install fills
# only on demand -- see applyCaBundle and logos-package-downloader#61.
set(LGPD_CA_BUNDLE "" CACHE FILEPATH "PEM root certificates to compile in")
if(WIN32 AND NOT LGPD_CA_BUNDLE)
    message(FATAL_ERROR "Windows builds need -DLGPD_CA_BUNDLE=<PEM root bundle>: "
        "without it HTTPS fails on a fresh Windows install")
endif()
set(LGPD_CA_BUNDLE_BYTES "")
if(LGPD_CA_BUNDLE)
    file(READ "${LGPD_CA_BUNDLE}" _lgpd_pem HEX)
    if(_lgpd_pem STREQUAL "")
        message(FATAL_ERROR "LGPD_CA_BUNDLE is empty: ${LGPD_CA_BUNDLE}")
    endif()
    string(REGEX REPLACE "(..)" "0x\\1," LGPD_CA_BUNDLE_BYTES "${_lgpd_pem}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${LGPD_CA_BUNDLE}")
endif()
configure_file(src/bundled_roots.cpp.in
    "${CMAKE_CURRENT_BINARY_DIR}/bundled_roots.cpp" @ONLY)

# Library sources
set(LIB_SOURCES
    src/package_downloader_lib.cpp
    src/package_downloader_lib.h
    src/trust_anchors.h
    "${CMAKE_CURRENT_BINARY_DIR}/bundled_roots.cpp"
    src/progress_throttle.cpp
    src/progress_throttle.h
    src/lgpd.cpp
    src/lgpd.h
)

# Create the shared library
add_library(package_downloader_lib SHARED ${LIB_SOURCES})

# The C API in src/lgpd.h is explicitly __declspec(dllexport)-ed, and GNU ld
# disables PE auto-export for the ENTIRE image as soon as any symbol is
# explicitly exported. The C++ classes the CLI links against carry no
# annotation, so they silently vanished from the export table and lgpm/lgpd
# failed to link with 42 undefined references to perfectly ordinary methods.
# Ask CMake to generate a .def covering everything else as well.
if(WIN32)
    # Ask ld directly rather than via WINDOWS_EXPORT_ALL_SYMBOLS. That property
    # generates a .def file, and under this cross toolchain CMake never emits
    # one -- no .def appears in the build and no objdump runs -- so it silently
    # exports nothing. (Supplying CMAKE_OBJDUMP, the usual cause, made no
    # difference; verified.) --export-all-symbols is ld's own switch and needs
    # none of that machinery.
    target_link_options(package_downloader_lib PRIVATE -Wl,--export-all-symbols)
endif()


# Export macro for shared library
target_compile_definitions(package_downloader_lib PRIVATE LGPD_BUILD_SHARED=1)

set_target_properties(package_downloader_lib PROPERTIES
    OUTPUT_NAME "package_downloader_lib"
)

# Include directories
target_include_directories(package_downloader_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_include_directories(package_downloader_lib PRIVATE
    ${LGX_ROOT}/include
)

# Link dependencies
target_link_libraries(package_downloader_lib PRIVATE
    nlohmann_json::nlohmann_json
    CURL::libcurl
    Threads::Threads
    ${LGX_LIB}
)

# RPATH settings
set_target_properties(package_downloader_lib PROPERTIES
    BUILD_WITH_INSTALL_RPATH TRUE
    SKIP_BUILD_RPATH FALSE
)

if(APPLE)
    set_target_properties(package_downloader_lib PROPERTIES
        INSTALL_RPATH "@loader_path;${LGX_ROOT}/lib"
        INSTALL_NAME_DIR "@rpath"
        BUILD_WITH_INSTALL_NAME_DIR TRUE
    )
    add_custom_command(TARGET package_downloader_lib POST_BUILD
        COMMAND install_name_tool -id "@rpath/libpackage_downloader_lib.dylib" $<TARGET_FILE:package_downloader_lib>
        # Rewrite the absolute nix-store lgx path to @rpath so the
        # liblgx.dylib bundled next to us (see nix/lib.nix) resolves.
        COMMAND install_name_tool -change "${LGX_LIB}" "@rpath/liblgx.dylib" $<TARGET_FILE:package_downloader_lib>
        COMMENT "Updating library paths for macOS"
    )
else()
    set_target_properties(package_downloader_lib PROPERTIES
        INSTALL_RPATH "$ORIGIN:${LGX_ROOT}/lib"
        INSTALL_RPATH_USE_LINK_PATH FALSE
    )
endif()

# Set output directories
set_target_properties(package_downloader_lib PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
)

# CLI executable
add_subdirectory(cmd)

# Testing (optional)
option(LGPD_BUILD_TESTS "Build tests" OFF)
if(LGPD_BUILD_TESTS)
    find_package(GTest QUIET)
    if(NOT GTest_FOUND)
        include(FetchContent)
        FetchContent_Declare(
            googletest
            GIT_REPOSITORY https://github.com/google/googletest.git
            GIT_TAG v1.14.0
        )
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googletest)
    endif()

    enable_testing()
    include(GoogleTest)
    add_subdirectory(tests)
endif()

# Install rules
install(TARGETS package_downloader_lib
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)

install(FILES src/package_downloader_lib.h src/lgpd.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
