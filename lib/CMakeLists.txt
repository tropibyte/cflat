cmake_minimum_required(VERSION 3.13)
project(cflat C CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
find_package(Threads REQUIRED)

# The library. Add -DBUILD_SHARED_LIBS=ON for a DLL or .so.
add_library(cflat src/base.cpp src/syntax.cpp src/tree.cpp src/check.cpp src/files.cpp src/codegen.cpp src/vm.cpp
            src/api.cpp src/clib.cpp)
target_include_directories(cflat PUBLIC include)
set_target_properties(cflat PROPERTIES CXX_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
if(BUILD_SHARED_LIBS)
  target_compile_definitions(cflat PUBLIC CFLAT_SHARED)
endif()
if(MSVC)
  target_compile_options(cflat PRIVATE /W3 /utf-8 /EHsc)
  add_compile_options(/utf-8)
else()
  target_compile_options(cflat PRIVATE -Wall -Wextra)
  # The machine reads its slots as whichever type they hold, and a*b+c is rounded twice (SPEC E-1)
  set_source_files_properties(src/vm.cpp PROPERTIES COMPILE_OPTIONS "-fno-strict-aliasing;-ffp-contract=off")
endif()

add_executable(cbi src/cbi.cpp)
target_link_libraries(cbi PRIVATE cflat Threads::Threads)

add_executable(cards examples/cards.cpp)
target_link_libraries(cards PRIVATE cflat)

# Tests of the C interface: ctest, or run cflat_host_test
add_executable(cflat_host_test tests/host.c)
target_link_libraries(cflat_host_test PRIVATE cflat)
set_target_properties(cflat_host_test PROPERTIES LINKER_LANGUAGE CXX)
enable_testing()
add_test(NAME host COMMAND cflat_host_test)

if(MINGW)
  foreach(t cbi cards cflat_host_test)
    target_link_options(${t} PRIVATE -static)
  endforeach()
endif()
