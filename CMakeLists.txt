cmake_minimum_required(VERSION 3.16)
project(simd_eso2csv LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT WIN32)
  message(FATAL_ERROR "simd_eso2csv currently uses the Win32 file-mapping API and builds on Windows only")
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Threads REQUIRED)

add_executable(simd_eso2csv src/simd_eso2csv.cpp)
target_link_libraries(simd_eso2csv PRIVATE Threads::Threads)

if(MSVC)
  target_compile_options(simd_eso2csv PRIVATE /arch:AVX2 /EHsc $<$<CONFIG:Release>:/O2 /Oi /GL>)
  target_link_options(simd_eso2csv PRIVATE $<$<CONFIG:Release>:/LTCG>)
else()
  target_compile_options(simd_eso2csv PRIVATE -mavx2 -mbmi -O3)
endif()
