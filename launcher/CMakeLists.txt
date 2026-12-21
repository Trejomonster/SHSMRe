cmake_minimum_required(VERSION 3.20)

project(ShatteredMemoriesLauncher VERSION 1.0.0 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)
FetchContent_Declare(
    webview2
    URL "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/1.0.2903.40"
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(webview2)

add_executable(ShatteredMemoriesLauncher WIN32
    src/main.cpp
    src/iso9660.cpp
    src/verifier.cpp
    src/settings_io.cpp
    src/pipeline.cpp
    src/resources.rc
    src/app.manifest
)

target_include_directories(ShatteredMemoriesLauncher PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${webview2_SOURCE_DIR}/build/native/include"
)

target_link_libraries(ShatteredMemoriesLauncher PRIVATE
    "${webview2_SOURCE_DIR}/build/native/x64/WebView2LoaderStatic.lib"
    user32
    ole32
    shell32
    shlwapi
    dwmapi
    dxgi
    bcrypt
    advapi32
    comctl32
    uuid
)

target_compile_definitions(ShatteredMemoriesLauncher PRIVATE UNICODE _UNICODE)

if(MSVC)
    target_compile_options(ShatteredMemoriesLauncher PRIVATE /utf-8 /W3 $<$<CONFIG:Release>:/O2>)
    target_link_options(ShatteredMemoriesLauncher PRIVATE
        /DYNAMICBASE
        /HIGHENTROPYVA
        /NXCOMPAT
        /CETCOMPAT
        $<$<CONFIG:Release>:/RELEASE>
        $<$<CONFIG:Release>:/BREPRO>
        $<$<CONFIG:Release>:/PDBALTPATH:%_PDB%>
    )
endif()
