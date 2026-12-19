cmake_minimum_required(VERSION 3.21)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/cmake")
include(DynamicVersion)

extract_version_string(
    HEADER_FILE ${CMAKE_CURRENT_LIST_DIR}/include/httpp.h
    VERSION_PREFIX HTTPP_
    OUTPUT_VAR PROJECT_VERSION
)

project(httpp LANGUAGES CXX VERSION ${PROJECT_VERSION})
message(STATUS "Project: ${PROJECT_NAME}@v${PROJECT_VERSION}")
include(Startup)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(Optimize)

# Project options
option(HTTPP_BUILD_TESTS "Build tests" ${PROJECT_IS_TOP_LEVEL})
option(HTTPP_BUILD_PYTHON "Build Python bindings" ${PROJECT_IS_TOP_LEVEL})
# TLS (https and wss, client and server) comes from Mbed TLS, a submodule that is generated (Python) and compiled with the rest. OFF leaves it out: no Mbed TLS,
# no generator step, a smaller library. https and server::tls() then fail with a message that says why (src/core/tls_session_off.cpp, ADR-0140). The wheels
# and the SDK keep the default.
option(HTTPP_WITH_TLS "Build with TLS (https, wss) over Mbed TLS (OFF: https and server::tls() report that the build has no TLS, ADR-0140)" ON)
# httpp_utils and httpp_core are shared libraries. OFF builds them as static archives, for a program that is the only module of its process
# (the sanitizer jobs of CI, an application that links httpp into its own executable). It is refused with the Python bindings: each extension
# module would carry its own copy, and the logger registry must exist once per process (ADR-0086, ADR-0138).
option(HTTPP_BUILD_SHARED_LIBS "Build httpp_utils and httpp_core as shared libraries (OFF: static archives, ADR-0138)" ON)
if(NOT HTTPP_BUILD_SHARED_LIBS AND (HTTPP_BUILD_PYTHON OR DEFINED SKBUILD))
    message(FATAL_ERROR "HTTPP_BUILD_SHARED_LIBS=OFF cannot be combined with the Python bindings: every extension module would get its own copy "
                        "of the logger registry. Pass -DHTTPP_BUILD_PYTHON=OFF as well (see ADR-0138).")
endif()
if(HTTPP_BUILD_SHARED_LIBS)
    set(HTTPP_LIBRARY_TYPE SHARED)
else()
    set(HTTPP_LIBRARY_TYPE STATIC)
endif()

set(HTTPP_SOURCE_DIR ${PROJECT_SOURCE_DIR})

# --- httpp C++ core ---
# mbedtls is a git submodule at src/third_party/mbedtls (built from
# source, no system package). It is included only from src/core/*.cpp,
# never from a public include/httpp/*.hpp header, and is compiled with
# hidden visibility so it never leaks into the httpp .so/.a's public
# symbols.
file(GLOB HTTPP_CORE_SOURCES ${PROJECT_SOURCE_DIR}/src/core/*.cpp)
# TLS is one translation unit behind an internal interface (internal/tls_session.hpp): the Mbed TLS one, or the one that refuses everything.
if(HTTPP_WITH_TLS)
    list(FILTER HTTPP_CORE_SOURCES EXCLUDE REGEX "/tls_session_off\\.cpp$")
else()
    list(FILTER HTTPP_CORE_SOURCES EXCLUDE REGEX "/(tls_session|mbedtls_threading)\\.cpp$")
endif()

# Swagger UI (vendored in src/third_party/swagger-ui) is compiled into the library: at CONFIGURE time its three
# files become a generated header (cmake/EmbedFile.cmake), so /docs needs no data files at run time. They are stored gzip-compressed
# (COMPRESS, ADR-0031; -DHTTPP_EMBED_COMPRESS=OFF stores them as they are).
include(EmbedFile)
include(CopyRuntimeDlls)
set(HTTPP_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(HTTPP_SWAGGER_UI_DIR ${PROJECT_SOURCE_DIR}/src/third_party/swagger-ui)
embed_files(
    OUTPUT    ${HTTPP_GENERATED_DIR}/httpp_swagger_ui_data.hpp
    NAMESPACE httpp::embedded
    COMPRESS
    FILES
        swagger_ui_bundle_js    ${HTTPP_SWAGGER_UI_DIR}/swagger-ui-bundle.js
        swagger_ui_css          ${HTTPP_SWAGGER_UI_DIR}/swagger-ui.css
        swagger_ui_icon_svg     ${HTTPP_SWAGGER_UI_DIR}/swagger-api-icon.svg
)

# The file browser page (src/assets/file_browser.html) is embedded the same way (ADR-0032).
embed_files(
    OUTPUT    ${HTTPP_GENERATED_DIR}/httpp_file_browser_data.hpp
    NAMESPACE httpp::embedded
    COMPRESS
    FILES
        file_browser_html       ${PROJECT_SOURCE_DIR}/src/assets/file_browser.html
)

# liburlparser (git submodule, built from source - no system package) does the real URL parsing
# (scheme/host/port/path, IPv4/IPv6). Its url type IS httpp::url (ADR-0067), so <httpp/url.hpp>
# includes <urlparser.h> and the library is linked PUBLIC. It is built SHARED on purpose: the Public
# Suffix List is process-wide state (urlparser::psl::instance()), and a static copy inside libhttpp
# plus another in the application would be two lists, so httpp::fetch_public_suffix_list() would load into
# the wrong one. It is built without the embedded list (httpp never needs it; the function loads one on demand).
set(BUILD_PYTHON OFF CACHE BOOL "" FORCE)
set(URLPARSER_SHARED ON CACHE BOOL "" FORCE)
set(URLPARSER_PSL OFF CACHE BOOL "" FORCE)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
add_subdirectory(${PROJECT_SOURCE_DIR}/src/third_party/liburlparser)

if(HTTPP_WITH_TLS)
    # mbedtls (TLS support for HTTPS: src/core/tls_session.cpp).
    set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
    set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
    set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
    # mbedtls's codegen'd sources (library/error.c,
    # tf-psa-crypto/core/psa_crypto_driver_wrappers_no_static.c, etc.) must
    # exist on disk before add_subdirectory() below runs. mbedtls generates
    # them itself via its own GEN_FILES option on Linux/macOS, but defaults
    # GEN_FILES OFF on any Windows host (assuming a release tarball with these
    # files already bundled). We build mbedtls from a git submodule, which
    # never has them on any platform, so we generate them ourselves here,
    # unconditionally, using mbedtls's own official scripts - the approach
    # mbedtls's maintainers recommend: https://github.com/Mbed-TLS/mbedtls/issues/10678.
    # Requires Python 3 and Perl on PATH (both are already required to build
    # mbedtls from a git checkout, per its own documentation).
    set(_httpp_mbedtls_dir ${PROJECT_SOURCE_DIR}/src/third_party/mbedtls)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    execute_process(
        COMMAND ${Python3_EXECUTABLE} framework/scripts/make_generated_files.py
        WORKING_DIRECTORY ${_httpp_mbedtls_dir}/tf-psa-crypto
        RESULT_VARIABLE _httpp_mbedtls_gen_result
    )
    if(NOT _httpp_mbedtls_gen_result EQUAL 0)
        message(FATAL_ERROR "Failed to generate tf-psa-crypto sources (exit ${_httpp_mbedtls_gen_result})")
    endif()
    execute_process(
        COMMAND ${Python3_EXECUTABLE} scripts/make_generated_files.py
        WORKING_DIRECTORY ${_httpp_mbedtls_dir}
        RESULT_VARIABLE _httpp_mbedtls_gen_result
    )
    if(NOT _httpp_mbedtls_gen_result EQUAL 0)
        message(FATAL_ERROR "Failed to generate mbedtls sources (exit ${_httpp_mbedtls_gen_result})")
    endif()
    # mbedtls's own install() rules are unconditional unless this is forced ON
    # (its "am I a subproject" auto-detection doesn't reliably suppress them);
    # httpp links it in statically and never re-exports its headers/libs, so
    # nothing from mbedtls itself belongs in the installed wheel.
    set(DISABLE_PACKAGE_CONFIG_AND_INSTALL ON CACHE BOOL "" FORCE)
    # Thread safety of Mbed TLS: its process-wide state (PSA random generator, key slots) is only locked when the
    # threading layer is enabled, and httpp does TLS on many threads. See cmake/httpp_mbedtls_config.h.
    option(HTTPP_MBEDTLS_THREADING_ALT "Use the alt threading layer (always on for Windows) instead of pthread" OFF)
    if(HTTPP_MBEDTLS_THREADING_ALT)
        add_compile_definitions(HTTPP_MBEDTLS_THREADING_ALT)
    endif()
    set(TF_PSA_CRYPTO_USER_CONFIG_FILE ${PROJECT_SOURCE_DIR}/cmake/httpp_mbedtls_config.h CACHE FILEPATH "" FORCE)
    find_package(Threads REQUIRED)
    set(LINK_WITH_PTHREAD ON CACHE BOOL "" FORCE)
    # threading_alt.h (the alt layer's types) must be found by every Mbed TLS source (it builds several object libraries
    # that do not see each other's include paths) and by everything that includes its headers: a directory-level include
    # path, inherited by the subdirectories added below, reaches all of them.
    if(WIN32 OR HTTPP_MBEDTLS_THREADING_ALT)
        include_directories(${PROJECT_SOURCE_DIR}/src/core/mbedtls_alt)
    endif()
    add_subdirectory(${PROJECT_SOURCE_DIR}/src/third_party/mbedtls)
endif()

# llhttp (vendored release C sources, unmodified, no Node needed): the HTTP/1.x parser of the async
# server and client. Own C static target so the generated code is built without
# httpp's -Wall -Wextra -Wpedantic; see src/third_party/llhttp/VENDORED.md.
enable_language(C)
add_library(httpp_llhttp STATIC
    ${PROJECT_SOURCE_DIR}/src/third_party/llhttp/src/llhttp.c
    ${PROJECT_SOURCE_DIR}/src/third_party/llhttp/src/api.c
    ${PROJECT_SOURCE_DIR}/src/third_party/llhttp/src/http.c)
target_include_directories(httpp_llhttp PUBLIC
    ${PROJECT_SOURCE_DIR}/src/third_party/llhttp/include)
set_target_properties(httpp_llhttp PROPERTIES
    LINKER_LANGUAGE C POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
target_compile_options(httpp_llhttp PRIVATE
    $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)

# --- httpp_utils: the base library (ADR-0086) ---
# logging (httpp/logging.hpp, with sformat), path (httpp/path.hpp), progress (httpp/progress.hpp) and the small helpers of httpp/utils.hpp (sha256, env). Rule of membership: a source goes
# here only if it needs nothing but the standard library, the operating system and header-only code: no httpp_core, TLS, asio, urlparser
# or curl. A program that only wants to log links this and ships a few hundred KB, not the HTTP stack.
# SHARED by default (HTTPP_BUILD_SHARED_LIBS), and never static where more than one module of a process uses it: the logger registry
# (get_logger("libspeech.dsp")) must exist once per process. With two copies, a logger made by a library and the handler the Python
# bridge installs would sit in different registries and records would be lost. Static is for a process with one module (ADR-0138).
file(GLOB HTTPP_UTILS_SOURCES ${PROJECT_SOURCE_DIR}/src/utils/*.cpp)
add_library(httpp_utils ${HTTPP_LIBRARY_TYPE} ${HTTPP_UTILS_SOURCES})
add_library(httpp::utils ALIAS httpp_utils)
# HTTPP_UTILS_API is dllexport only while this library's own sources are compiled (see include/httpp/export.hpp).
target_compile_definitions(httpp_utils PRIVATE HTTPP_BUILDING_UTILS_DLL)
set_target_properties(httpp_utils PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    MACOSX_RPATH ON
    INSTALL_NAME_DIR "@rpath"
)
# Same folder as libhttpp: delocate / auditwheel resolve a library's dependencies through that library's own RPATH.
if(APPLE)
    set_target_properties(httpp_utils PROPERTIES INSTALL_RPATH "@loader_path")
elseif(NOT WIN32)
    set_target_properties(httpp_utils PROPERTIES INSTALL_RPATH "$ORIGIN")
endif()
target_include_directories(httpp_utils
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:httpp/sdk/include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/utils
)
# indicators (progress.cpp) is vendored and header-only: no library comes with it.
target_include_directories(httpp_utils SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party)
if(WIN32)
    target_link_libraries(httpp_utils PRIVATE advapi32)  # the Event Log (ADR-0011)
elseif(ANDROID)
    target_link_libraries(httpp_utils PRIVATE log)       # logcat
endif()
find_package(Threads REQUIRED)
target_link_libraries(httpp_utils PUBLIC Threads::Threads)
target_compile_options(httpp_utils PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/W4 /EHsc>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>
)
apply_optimization_flags(httpp_utils)

add_library(httpp_core ${HTTPP_LIBRARY_TYPE} ${HTTPP_CORE_SOURCES})
add_library(httpp::core ALIAS httpp_core)

# Windows/MSVC dllexport-vs-dllimport: HTTPP_API (include/httpp/export.hpp)
# resolves to __declspec(dllexport) only when HTTPP_BUILDING_DLL is defined.
# It must be defined while compiling httpp_core's OWN translation units
# (client.cpp/server.cpp/url.cpp) so the public classes are actually
# exported from httpp.dll - and must NOT be defined for anyone
# consuming the already-built DLL (they need dllimport instead), hence
# PRIVATE, not PUBLIC/INTERFACE.
target_compile_definitions(httpp_core PRIVATE HTTPP_BUILDING_DLL)
# A build that has the tests says so to the code, which then checks where loop-bound objects are destroyed even though NDEBUG is set (loop_ref.hpp, ADR-0142).
# Not in the wheels: a wheel is a top-level build too, so it gets HTTPP_BUILD_TESTS by default, and a check that aborts the process belongs in a test run.
if(HTTPP_BUILD_TESTS AND NOT DEFINED SKBUILD)
    target_compile_definitions(httpp_core PRIVATE HTTPP_BUILD_TESTS)
endif()
# Static archives: no dllexport/dllimport anywhere (include/httpp/export.hpp). PUBLIC, so whoever links the archive compiles the same way.
if(NOT HTTPP_BUILD_SHARED_LIBS)
    target_compile_definitions(httpp_utils PUBLIC HTTPP_STATIC)
    target_compile_definitions(httpp_core PUBLIC HTTPP_STATIC)
endif()

set_target_properties(httpp_core PROPERTIES
    OUTPUT_NAME httpp          # libhttpp.so, libhttpp.dylib, httpp.dll (the target keeps the name httpp_core)
    PDB_NAME httpp_lib         # not httpp.pdb: the command line httpp.exe has that one
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    MACOSX_RPATH ON
    INSTALL_NAME_DIR "@rpath"
)
# libhttpp needs liburlparser (ADR-0067) and libhttpp_utils (ADR-0086), which is installed in the same folder (httpp/sdk/lib in the wheel, <prefix>/lib in
# an install). Its own RPATH must name that folder: delocate (macOS wheel repair) and auditwheel resolve a library's dependencies
# through that library's RPATH, not through the module that loads it ("@rpath/liburlparser.2.dylib not found").
if(APPLE)
    set_target_properties(httpp_core PROPERTIES INSTALL_RPATH "@loader_path")
elseif(NOT WIN32)
    set_target_properties(httpp_core PROPERTIES INSTALL_RPATH "$ORIGIN")
endif()

target_include_directories(httpp_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:httpp/sdk/include>
)
# SYSTEM: these are vendored/third-party headers we don't control (indicators, etc.). Marking them SYSTEM tells the compiler their own internal
# warnings (e.g. indicators.hpp's narrowing-conversion C4244/C4267 on MSVC)
# aren't ours to fix and shouldn't surface under our own -Wall/-Wextra/-W4
# below - without patching vendored code to silence its own warnings.
target_include_directories(httpp_core PRIVATE ${HTTPP_GENERATED_DIR} ${PROJECT_SOURCE_DIR}/src/utils)  # src/utils: internal/logging.hpp
target_include_directories(httpp_core SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party
    ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/CLI11  # src/core/application.cpp (ADR-0130); never in a public header
)
# CLI11 without std::filesystem: the macOS 10.13 target does not have it (the same switch as httpp_cli below).
target_compile_definitions(httpp_core PRIVATE CLI11_HAS_FILESYSTEM=0)

find_package(Threads REQUIRED)
target_link_libraries(httpp_core PUBLIC Threads::Threads)
# PUBLIC: the public headers of httpp_core include httpp/path.hpp and httpp/logging.hpp, so everything that links httpp::core keeps
# working unchanged. libhttpp finds libhttpp_utils through its own RPATH (below), both in the same folder.
target_link_libraries(httpp_core PUBLIC httpp_utils)
target_link_libraries(httpp_core PRIVATE httpp_llhttp)
# PUBLIC: httpp::url is urlparser::url, so every consumer compiles against urlparser.h and links the shared library. The real target name is used, not the
# liburlparser:: alias, so the wheel's httppTargets export can carry it.
target_link_libraries(httpp_core PUBLIC urlparser)

# HTTPS support: mbedtls is linked PRIVATE and only src/core/tls_session.cpp
# includes its headers, so consumers of httpp never need mbedtls on their own
# include/link path.
if(HTTPP_WITH_TLS)
    target_link_libraries(httpp_core PRIVATE mbedtls mbedx509)
endif()
# Asio (standalone, header-only, vendored) runs the async engines: the server's
# connection loop and the non-blocking client (epoll on Linux, kqueue on macOS,
# IOCP on Windows). It is only ever included from src/core/async_server.cpp and
# src/core/async_http.cpp.
# Where Asio comes from, in order:
#   1. -DHTTPP_ASIO_INCLUDE_DIR=<directory containing asio.hpp>  (offline builds, packagers)
#   2. src/third_party/asio, if it holds a copy: a git submodule (<dir>/asio/include)
#      or a plain copy (<dir>/include)
#   3. downloaded at configure time, pinned by version and SHA-256 (about 3 MB)
set(HTTPP_ASIO_VERSION 1.34.2)
set(HTTPP_ASIO_SHA256 f3bac015305fbb700545bd2959fbc52d75a1ec2e05f9c7f695801273ceb78cf5)
set(HTTPP_ASIO_INCLUDE_DIR "" CACHE PATH "Directory containing asio.hpp (empty: auto-detect, else download)")
if(NOT HTTPP_ASIO_INCLUDE_DIR)
    foreach(_candidate
            ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/asio/asio/include
            ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/asio/include)
        if(EXISTS "${_candidate}/asio.hpp")
            set(HTTPP_ASIO_INCLUDE_DIR "${_candidate}" CACHE PATH "" FORCE)
            break()
        endif()
    endforeach()
endif()
if(NOT HTTPP_ASIO_INCLUDE_DIR)
    include(FetchContent)
    if(POLICY CMP0135)
        cmake_policy(SET CMP0135 NEW) # extracted files get the time of extraction
    endif()
    string(REPLACE "." "-" _asio_tag "asio-${HTTPP_ASIO_VERSION}")
    FetchContent_Declare(httpp_asio
        URL https://codeload.github.com/chriskohlhoff/asio/tar.gz/refs/tags/${_asio_tag}
        URL_HASH SHA256=${HTTPP_ASIO_SHA256})
    FetchContent_MakeAvailable(httpp_asio) # Asio has no CMakeLists.txt: this only downloads and extracts
    set(HTTPP_ASIO_INCLUDE_DIR "${httpp_asio_SOURCE_DIR}/asio/include" CACHE PATH "" FORCE)
endif()
message(STATUS "Asio ${HTTPP_ASIO_VERSION}: ${HTTPP_ASIO_INCLUDE_DIR}")

target_include_directories(httpp_core SYSTEM PRIVATE ${HTTPP_ASIO_INCLUDE_DIR})
target_compile_definitions(httpp_core PRIVATE ASIO_STANDALONE ASIO_NO_DEPRECATED)
if(WIN32)
    # Asio wants the target Windows version spelled out (Windows 10 and later).
    target_compile_definitions(httpp_core PRIVATE _WIN32_WINNT=0x0A00)
    target_link_libraries(httpp_core PRIVATE ws2_32 mswsock crypt32)
endif()
# The operating system log handlers (src/utils/logging.cpp, ADR-0011) link in httpp_utils (advapi32, liblog).
if(MSVC)
    # Asio's templates produce very large object files.
    set_source_files_properties(${PROJECT_SOURCE_DIR}/src/core/async_http.cpp ${PROJECT_SOURCE_DIR}/src/core/async_server.cpp PROPERTIES COMPILE_OPTIONS "/bigobj")
endif()

# macOS: src/core/tls_session.cpp reads the system trust store via the Keychain APIs,
# which pulls in CoreFoundation/Security symbols (e.g. SecTrustSettingsCopyCertificates).
# These aren't linked by default and must be added explicitly, or the final
# link of libhttpp.dylib fails with "symbol(s) not found for architecture".
if(APPLE)
    find_library(COREFOUNDATION_LIBRARY CoreFoundation REQUIRED)
    find_library(SECURITY_LIBRARY Security REQUIRED)
    target_link_libraries(httpp_core PRIVATE ${COREFOUNDATION_LIBRARY} ${SECURITY_LIBRARY})
endif()

target_compile_options(httpp_core PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/W4 /EHsc>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>
)

apply_optimization_flags(httpp_core)

# --- the command line: `httpp` (ADR-0041) ---
# Native commands (server, browse, download, curl) are this executable, started by httpp_cli.py (next to the package) in the wheel; run on its
# own it hands `httpp py ...` to `python -m httpp`. CLI11 is one vendored header (src/third_party/CLI11, unmodified). std::filesystem is switched off in it
# because the macOS 10.13 target does not have it.
option(HTTPP_BUILD_CLI "Build the httpp command line" ON)
if(HTTPP_BUILD_CLI)
    add_executable(httpp_cli
        ${PROJECT_SOURCE_DIR}/src/cli/httpp_cli.cpp
        ${PROJECT_SOURCE_DIR}/src/cli/serve.cpp
        ${PROJECT_SOURCE_DIR}/src/cli/download.cpp
        ${PROJECT_SOURCE_DIR}/src/cli/curl_command.cpp)
    set_target_properties(httpp_cli PROPERTIES
        OUTPUT_NAME httpp
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
    target_link_libraries(httpp_cli PRIVATE httpp_core)
    target_include_directories(httpp_cli SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/src/third_party/CLI11)
    target_include_directories(httpp_cli PRIVATE ${PROJECT_SOURCE_DIR}/src/core ${PROJECT_SOURCE_DIR}/src/utils)
    target_compile_definitions(httpp_cli PRIVATE CLI11_HAS_FILESYSTEM=0)
    if(WIN32)
        target_compile_definitions(httpp_cli PRIVATE _WIN32_WINNT=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    target_compile_options(httpp_cli PRIVATE
        $<$<CXX_COMPILER_ID:MSVC>:/W4 /EHsc>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>
    )
    apply_optimization_flags(httpp_cli)

    # The executable sits in a bin/ folder next to lib/ (<prefix>/bin and <prefix>/lib for an SDK install, httpp/sdk/bin and
    # httpp/sdk/lib inside the wheel), so one relative RPATH finds libhttpp in both.
    if(APPLE)
        # @loader_path, not @executable_path: for the executable itself they are the same folder at run time, but delocate
        # (cibuildwheel's repair step) resolves @loader_path and fails with "@rpath/libhttpp.dylib not found" on @executable_path.
        set(_httpp_cli_origin "@loader_path")
    else()
        set(_httpp_cli_origin "$ORIGIN")
    endif()
    set_target_properties(httpp_cli PROPERTIES INSTALL_RPATH "${_httpp_cli_origin}/../lib")
    if(DEFINED SKBUILD)
        # Inside the package, not in the scripts directory: httpp_cli.py (the `httpp` command, next to the package) finds it and runs it.
        install(TARGETS httpp_cli RUNTIME DESTINATION httpp/sdk/bin COMPONENT httpp_wheel)
    endif()
endif()

if(HTTPP_BUILD_PYTHON OR DEFINED SKBUILD)
    set(PYTHON_INSTALL_DIR ${CMAKE_BINARY_DIR}/python/install)
    add_subdirectory(${PROJECT_SOURCE_DIR}/src/bindings/python)
    if(DEFINED SKBUILD)
        return()
    endif()
endif()

# Installation
install(TARGETS httpp_utils httpp_core
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin  # the DLL on Windows, next to bin/httpp.exe
)
install(DIRECTORY include DESTINATION .)
if(HTTPP_BUILD_CLI)
    install(TARGETS httpp_cli RUNTIME DESTINATION bin)
endif()

# Tests
if(HTTPP_BUILD_TESTS)
    enable_testing()
    set(CMAKE_CTEST_ARGUMENTS "--output-on-failure" "-V")
    add_subdirectory(${PROJECT_SOURCE_DIR}/tests)
endif()
