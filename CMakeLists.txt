cmake_minimum_required(VERSION 3.16)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
project(respstore VERSION 0.1 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_options(-Wall -Wextra)
add_library(respstore_core
    src/resp_parser.cpp
    src/server.cpp
    src/command_dispatch.cpp
    src/aof.cpp
    src/rdb.cpp
    src/datastore/string_store.cpp
    src/datastore/hash_store.cpp
    src/datastore/list_store.cpp
    src/skiplist.cpp
    src/datastore/zset_store.cpp
)
target_include_directories(respstore_core PUBLIC src)
add_executable(respstore src/main.cpp)
target_link_libraries(respstore PRIVATE respstore_core)
enable_testing()
add_executable(test_resp_parser tests/test_resp_parser.cpp)
target_link_libraries(test_resp_parser PRIVATE respstore_core)
add_test(NAME resp_parser COMMAND test_resp_parser)
add_executable(test_datastore tests/test_datastore.cpp)
target_link_libraries(test_datastore PRIVATE respstore_core)
add_test(NAME datastore COMMAND test_datastore)
add_executable(test_server tests/test_server.cpp)
target_link_libraries(test_server PRIVATE respstore_core)
add_test(NAME server COMMAND test_server)
add_executable(test_hash_store tests/test_hash_store.cpp)
target_link_libraries(test_hash_store PRIVATE respstore_core)
add_test(NAME hash_store COMMAND test_hash_store)
add_executable(test_list_store tests/test_list_store.cpp)
target_link_libraries(test_list_store PRIVATE respstore_core)
add_test(NAME list_store COMMAND test_list_store)
add_executable(test_skiplist tests/test_skiplist.cpp)
target_link_libraries(test_skiplist PRIVATE respstore_core)
add_test(NAME skiplist COMMAND test_skiplist)
add_executable(test_zset_store tests/test_zset_store.cpp)
target_link_libraries(test_zset_store PRIVATE respstore_core)
add_test(NAME zset_store COMMAND test_zset_store)
add_executable(test_hash_store_ttl tests/test_hash_store_ttl.cpp)
target_link_libraries(test_hash_store_ttl PRIVATE respstore_core)
add_test(NAME hash_store_ttl COMMAND test_hash_store_ttl)
add_executable(test_list_store_ttl tests/test_list_store_ttl.cpp)
target_link_libraries(test_list_store_ttl PRIVATE respstore_core)
add_test(NAME list_store_ttl COMMAND test_list_store_ttl)
add_executable(test_zset_store_ttl tests/test_zset_store_ttl.cpp)
target_link_libraries(test_zset_store_ttl PRIVATE respstore_core)
add_test(NAME zset_store_ttl COMMAND test_zset_store_ttl)