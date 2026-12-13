cmake_minimum_required(VERSION 3.16)
project(ChatRooms LANGUAGES CXX)

# ЛР7 «Міжпроцесна взаємодія», варіант 6 ChatRooms. Лише Windows (Winsock, CreatePipe, CreateProcessW).
if(NOT WIN32)
  message(FATAL_ERROR "Проєкт використовує Win32 API і збирається лише у Windows")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_definitions(_WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
  add_compile_options(/W4 /utf-8 /EHsc)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)  # fopen/strerror використано свідомо (прапорець "N" для fopen)
else()
  add_compile_options(-Wall -Wextra)
endif()

add_library(common STATIC src/common/protocol.cpp src/common/net.cpp src/common/journal.cpp)
target_link_libraries(common PUBLIC ws2_32 psapi)

add_executable(history src/history/history.cpp)
target_link_libraries(history PRIVATE common)

add_executable(server src/server/server.cpp src/server/helper_link.cpp)
target_link_libraries(server PRIVATE common)
add_dependencies(server history)  # server.exe запускає history.exe з того самого каталогу

add_executable(client src/client/client.cpp src/client/connection.cpp src/client/bench.cpp)
target_link_libraries(client PRIVATE common)
