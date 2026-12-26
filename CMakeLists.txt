cmake_minimum_required(VERSION 3.21)

project(
    Miin
    VERSION 0.1.14
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# CommonLibSSE-NG: a checkout (or a link to one) in extern/, see README
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(extern/CommonLibSSE-NG)

# The plugin
add_library(${PROJECT_NAME} SHARED
    src/main.cpp
    src/DiagnosticCore.cpp
    src/Module1_CrashContext.cpp
    src/Module4_NearMiss.cpp
    src/Module5_HangDump.cpp
    src/Module6_FrameProfiler.cpp
    src/Module7_PapyrusAlerts.cpp
    src/SymbolPass.cpp
)

target_include_directories(${PROJECT_NAME}
    PRIVATE
        src          # plugin sources
        include      # engine-independent headers (miin/*.hpp)
)

target_precompile_headers(${PROJECT_NAME}
    PRIVATE src/PCH.h
)

# one version number: main.cpp takes it from project() above
target_compile_definitions(${PROJECT_NAME} PRIVATE MIIN_MAJOR=${PROJECT_VERSION_MAJOR} MIIN_MINOR=${PROJECT_VERSION_MINOR} MIIN_PATCH=${PROJECT_VERSION_PATCH})
target_link_libraries(${PROJECT_NAME}
    PRIVATE
        CommonLibSSE::CommonLibSSE
)

target_compile_definitions(${PROJECT_NAME}
    PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
)

target_compile_options(${PROJECT_NAME}
    PRIVATE
        /W4
        /permissive-
        /Zc:preprocessor
        /Zc:__cplusplus
        /wd4702
)

set_target_properties(${PROJECT_NAME} PROPERTIES
    PREFIX ""
    OUTPUT_NAME "${PROJECT_NAME}"
)

# Release builds carry symbols, so a "Miin.dll+XXXX" line in a crash log can be named. /OPT:REF and /OPT:ICF bring
# back the size optimisation that /DEBUG turns off.
target_compile_options(${PROJECT_NAME} PRIVATE $<$<CONFIG:Release>:/Zi>)
target_link_options(${PROJECT_NAME} PRIVATE
    $<$<CONFIG:Release>:/DEBUG:FULL>
    $<$<CONFIG:Release>:/OPT:REF>
    $<$<CONFIG:Release>:/OPT:ICF>
    /PDBALTPATH:%_PDB%   # the DLL names its .pdb without the folder it was built in
)

# Your own modules (see src/main.cpp)
include(local.cmake OPTIONAL)
