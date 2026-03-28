cmake_minimum_required(VERSION 3.20)
project(lob_engine LANGUAGES CXX)

# ─── C++20 ────────────────────────────────────────────────────────────────
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ─── Build type defaults ──────────────────────────────────────────────────
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# ─── Compiler flags ───────────────────────────────────────────────────────
# Aggressive optimisation for Release — this is what HFT code uses
set(COMMON_FLAGS "-Wall -Wextra -Wpedantic -Wshadow -Wconversion")

set(CMAKE_CXX_FLAGS_RELEASE
    "-O3 -march=native -mtune=native -DNDEBUG \
     -fomit-frame-pointer -funroll-loops \
     -fno-exceptions -fno-rtti")          # Disable for minimal runtime overhead

set(CMAKE_CXX_FLAGS_DEBUG
    "-O0 -g -fsanitize=address,undefined -fno-omit-frame-pointer")

# ─── Header-only library target ───────────────────────────────────────────
add_library(lob_headers INTERFACE)
target_include_directories(lob_headers INTERFACE ${CMAKE_SOURCE_DIR}/include)

# ─── Main simulation executable ───────────────────────────────────────────
add_executable(lob_sim src/main.cpp)
target_link_libraries(lob_sim PRIVATE lob_headers)
target_compile_options(lob_sim PRIVATE ${COMMON_FLAGS})

# ─── Benchmark executable ─────────────────────────────────────────────────
add_executable(lob_bench benchmark/benchmark.cpp)
target_link_libraries(lob_bench PRIVATE lob_headers)
target_compile_options(lob_bench PRIVATE ${COMMON_FLAGS})

# Link pthreads (needed for std::thread)
find_package(Threads REQUIRED)
target_link_libraries(lob_sim   PRIVATE Threads::Threads)
target_link_libraries(lob_bench PRIVATE Threads::Threads)

# ─── Google Test ──────────────────────────────────────────────────────────
include(FetchContent)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.14.0
)
# Prevent GTest from overriding our compiler/linker settings
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

enable_testing()

add_executable(lob_tests tests/test_orderbook.cpp)
target_link_libraries(lob_tests
    PRIVATE
        lob_headers
        GTest::gtest_main
        Threads::Threads
)
target_compile_options(lob_tests PRIVATE ${COMMON_FLAGS})

include(GoogleTest)
gtest_discover_tests(lob_tests)

# ─── Summary ──────────────────────────────────────────────────────────────
message(STATUS "")
message(STATUS "  ┌─ LOB Engine Build Configuration")
message(STATUS "  │  Build type   : ${CMAKE_BUILD_TYPE}")
message(STATUS "  │  C++ standard : ${CMAKE_CXX_STANDARD}")
message(STATUS "  │  Compiler     : ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "  └─ Install dir  : ${CMAKE_INSTALL_PREFIX}")
message(STATUS "")
