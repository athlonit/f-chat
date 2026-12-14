cmake_minimum_required(VERSION 3.24)
project(f-chat VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# All third-party dependencies are statically linked into the binary:
# FTXUI (static lib), nlohmann/json (header-only), cpp-httplib (header-only)
# and OpenSSL (.a). Only the system C/C++ runtime and libc stay dynamic.
set(BUILD_SHARED_LIBS OFF)
set(OPENSSL_USE_STATIC_LIBS ON)

find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

include(FetchContent)

FetchContent_Declare(ftxui
  GIT_REPOSITORY https://github.com/ArthurSonzogni/FTXUI
  GIT_TAG v4.0.0
  GIT_SHALLOW TRUE
  # Backport of FTXUI#1198: caret on the frame's last line/column was drawn
  # one cell off, because "\x1B[0A" moves up 1, not 0.
  PATCH_COMMAND git checkout -- .
  COMMAND git apply ${CMAKE_CURRENT_SOURCE_DIR}/patches/ftxui-v4.0.0-cursor-zero-move.patch)
FetchContent_Declare(nlohmann_json
  GIT_REPOSITORY https://github.com/nlohmann/json
  GIT_TAG v3.12.0
  GIT_SHALLOW TRUE)
FetchContent_Declare(httplib
  GIT_REPOSITORY https://github.com/yhirose/cpp-httplib
  GIT_TAG v0.67.0
  GIT_SHALLOW TRUE)

set(FTXUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
set(HTTPLIB_REQUIRE_OPENSSL ON CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(ftxui nlohmann_json httplib)

add_executable(f-chat
  src/main.cpp
  src/config.cpp
  src/http.cpp
  src/search.cpp
  src/tools.cpp
  src/session.cpp
  src/api.cpp
  src/md.cpp
  src/settings.cpp
  src/ui.cpp)

target_compile_definitions(f-chat PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT)
target_link_libraries(f-chat PRIVATE
  ftxui::screen ftxui::dom ftxui::component
  nlohmann_json::nlohmann_json
  httplib::httplib
  OpenSSL::SSL OpenSSL::Crypto
  Threads::Threads)
target_compile_options(f-chat PRIVATE -Wall -Wextra)
