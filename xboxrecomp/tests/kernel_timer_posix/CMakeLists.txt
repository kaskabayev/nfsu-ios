cmake_minimum_required(VERSION 3.20)
project(kernel_timer_posix_test C)
# POSIX only: the timer thread needs a loaded image (see test_main.c), and
# xbox_MemoryLayoutInit is exercised on POSIX by memory_layout_posix.
if(WIN32)
    message(FATAL_ERROR "This regression covers the POSIX timer path")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_timer_posix_test test_main.c)
target_include_directories(kernel_timer_posix_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_timer_posix_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_timer_posix_test
         COMMAND kernel_timer_posix_test
                 ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
# A lost wakeup shows as a wait timeout; if the wait itself hangs, this fails it.
set_tests_properties(kernel_timer_posix_test PROPERTIES TIMEOUT 300)
