cmake_minimum_required(VERSION 3.20)
project(kernel_savegame_posix_test C)
# The savegame file path on a POSIX host. kernel_object_paths covers the same
# calls on Windows, where the host is NTFS and GetFinalPathNameByHandleW does
# the work; this is kernel_file.c's own POSIX branch.
if(WIN32)
    message(FATAL_ERROR "This regression covers the POSIX file path")
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_savegame_posix_test test_main.c)
target_include_directories(kernel_savegame_posix_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_savegame_posix_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_savegame_posix_test COMMAND kernel_savegame_posix_test)
