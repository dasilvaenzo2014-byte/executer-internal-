cmake_minimum_required(VERSION 3.20)
project(GLHyperionEmulator LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(GLHyperionEmulator WIN32
    main.cpp
    VehRuntime.cpp
    ApiResolver.cpp
    ModuleStomp.cpp
    HyperionIpc.cpp
)

target_compile_options(GLHyperionEmulator PRIVATE
    /W4 /permissive-
    /GS           # stack cookies
    /Zi           # debug info
    $<$<CONFIG:Release>:/O2 /GL>
)

target_link_options(GLHyperionEmulator PRIVATE
    /SUBSYSTEM:CONSOLE
    /LTCG:OFF      # disable LTO so we can inspect the binary
    $<$<CONFIG:Release>:/OPT:REF /OPT:ICF>
)

target_link_libraries(GLHyperionEmulator PRIVATE
    ntdll
    advapi32
    psapi
    kernel32
    crypt32
    shlwapi
)

# Output alongside GLInternal.dll
set_target_properties(GLHyperionEmulator PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/../Build"
)
