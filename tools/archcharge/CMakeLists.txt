cmake_minimum_required(VERSION 3.20)
project(archcharge C)

add_executable(archcharge archcharge.c)
if(WIN32)
    target_link_libraries(archcharge PRIVATE kernel32 user32 gdi32)
endif()
