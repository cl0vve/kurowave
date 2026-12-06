cmake_minimum_required(VERSION 3.20)
project(KuroWaveApp LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_definitions(_WIN32_WINNT=0x0A00 UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  add_compile_options(/utf-8 /EHsc /W3)
  add_compile_options("$<$<CONFIG:Release>:/O2>")
else()
  add_compile_options(-Wall -Wextra -Wno-unknown-pragmas -Wno-unused-parameter)
  add_compile_options("$<$<CONFIG:Release>:-O2;-ffunction-sections;-fdata-sections>")
  add_link_options("$<$<CONFIG:Release>:-Wl,--gc-sections;-s>" -municode -static)
endif()

set(WV2 "${CMAKE_CURRENT_SOURCE_DIR}/third_party/webview2")

# WIN32 => GUI subsystem (no console window).
add_executable(KuroWave WIN32 main.cpp app.rc)

target_include_directories(KuroWave PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${WV2}/include"
)

# WebView2Loader.dll is loaded dynamically at runtime from fh6-radio\WebView2Loader.dll
# (or adjacent to KuroWave.exe) so the llvm-mingw binary never links MSVC-only
# static CRT symbols from WebView2LoaderStatic.lib.
target_link_libraries(KuroWave PRIVATE
  ole32 oleaut32 user32 gdi32 gdiplus shell32 advapi32 version shlwapi ws2_32 dwmapi uuid
)

if(MSVC)
  target_link_options(KuroWave PRIVATE /MANIFEST:NO)
endif()

set_target_properties(KuroWave PROPERTIES OUTPUT_NAME "KuroWave")
