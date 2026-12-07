cmake_minimum_required(VERSION 3.16)
project(jp LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(JP_BUILD_SHARED "Build libjp shared library" ON)
option(JP_BUILD_STATIC "Build libjp static library" ON)
option(JP_BUILD_CLI "Build jpvm CLI" ON)
option(JP_BUILD_TESTS "Build C API tests" ON)

set(JP_RUNTIME_SOURCES
    motor-c/jpvm.c
    motor-c/ast.c
    motor-c/parser.c
    motor-c/lexer.c
    motor-c/compilar.c
)

add_library(jp_runtime OBJECT ${JP_RUNTIME_SOURCES})
target_include_directories(jp_runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_definitions(jp_runtime PRIVATE JP_RUNTIME_LIB)
target_compile_options(jp_runtime PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(jp_runtime PUBLIC m dl)

if(JP_BUILD_SHARED)
    add_library(jp_shared SHARED $<TARGET_OBJECTS:jp_runtime>)
    target_include_directories(jp_shared PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(jp_shared PROPERTIES OUTPUT_NAME jp)
endif()

if(JP_BUILD_STATIC)
    add_library(jp_static STATIC $<TARGET_OBJECTS:jp_runtime>)
    target_include_directories(jp_static PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(jp_static PROPERTIES OUTPUT_NAME jp)
endif()

if(JP_BUILD_CLI)
    add_executable(jpvm motor-c/jpvm.c motor-c/ast.c motor-c/parser.c motor-c/lexer.c motor-c/compilar.c)
    target_include_directories(jpvm PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(jpvm PRIVATE m dl)
endif()

if(JP_BUILD_TESTS)
    add_executable(jpapi motor-c/jpapi_test.c motor-c/jpvm.c motor-c/ast.c motor-c/parser.c motor-c/lexer.c motor-c/compilar.c)
    target_include_directories(jpapi PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(jpapi PRIVATE JP_RUNTIME_LIB)
    target_link_libraries(jpapi PRIVATE m dl)
    add_test(NAME jpapi COMMAND jpapi)
endif()
