cmake_minimum_required(VERSION 3.20)
project(RE4VRDesktopMirror LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Lua 5.4, vendored: the RE4VR mod embeds Lua 5.4 and the plugin runs code in its state.
file(GLOB LUA_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua/*.c")
list(FILTER LUA_SOURCES EXCLUDE REGEX "/(lua|luac)\\.c$")

add_library(lua54 STATIC ${LUA_SOURCES})
target_include_directories(lua54 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua")

add_library(RE4VRDesktopMirror SHARED src/main.cpp)
target_include_directories(RE4VRDesktopMirror PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
target_compile_definitions(RE4VRDesktopMirror PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_link_libraries(RE4VRDesktopMirror PRIVATE lua54 d3d12 dxgi d3dcompiler user32)

set_target_properties(RE4VRDesktopMirror PROPERTIES PREFIX "" OUTPUT_NAME "RE4VRDesktopMirror")