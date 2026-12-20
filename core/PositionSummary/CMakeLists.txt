cmake_minimum_required(VERSION 3.12)
project(rms_position_summary LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(rms_pos_engine STATIC
    access/role_index.cpp
    margin/margin_store.cpp
    engine/engine.cpp
    engine/overlay_dispatch.cpp
    engine/query_service.cpp
)

target_include_directories(rms_pos_engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

if(MSVC)
    target_compile_options(rms_pos_engine PRIVATE /W4 /O2)
else()
    target_compile_options(rms_pos_engine PRIVATE -Wall -Wextra -Wpedantic -O2)
endif()

add_executable(reconcile_test tests/reconcile_test.cpp)
target_link_libraries(reconcile_test PRIVATE rms_pos_engine)

add_executable(bench_engine tests/bench_engine.cpp)
target_link_libraries(bench_engine PRIVATE rms_pos_engine)

enable_testing()
add_test(NAME reconcile_test COMMAND reconcile_test)
