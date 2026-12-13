# End-to-end check of the "get_cmake_dir() -> find_package(httpp)" story:
# 1) configure + build the example consumer project against the *installed*
#    httpp Python package (PYTHON_INSTALL_DIR),
# 2) run the resulting binary,
# 3) check it actually linked against httpp and produced the expected output.
#
# Invoked as: cmake
#   -DPYTHON_INSTALL_DIR=... -DEXAMPLE_SOURCE_DIR=... -DEXAMPLE_BINARY_DIR=...
#   -P run_consumer_test.cmake

foreach(var PYTHON_INSTALL_DIR EXAMPLE_SOURCE_DIR EXAMPLE_BINARY_DIR)
    if(NOT DEFINED ${var})
        message(FATAL_ERROR "run_consumer_test.cmake: ${var} not set")
    endif()
endforeach()

file(REMOVE_RECURSE "${EXAMPLE_BINARY_DIR}")

# The program goes to one known place in every kind of generator: the multi-config ones (Visual Studio, Xcode) would put it in a
# folder named after the configuration, which this script would then have to guess.
set(config Release)
set(app_dir "${EXAMPLE_BINARY_DIR}/bin")
if(CMAKE_HOST_WIN32)
    set(app_file "${app_dir}/app.exe")
else()
    set(app_file "${app_dir}/app")
endif()

execute_process(
    COMMAND ${CMAKE_COMMAND} -E env "PYTHONPATH=${PYTHON_INSTALL_DIR}"
            ${CMAKE_COMMAND} -S "${EXAMPLE_SOURCE_DIR}" -B "${EXAMPLE_BINARY_DIR}"
            -DCMAKE_BUILD_TYPE=${config}
            -DCMAKE_RUNTIME_OUTPUT_DIRECTORY=${app_dir}
            -DCMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE=${app_dir}
    RESULT_VARIABLE configure_result
    OUTPUT_VARIABLE configure_output
    ERROR_VARIABLE configure_output
)
if(NOT configure_result EQUAL 0)
    message(FATAL_ERROR "consumer project failed to configure:\n${configure_output}")
endif()

execute_process(
    COMMAND ${CMAKE_COMMAND} --build "${EXAMPLE_BINARY_DIR}" --config ${config}
    RESULT_VARIABLE build_result
    OUTPUT_VARIABLE build_output
    ERROR_VARIABLE build_output
)
if(NOT build_result EQUAL 0)
    message(FATAL_ERROR "consumer project failed to build:\n${build_output}")
endif()

execute_process(
    COMMAND "${app_file}"
    RESULT_VARIABLE run_result
    OUTPUT_VARIABLE run_output
    ERROR_VARIABLE run_output
)
if(NOT run_result EQUAL 0)
    message(FATAL_ERROR "consumer app (${app_file}) failed to run (${run_result}):\n${run_output}")
endif()

if(NOT run_output MATCHES "httpp found and linked OK: all checks passed")
    message(FATAL_ERROR "consumer app checks failed or produced unexpected output:\n${run_output}")
endif()

message(STATUS "OK: ${run_output}")
