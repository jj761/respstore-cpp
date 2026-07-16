cmake_minimum_required(VERSION 3.16)
project(respstore VERSION 0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_options(-Wall -Wextra)

add_library(respstore_core
    src/resp_parser.cpp
    src/server.cpp
    src/command_dispatch.cpp
)
target_include_directories(respstore_core PUBLIC src)

add_executable(respstore src/main.cpp)
target_link_libraries(respstore PRIVATE respstore_core)

enable_testing()
add_executable(test_resp_parser tests/test_resp_parser.cpp)
target_link_libraries(test_resp_parser PRIVATE respstore_core)
add_test(NAME resp_parser COMMAND test_resp_parser)
