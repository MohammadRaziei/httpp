# httpp_copy_runtime_dlls(<executable>)
#
# Windows has no rpath: a program finds a DLL in its own folder, in the system folders, or on PATH, and nowhere else. The libraries of
# httpp are built into the folder of the project's root (build/Release) and a test program into its own (build/tests/cpp/Release), so
# without this the program cannot start, and on a machine that shows the loader's error dialog it waits for somebody to click it.
# After the link, the DLLs the program depends on (httpp_utils, httpp_core, and the shared libraries they need) are copied next to it.
# Nothing happens on other platforms, where rpath does the job, or for a static build (HTTPP_BUILD_SHARED_LIBS=OFF, ADR-0138) that
# has no DLL to copy.
function(httpp_copy_runtime_dlls target)
    if(WIN32 AND HTTPP_BUILD_SHARED_LIBS)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_RUNTIME_DLLS:${target}> $<TARGET_FILE_DIR:${target}>
            COMMAND_EXPAND_LISTS)
    endif()
endfunction()
