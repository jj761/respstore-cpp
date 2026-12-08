cmake_minimum_required(VERSION 3.16)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
project(respstore VERSION 1.0.0 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# A plain "cmake -S . -B build" used to produce an unoptimized build with no
# -O flag at all. Default to Release so benchmarks and casual runs are
# representative; pass -DCMAKE_BUILD_TYPE=Debug explicitly for debugging.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_compile_options(-Wall -Wextra -Wshadow)

# ASan + UBSan build: cmake -S . -B build-asan -DRESPSTORE_SANITIZE=ON
option(RESPSTORE_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
if(RESPSTORE_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
    add_link_options(-fsanitize=address,undefined)
endif()

add_library(respstore_core
    src/resp_parser.cpp
    src/server.cpp
    src/command_dispatch.cpp
    src/aof.cpp
    src/rdb.cpp
    src/persistence.cpp
    src/replication.cpp
    src/datastore/string_store.cpp
    src/datastore/hash_store.cpp
    src/datastore/list_store.cpp
    src/skiplist.cpp
    src/datastore/zset_store.cpp
)
target_include_directories(respstore_core PUBLIC src)
target_compile_definitions(respstore_core PUBLIC RESPSTORE_VERSION="${PROJECT_VERSION}")
add_executable(respstore src/main.cpp)
target_link_libraries(respstore PRIVATE respstore_core)

enable_testing()

# Unit tests: one executable per area, linked against the core library and
# calling execute_command()/the stores directly (no sockets, no AOF).
function(respstore_unit_test name)
    add_executable(test_${name} tests/test_${name}.cpp)
    target_include_directories(test_${name} PRIVATE tests)
    target_link_libraries(test_${name} PRIVATE respstore_core)
    add_test(NAME ${name} COMMAND test_${name})
endfunction()

respstore_unit_test(resp_parser)
respstore_unit_test(datastore)
respstore_unit_test(server)
respstore_unit_test(hash_store)
respstore_unit_test(list_store)
respstore_unit_test(skiplist)
respstore_unit_test(zset_store)
respstore_unit_test(hash_store_ttl)
respstore_unit_test(list_store_ttl)
respstore_unit_test(zset_store_ttl)
respstore_unit_test(correctness)
respstore_unit_test(keyspace)
respstore_unit_test(rdb_image)
respstore_unit_test(commands)
target_compile_definitions(test_commands PRIVATE RESPSTORE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# Integration tests: start the real respstore binary as a child process and
# talk to it over TCP (see tests/test_util.h ServerProcess/RespClient).
function(respstore_integration_test name)
    add_executable(test_${name} tests/test_${name}.cpp)
    target_include_directories(test_${name} PRIVATE tests)
    target_compile_definitions(test_${name} PRIVATE RESPSTORE_BINARY="$<TARGET_FILE:respstore>")
    add_dependencies(test_${name} respstore)
    add_test(NAME ${name} COMMAND test_${name})
    set_tests_properties(${name} PROPERTIES LABELS integration TIMEOUT 300)
endfunction()

respstore_integration_test(integration_basic)
respstore_integration_test(integration_network)
respstore_integration_test(integration_persistence)
respstore_integration_test(crash_recovery)
respstore_integration_test(integration_aof_records)
respstore_integration_test(integration_replication)
respstore_integration_test(integration_ops)
