cmake_minimum_required(VERSION 3.24)
project(archive_cpp LANGUAGES C CXX)

include(FetchContent)
# SOURCE_SUBDIR none: only download them here. add_subdirectory below can take plain variables, so a parent
# project keeps its own BUILD_SHARED_LIBS and BUILD_TESTING, and leaves out their install rules.
FetchContent_Declare(libarchive
    GIT_REPOSITORY https://github.com/libarchive/libarchive.git
    GIT_TAG        v3.8.12 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none
)
# What libarchive needs for zip, gzip and 7z (zlib), xz and 7z (liblzma). The same versions as in zlib-cpp and liblzma-cpp.
FetchContent_Declare(zlib
    GIT_REPOSITORY https://github.com/madler/zlib.git
    GIT_TAG        v1.4
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
# Never v5.6.0 or v5.6.1: those releases carry a backdoor (CVE-2024-3094).
FetchContent_Declare(xz
    GIT_REPOSITORY https://github.com/tukaani-project/xz.git
    GIT_TAG        v5.8.5
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)

# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
# SOURCE_SUBDIR points nowhere on purpose: we only need their headers, not their CMake projects.
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(libarchive zlib xz tl_expected span_lite)

# A function: its variables end with it, so none of them reaches the parent project or the code below.
function(add_c_libraries)
    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_TESTING OFF)

    set(ZLIB_BUILD_SHARED OFF)
    set(ZLIB_BUILD_TESTING OFF)
    set(ZLIB_INSTALL OFF)
    add_subdirectory(${zlib_SOURCE_DIR} ${zlib_BINARY_DIR} EXCLUDE_FROM_ALL)

    # Only liblzma: no tools, translations or docs. No threads: libarchive uses them only when asked to.
    set(XZ_THREADS no)
    set(XZ_SANDBOX no) # only for the xz tools, and it refuses to configure with -fsanitize
    set(XZ_NLS OFF)
    set(XZ_DOC OFF)
    foreach(tool IN ITEMS XZ XZDEC LZMADEC LZMAINFO SCRIPTS)
        set(XZ_TOOL_${tool} OFF)
    endforeach()
    add_subdirectory(${xz_SOURCE_DIR} ${xz_BINARY_DIR} EXCLUDE_FROM_ALL)

    # Everything optional off, so nothing of the system gets in; then the two libraries from above.
    foreach(option IN ITEMS MBEDTLS NETTLE OPENSSL MD LIBB2 LZ4 LZO ZSTD BZip2 LIBXML2 BSDXML EXPAT WIN32_XMLLITE
            PCREPOSIX PCRE2POSIX LIBGCC CNG TAR CPIO CAT UNZIP XATTR ACL ICONV TEST INSTALL WERROR)
        set(ENABLE_${option} OFF)
    endforeach()
    set(POSIX_REGEX_LIB NONE) # only for the tools
    set(CMAKE_POLICY_DEFAULT_CMP0126 NEW) # its set(... CACHE) keeps the plain variable above
    # libarchive looks for them with find_package. The answers are given here: as library names the targets, which are
    # not built yet, so the modules cannot test them.
    set(ZLIB_INCLUDE_DIR ${zlib_SOURCE_DIR})
    set(ZLIB_LIBRARY zlibstatic)
    set(LIBLZMA_INCLUDE_DIR ${xz_SOURCE_DIR}/src/liblzma/api)
    set(LIBLZMA_LIBRARY liblzma)
    set(LIBLZMA_HAS_AUTO_DECODER 1)
    set(LIBLZMA_HAS_EASY_ENCODER 1)
    set(LIBLZMA_HAS_LZMA_PRESET 1)
    # libarchive puts CMAKE_BUILD_TYPE=Release in the cache when it is empty: that would change the whole project.
    set(build_type "${CMAKE_BUILD_TYPE}")
    add_subdirectory(${libarchive_SOURCE_DIR} ${libarchive_BINARY_DIR} EXCLUDE_FROM_ALL)
    if(NOT build_type)
        unset(CMAKE_BUILD_TYPE CACHE)
    endif()
endfunction()
add_c_libraries()
# libarchive publishes its source folder as it is, which an installed package must not carry.
set_target_properties(archive_static PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES $<BUILD_INTERFACE:${libarchive_SOURCE_DIR}/libarchive>)

include(GNUInstallDirs)
add_library(archive_cpp INTERFACE)
add_library(archive_cpp::archive_cpp ALIAS archive_cpp) # same name as after find_package
target_include_directories(archive_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # archive_cpp/ first: our archive.h and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/archive_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(archive_cpp INTERFACE archive_static)
target_compile_definitions(archive_cpp INTERFACE LIBARCHIVE_STATIC) # archive.h: no __declspec(dllimport)
target_compile_features(archive_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(archive_cpp CONFIG) + archive_cpp::archive_cpp.
install(FILES include/archive.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# The C headers, the libraries and the stand-ins in subdirectories, so they never overwrite another package's
# copy of the same files (a system libarchive installs archive.h and libarchive.a too).
install(FILES ${libarchive_SOURCE_DIR}/libarchive/archive.h ${libarchive_SOURCE_DIR}/libarchive/archive_entry.h
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/archive_cpp)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/archive_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/archive_cpp/nonstd)
set_target_properties(zlibstatic PROPERTIES PUBLIC_HEADER "") # zlib asks to install its headers next to a system zlib.h
install(TARGETS archive_cpp archive_static zlibstatic liblzma EXPORT archive_cpp-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/archive_cpp)
install(EXPORT archive_cpp-targets NAMESPACE archive_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/archive_cpp)
install(FILES cmake/archive_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/archive_cpp)

enable_testing()
add_executable(archive_test test/archive_test.cpp)
target_link_libraries(archive_test PRIVATE archive_cpp)
add_test(NAME archive_test COMMAND archive_test)
