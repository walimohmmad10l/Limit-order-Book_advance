cmake_minimum_required(VERSION 3.20)
project(limit_order_book VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(LOB_ENABLE_NATIVE "Enable -march=native in Release builds" ON)

find_package(Threads REQUIRED)

add_library(lob_core INTERFACE)
target_include_directories(lob_core INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(lob_core INTERFACE Threads::Threads)

if(MSVC)
    target_compile_options(lob_core INTERFACE /W4 /permissive-)
else()
    target_compile_options(lob_core INTERFACE -Wall -Wextra -Wpedantic)
    if(LOB_ENABLE_NATIVE AND CMAKE_BUILD_TYPE STREQUAL "Release")
        target_compile_options(lob_core INTERFACE -O3 -march=native)
    endif()
endif()

enable_testing()

add_executable(test_v1_oracle tests/test_v1_oracle.cpp)
target_link_libraries(test_v1_oracle PRIVATE lob_core)
add_test(NAME V1OracleTests COMMAND test_v1_oracle)

add_executable(test_v2_engine tests/test_v2_and_map.cpp)
target_link_libraries(test_v2_engine PRIVATE lob_core)
add_test(NAME V2EngineTests COMMAND test_v2_engine)

add_executable(test_v3_engine tests/test_v3_and_bitmap.cpp)
target_link_libraries(test_v3_engine PRIVATE lob_core)
add_test(NAME V3EngineTests COMMAND test_v3_engine)

add_executable(test_phase4_pipeline tests/test_phase4_pipeline.cpp)
target_link_libraries(test_phase4_pipeline PRIVATE lob_core)
add_test(NAME Phase4PipelineTests COMMAND test_phase4_pipeline)

add_executable(test_nse_tbt tests/test_nse_tbt.cpp)
target_link_libraries(test_nse_tbt PRIVATE lob_core)
add_test(NAME NseMtbtTests COMMAND test_nse_tbt)

add_executable(fuzz_diff tests/fuzz_diff.cpp)
target_link_libraries(fuzz_diff PRIVATE lob_core)
add_test(NAME DifferentialFuzz3Way COMMAND fuzz_diff --ops=200000)

add_executable(lob_benchmark benchmarks/lob_benchmark.cpp)
target_link_libraries(lob_benchmark PRIVATE lob_core)

add_executable(lob_cli src/lob_cli.cpp)
target_link_libraries(lob_cli PRIVATE lob_core)

find_package(Python3 COMPONENTS Development.Module QUIET)
if(Python3_FOUND)
    Python3_add_library(lob_py MODULE python/lob_py.cpp)
    target_link_libraries(lob_py PRIVATE lob_core)
endif()

