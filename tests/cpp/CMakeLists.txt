file(GLOB HTTPP_TEST_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/test_*.cpp
)

add_executable(test_httpp_cpp
    ${HTTPP_TEST_SOURCES}
    ${HTTPP_TEST_SOURCE_DIR}/utest/utest_main.cxx
)

target_include_directories(test_httpp_cpp PRIVATE
    ${HTTPP_TEST_SOURCE_DIR}
)

# The tests only ever use httpp::client/httpp::server (the public API,
# already compiled into httpp_core); no third-party include path is needed.
target_link_libraries(test_httpp_cpp PRIVATE httpp::core)
httpp_copy_runtime_dlls(test_httpp_cpp)  # Windows: the DLLs next to the program (ADR-0139)
target_compile_definitions(test_httpp_cpp PRIVATE HTTPP_SWAGGER_UI_DIR="${PROJECT_SOURCE_DIR}/src/third_party/swagger-ui")
target_compile_definitions(test_httpp_cpp PRIVATE HTTPP_EXPECT_EMBED_GZIP=$<BOOL:${HTTPP_EMBED_COMPRESS}>)

# The engine tests (test_async_*.cpp) drive internal classes directly. Those are not
# exported from the shared library (hidden visibility), so compile them in.
target_sources(test_httpp_cpp PRIVATE ${PROJECT_SOURCE_DIR}/src/core/async_http.cpp ${PROJECT_SOURCE_DIR}/src/core/tls_session.cpp ${PROJECT_SOURCE_DIR}/src/core/async_server.cpp ${PROJECT_SOURCE_DIR}/src/core/websocket.cpp
    ${PROJECT_SOURCE_DIR}/src/core/mbedtls_threading.cpp  # registers the alt threading layer for the copy of Mbed TLS in this binary
    ${PROJECT_SOURCE_DIR}/src/core/inflate.cpp            # internal too (vendored stb inflate and deflate), so compiled in as well
    ${PROJECT_SOURCE_DIR}/src/core/deflate.cpp
    ${PROJECT_SOURCE_DIR}/src/core/content_decode.cpp)
target_include_directories(test_httpp_cpp SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/src/third_party)
target_link_libraries(test_httpp_cpp PRIVATE httpp_llhttp mbedtls mbedx509)
# tls_session.cpp is compiled into the tests and uses the Keychain APIs, so the tests link the frameworks too.
if(APPLE)
    find_library(COREFOUNDATION_LIBRARY CoreFoundation REQUIRED)
    find_library(SECURITY_LIBRARY Security REQUIRED)
    target_link_libraries(test_httpp_cpp PRIVATE ${COREFOUNDATION_LIBRARY} ${SECURITY_LIBRARY})
endif()
if(WIN32)
    target_link_libraries(test_httpp_cpp PRIVATE crypt32)
endif()
target_include_directories(test_httpp_cpp PRIVATE ${PROJECT_SOURCE_DIR}/src/core ${PROJECT_SOURCE_DIR}/src/utils)
target_include_directories(test_httpp_cpp SYSTEM PRIVATE ${HTTPP_ASIO_INCLUDE_DIR})
target_compile_definitions(test_httpp_cpp PRIVATE ASIO_STANDALONE ASIO_NO_DEPRECATED)
if(WIN32)
    # utest.h includes <Windows.h>; keep it from dragging in the legacy <winsock.h>, which conflicts
    # with <winsock2.h> (used by the engine tests and by Asio).
    target_compile_definitions(test_httpp_cpp PRIVATE _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(test_httpp_cpp PRIVATE ws2_32 mswsock)
endif()
if(MSVC)
    set_source_files_properties(${PROJECT_SOURCE_DIR}/src/core/async_http.cpp ${PROJECT_SOURCE_DIR}/src/core/async_server.cpp PROPERTIES COMPILE_OPTIONS "/bigobj")
endif()

add_test(NAME test_httpp_cpp COMMAND $<TARGET_FILE:test_httpp_cpp>)

add_custom_target(httpp_test_cpp
    COMMAND ${CMAKE_COMMAND} -E echo "-- Running c++ tests..."
    COMMAND $<TARGET_FILE:test_httpp_cpp>
    WORKING_DIRECTORY ${HTTPP_TEST_BINARY_DIR}
)
add_dependencies(httpp_test_cpp test_httpp_cpp)
add_dependencies(httpp_test httpp_test_cpp)
