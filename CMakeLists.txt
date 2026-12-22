cmake_minimum_required(VERSION 3.20)
project(StatTweaks CXX)

set(CMAKE_CXX_STANDARD 17)
set(IMGUI ${CMAKE_SOURCE_DIR}/third_party/imgui)
add_library(StatTweaks SHARED
    src/StatTweaks.cpp src/Overlay.cpp src/Parry.cpp src/Inventory.cpp src/Fishing.cpp src/Garden.cpp src/Playtime.cpp src/Stacks.cpp src/MenuFont.cpp
    ${IMGUI}/imgui.cpp ${IMGUI}/imgui_draw.cpp ${IMGUI}/imgui_tables.cpp ${IMGUI}/imgui_widgets.cpp
    ${IMGUI}/backends/imgui_impl_win32.cpp ${IMGUI}/backends/imgui_impl_dx11.cpp)
target_include_directories(StatTweaks PRIVATE include src ${IMGUI} ${IMGUI}/backends)
target_compile_definitions(StatTweaks PRIVATE IMGUI_DISABLE_WIN32_DEFAULT_IME_FUNCTIONS IMGUI_DISABLE_DEMO_WINDOWS
    IMGUI_DISABLE_DEBUG_TOOLS WIN32_LEAN_AND_MEAN NOMINMAX IMGUI_USER_CONFIG="MenuImConfig.h")
target_link_libraries(StatTweaks PRIVATE d3dcompiler user32 gdi32 dwmapi)
if (MSVC)
    set_property(TARGET StatTweaks PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
