cmake_minimum_required(VERSION 3.25)
project(heapwhy VERSION 0.1.0 LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(HEAPWHY_SANITIZE "Build the analyzer with ASan and UBSan" OFF)
option(HEAPWHY_TESTS "Build the tests" ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(ELFUTILS REQUIRED IMPORTED_TARGET libdw>=0.189 libelf)

# The preload runtime: plain C, no C++ runtime, nothing exported by accident.
add_library(heapwhy_rt SHARED runtime/heapwhy_rt.c)
target_compile_options(heapwhy_rt PRIVATE -O2 -Wall -Wextra -fvisibility=hidden
                       -fno-builtin -fno-stack-protector)
target_link_libraries(heapwhy_rt PRIVATE ${CMAKE_DL_LIBS})

add_library(heapwhy_core STATIC
  src/core_file.cpp
  src/debug_info.cpp
  src/graph.cpp
  src/heap_walker.cpp
  src/names.cpp
  src/report.cpp
  src/snapshot.cpp
  src/summary.cpp
  src/typing.cpp)
target_include_directories(heapwhy_core PUBLIC src)
target_compile_options(heapwhy_core PUBLIC -Wall -Wextra)
target_link_libraries(heapwhy_core PUBLIC PkgConfig::ELFUTILS)
if(HEAPWHY_SANITIZE)
  target_compile_options(heapwhy_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(heapwhy_core PUBLIC -fsanitize=address,undefined)
endif()

add_executable(heapwhy src/main.cpp)
target_link_libraries(heapwhy PRIVATE heapwhy_core)

install(TARGETS heapwhy heapwhy_rt)

if(HEAPWHY_TESTS)
  enable_testing()
  add_executable(unit_tests tests/unit/unit_tests.cpp)
  target_link_libraries(unit_tests PRIVATE heapwhy_core)
  add_test(NAME unit COMMAND unit_tests)

  add_executable(runtime_test tests/runtime/runtime_test.cpp)
  target_compile_options(runtime_test PRIVATE -Wall -Wextra -fno-builtin)
  find_package(Threads REQUIRED)
  target_link_libraries(runtime_test PRIVATE Threads::Threads)
  add_test(NAME runtime COMMAND runtime_test)
  set_tests_properties(runtime PROPERTIES ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:heapwhy_rt>")

  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND)
    add_test(NAME e2e COMMAND Python3::Interpreter ${CMAKE_SOURCE_DIR}/tests/e2e/check.py
             --heapwhy $<TARGET_FILE:heapwhy> --plain --keep ${CMAKE_BINARY_DIR}/e2e)
    set_tests_properties(e2e PROPERTIES TIMEOUT 300)
  endif()
endif()
