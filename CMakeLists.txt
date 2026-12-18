cmake_minimum_required(VERSION 3.20)
project(hwrm_big LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_package(ZLIB REQUIRED)

add_library(hwrm_big_lib STATIC src/BigArchive.cpp src/VFS.cpp)
target_include_directories(hwrm_big_lib PUBLIC include)
target_link_libraries(hwrm_big_lib PUBLIC ZLIB::ZLIB)

add_executable(hwrm_big src/main.cpp)
target_link_libraries(hwrm_big PRIVATE hwrm_big_lib)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(hwrm_big_lib PRIVATE -Wall -Wextra -Werror)
    target_compile_options(hwrm_big PRIVATE -Wall -Wextra -Werror)
endif()

include(CTest)
find_package(Python3 COMPONENTS Interpreter QUIET)
if(BUILD_TESTING AND Python3_Interpreter_FOUND)
    add_test(NAME test_hwrm_big
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_hwrm_big.py $<TARGET_FILE:hwrm_big>)
    set_tests_properties(test_hwrm_big PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
endif()

install(TARGETS hwrm_big RUNTIME DESTINATION bin)
