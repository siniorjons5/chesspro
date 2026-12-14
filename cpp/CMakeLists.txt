cmake_minimum_required(VERSION 3.22.1)
project(stockfish_jni LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(SF_DIR "${CMAKE_CURRENT_SOURCE_DIR}/stockfish")

# Official Stockfish 17 (tag sf_17) C++ sources (excluding standalone CLI main.cpp)
set(STOCKFISH_SOURCES
    ${SF_DIR}/benchmark.cpp
    ${SF_DIR}/bitboard.cpp
    ${SF_DIR}/engine.cpp
    ${SF_DIR}/evaluate.cpp
    ${SF_DIR}/memory.cpp
    ${SF_DIR}/misc.cpp
    ${SF_DIR}/movegen.cpp
    ${SF_DIR}/movepick.cpp
    ${SF_DIR}/position.cpp
    ${SF_DIR}/score.cpp
    ${SF_DIR}/search.cpp
    ${SF_DIR}/thread.cpp
    ${SF_DIR}/timeman.cpp
    ${SF_DIR}/tt.cpp
    ${SF_DIR}/tune.cpp
    ${SF_DIR}/uci.cpp
    ${SF_DIR}/ucioption.cpp
    ${SF_DIR}/syzygy/tbprobe.cpp
    ${SF_DIR}/nnue/nnue_misc.cpp
    ${SF_DIR}/nnue/network.cpp
    ${SF_DIR}/nnue/features/half_ka_v2_hm.cpp
)

add_library(stockfish_jni SHARED
    stockfish_jni.cpp
    ${STOCKFISH_SOURCES}
)

target_include_directories(stockfish_jni PRIVATE
    ${SF_DIR}
    ${SF_DIR}/nnue
    ${SF_DIR}/syzygy
)

# Common official Stockfish 17 flags for Android NDK
# NNUE networks are bundled once in assets/nnue/ and verified/loaded via EvalFile/EvalFileSmall
target_compile_definitions(stockfish_jni PRIVATE
    NDEBUG
    USE_PTHREADS
    NNUE_EMBEDDING_OFF
)

target_compile_options(stockfish_jni PRIVATE
    -O3
    -funroll-loops
    -fvisibility=hidden
    -Wno-unused-command-line-argument
)

# Target-specific SIMD & bit-width flags aligned with official Stockfish 17 Makefile
if(ANDROID_ABI STREQUAL "arm64-v8a")
    target_compile_definitions(stockfish_jni PRIVATE
        IS_64BIT
        USE_POPCNT
        USE_NEON=8
    )
elseif(ANDROID_ABI STREQUAL "armeabi-v7a")
    target_compile_definitions(stockfish_jni PRIVATE
        USE_POPCNT
        USE_NEON=7
    )
    target_compile_options(stockfish_jni PRIVATE
        -mfpu=neon
    )
elseif(ANDROID_ABI STREQUAL "x86_64")
    target_compile_definitions(stockfish_jni PRIVATE
        IS_64BIT
        USE_POPCNT
        USE_SSE2
        USE_SSSE3
        USE_SSE41
    )
    target_compile_options(stockfish_jni PRIVATE
        -msse4.1
        -mpopcnt
    )
endif()

target_link_options(stockfish_jni PRIVATE
    "-Wl,-z,max-page-size=16384"
)

find_library(log-lib log)

target_link_libraries(stockfish_jni
    ${log-lib}
)
