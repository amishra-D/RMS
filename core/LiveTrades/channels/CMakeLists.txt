# Live channel layer for LiveTrades. Self-contained: build it on its own
#     cmake -S channels -B build_channels && cmake --build build_channels
#     ctest --test-dir build_channels --output-on-failure
# or pull it into the repo's top-level build with:  add_subdirectory(channels)
cmake_minimum_required(VERSION 3.14)
project(lt_channels LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(LT_CHANNELS_SANITIZE "Build with address + undefined sanitizers (GCC/Clang)" OFF)
option(LT_BUILD_JWT_AUTH "Build the production HS256 JWT verifier (requires OpenSSL and nlohmann-json)" OFF)

find_package(Threads REQUIRED)

# The engine sources, compiled as they are (read only). Used by the tests.
add_library(lt_channels_engine_src STATIC
  ${CMAKE_CURRENT_SOURCE_DIR}/../engine/engine.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../engine/query_service.cpp)

# The channel layer itself
add_library(lt_channels STATIC channel_hub.cpp)
target_link_libraries(lt_channels PUBLIC Threads::Threads)
if(MSVC)
  target_compile_options(lt_channels PRIVATE /W4)
else()
  target_compile_options(lt_channels PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(LT_CHANNELS_SANITIZE AND NOT MSVC)
  foreach(t lt_channels lt_channels_engine_src)
    target_compile_options(${t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
  endforeach()
  target_link_libraries(lt_channels PUBLIC -fsanitize=address,undefined)
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  enable_testing()
endif()

foreach(t scope_fanout row_filter spsc_queue channel_hub sbe_delivery websocket_sbe_sender authenticated_channel_hub aeron_stream_id aeron_role_dispatcher)
  add_executable(test_ch_${t} tests/test_${t}.cpp)
  target_link_libraries(test_ch_${t} PRIVATE lt_channels lt_channels_engine_src Threads::Threads)
  if(MSVC)
    target_compile_options(test_ch_${t} PRIVATE /W4)
  else()
    target_compile_options(test_ch_${t} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  add_test(NAME channels_${t} COMMAND test_ch_${t})
endforeach()

if(LT_BUILD_JWT_AUTH)
  find_package(OpenSSL REQUIRED COMPONENTS Crypto)
  find_package(nlohmann_json 3.2 REQUIRED)

  add_library(lt_jwt_auth STATIC jwt_hs256_verifier.cpp)
  target_link_libraries(lt_jwt_auth PUBLIC OpenSSL::Crypto nlohmann_json::nlohmann_json)
  target_include_directories(lt_jwt_auth PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  if(MSVC)
    target_compile_options(lt_jwt_auth PRIVATE /W4)
  else()
    target_compile_options(lt_jwt_auth PRIVATE -Wall -Wextra -Wpedantic)
  endif()

  add_executable(test_ch_jwt_hs256 tests/test_jwt_hs256.cpp)
  target_link_libraries(test_ch_jwt_hs256 PRIVATE lt_jwt_auth)
  if(MSVC)
    target_compile_options(test_ch_jwt_hs256 PRIVATE /W4)
  else()
    target_compile_options(test_ch_jwt_hs256 PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  add_test(NAME channels_jwt_hs256 COMMAND test_ch_jwt_hs256)
endif()
