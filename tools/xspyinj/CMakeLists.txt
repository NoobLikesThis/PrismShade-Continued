cmake_minimum_required(VERSION 3.20)
project(xspyinj LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(xspyinj
   Main.cpp
   Dependencies/Filesystem/Filesystem.cpp
   Dependencies/Logging/Logging.cpp
   Dependencies/Oxorany/Oxorany.cpp
   Dependencies/Security/Security.cpp
   Dependencies/Thread/Thread.cpp
   Dependencies/Utilities/Utilities.cpp
)
target_include_directories(xspyinj PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(xspyinj PRIVATE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(xspyinj PRIVATE ntdll)
