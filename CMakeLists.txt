cmake_minimum_required(VERSION 3.16)
project(selfheal CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_package(CURL REQUIRED)
find_package(Threads REQUIRED)

# Core library: everything except the entry points.
add_library(selfheal_core
    src/util/env.cpp
    src/sandbox/sandbox_manager.cpp
    src/agent/llm_client.cpp
    src/agent/agent.cpp
    src/store/run_store.cpp
    src/server/server.cpp
)
target_include_directories(selfheal_core PUBLIC src third_party)
target_link_libraries(selfheal_core PUBLIC CURL::libcurl Threads::Threads)
target_compile_options(selfheal_core PRIVATE -Wall -Wextra)

# Main binary: `selfheal serve`, `selfheal llm "..."`, `selfheal build "..."`.
add_executable(selfheal src/main.cpp)
target_link_libraries(selfheal PRIVATE selfheal_core)
target_compile_options(selfheal PRIVATE -Wall -Wextra)

# Stand-alone sandbox test driver (runs the apps in test_apps/).
add_executable(sandbox_test tools/sandbox_test.cpp)
target_link_libraries(sandbox_test PRIVATE selfheal_core)
target_compile_options(sandbox_test PRIVATE -Wall -Wextra)
