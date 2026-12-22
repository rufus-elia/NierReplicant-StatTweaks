#!/bin/sh
# Cross-compiles StatTweaks.dll for Windows x64 (needs: pip install ziglang).
set -e
cd "$(dirname "$0")"
mkdir -p build
DEFS="-DIMGUI_DISABLE_WIN32_DEFAULT_IME_FUNCTIONS -DIMGUI_DISABLE_DEMO_WINDOWS -DIMGUI_DISABLE_DEBUG_TOOLS -DIMGUI_USER_CONFIG=\"MenuImConfig.h\" -DWIN32_LEAN_AND_MEAN -DNOMINMAX"
IMGUI=third_party/imgui
python3 -m ziglang c++ -target x86_64-windows-gnu -std=c++17 -O2 -shared $DEFS \
  -Iinclude -Isrc -I$IMGUI -I$IMGUI/backends -fno-exceptions -Wall -Wextra -Wno-unused-parameter \
  -o build/StatTweaks.dll \
  src/StatTweaks.cpp src/Overlay.cpp src/Parry.cpp src/Inventory.cpp src/Fishing.cpp src/Garden.cpp src/Playtime.cpp src/Stacks.cpp src/MenuFont.cpp \
  $IMGUI/imgui.cpp $IMGUI/imgui_draw.cpp $IMGUI/imgui_tables.cpp $IMGUI/imgui_widgets.cpp \
  $IMGUI/backends/imgui_impl_win32.cpp $IMGUI/backends/imgui_impl_dx11.cpp \
  -ld3dcompiler_47 -luser32 -lgdi32 -ldwmapi
