cmake_minimum_required(VERSION 3.14)
project(rms_live_trades LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(rms_live_trades STATIC
    engine/engine.cpp
    engine/query_service.cpp
)

target_include_directories(rms_live_trades PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

if(MSVC)
    target_compile_options(rms_live_trades PRIVATE /W4 /O2)
else()
    target_compile_options(rms_live_trades PRIVATE -Wall -Wextra -Wpedantic -O2)
endif()

add_executable(reconcile_test tests/reconcile_test.cpp)
target_link_libraries(reconcile_test PRIVATE rms_live_trades)

add_executable(bench_engine tests/bench_engine.cpp)
target_link_libraries(bench_engine PRIVATE rms_live_trades)

add_library(rms_live_trades_archive STATIC
    archive/clickhouse_writer.cpp
)
target_include_directories(rms_live_trades_archive PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rms_live_trades_archive PUBLIC rms_live_trades)
if(MSVC)
    target_compile_options(rms_live_trades_archive PRIVATE /W4 /O2)
else()
    target_compile_options(rms_live_trades_archive PRIVATE -Wall -Wextra -Wpedantic -O2)
endif()

option(RMS_WITH_CLICKHOUSE "Enable ClickHouse client (clickhouse-cpp v2.6.0)" OFF)
option(RMS_CLICKHOUSE_OPENSSL "Enable OpenSSL/TLS in clickhouse-cpp" OFF)

if(RMS_WITH_CLICKHOUSE)
    include(FetchContent)
    if(RMS_CLICKHOUSE_OPENSSL)
        set(WITH_OPENSSL YES CACHE BOOL "Enable OpenSSL in clickhouse-cpp" FORCE)
    else()
        set(WITH_OPENSSL NO CACHE BOOL "Enable OpenSSL in clickhouse-cpp" FORCE)
    endif()
    FetchContent_Declare(
        clickhouse-cpp
        GIT_REPOSITORY https://github.com/ClickHouse/clickhouse-cpp.git
        GIT_TAG v2.6.0
    )
    FetchContent_MakeAvailable(clickhouse-cpp)

    target_compile_definitions(rms_live_trades_archive PUBLIC RMS_HAS_CLICKHOUSE)
    target_link_libraries(rms_live_trades_archive PRIVATE clickhouse-cpp-lib)
endif()

if(WIN32)
    add_library(rms_live_trades_ingest STATIC
        ingest/sql_poller.cpp
    )
    target_include_directories(rms_live_trades_ingest PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(rms_live_trades_ingest PUBLIC rms_live_trades odbc32)
    if(MSVC)
        target_compile_options(rms_live_trades_ingest PRIVATE /W4 /O2)
    else()
        target_compile_options(rms_live_trades_ingest PRIVATE -Wall -Wextra -Wpedantic -O2)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/sql_poller_test.cpp")
        add_executable(sql_poller_test tests/sql_poller_test.cpp)
        target_link_libraries(sql_poller_test PRIVATE rms_live_trades_ingest)
    endif()
endif()

enable_testing()
add_test(NAME live_trades_reconcile_test COMMAND reconcile_test)
