cmake_minimum_required(VERSION 3.10)
project(FILEEdo VERSION 1.0.0 LANGUAGES CXX)

option(FILEEDO_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
find_package(ZLIB REQUIRED)

add_definitions(-D_FILE_OFFSET_BITS=64)
if(FILEEDO_ENABLE_SANITIZERS)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/app)
else()
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/app)
endif()

set(CORE_SOURCES
    src/carver.cpp
    src/searcher.cpp
    src/formats.cpp
    src/io.cpp
    src/report.cpp
    src/disk_io.cpp
    src/volume.cpp
    src/fat32_reader.cpp
    src/exfat_reader.cpp
    src/candidate_reader.cpp
    src/work_budget.cpp
    src/zip_carver.cpp
    src/zip_classifier.cpp
    src/zip_reassembler.cpp
)   

add_library(FILEEdoCore STATIC ${CORE_SOURCES})
target_link_libraries(FILEEdoCore PUBLIC ZLIB::ZLIB)
add_executable(FILEEdo src/main.cpp)
target_link_libraries(FILEEdo PRIVATE FILEEdoCore)

target_include_directories(FILEEdoCore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(FILEEdoCore PUBLIC -Wall -Wextra -Wpedantic)
if(FILEEDO_ENABLE_SANITIZERS AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(FILEEdoCore PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_libraries(FILEEdoCore PUBLIC -fsanitize=address,undefined)
endif()

include(CTest)
if(BUILD_TESTING)
    find_program(PYTHON_EXECUTABLE python3 REQUIRED)
    add_executable(FILEEdoTests test/tests.cpp)
    target_link_libraries(FILEEdoTests PRIVATE FILEEdoCore)
    add_executable(FILEEdoP0Tests test/p0_tests.cpp)
    target_link_libraries(FILEEdoP0Tests PRIVATE FILEEdoCore)
    add_executable(FILEEdoP1Tests test/p1_tests.cpp)
    target_link_libraries(FILEEdoP1Tests PRIVATE FILEEdoCore)
    add_executable(FILEEdoP2Tests test/p2_tests.cpp)
    target_link_libraries(FILEEdoP2Tests PRIVATE FILEEdoCore)
    add_executable(FILEEdoP3Tests test/p3_tests.cpp)
    target_link_libraries(FILEEdoP3Tests PRIVATE FILEEdoCore)
    add_executable(FILEEdoP4Tests test/p4_tests.cpp)
    target_link_libraries(FILEEdoP4Tests PRIVATE FILEEdoCore)
    add_executable(FILEEdoP5Tests test/p5_tests.cpp)
    target_link_libraries(FILEEdoP5Tests PRIVATE FILEEdoCore)
    add_test(NAME unit COMMAND FILEEdoTests)
    add_test(NAME p0_unit COMMAND FILEEdoP0Tests)
    add_test(NAME p1_unit COMMAND FILEEdoP1Tests)
    add_test(NAME p2_unit COMMAND FILEEdoP2Tests)
    add_test(NAME p3_unit COMMAND FILEEdoP3Tests)
    add_test(NAME p4_unit COMMAND FILEEdoP4Tests)
    add_test(NAME p5_unit COMMAND FILEEdoP5Tests)
    add_test(NAME p0_integration COMMAND ${PYTHON_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/test/p0_integration.py $<TARGET_FILE:FILEEdo>)
    add_test(NAME p1_integration COMMAND ${PYTHON_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/test/p1_integration.py $<TARGET_FILE:FILEEdo>)
    set_tests_properties(p1_integration PROPERTIES ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
    add_test(NAME p2_integration COMMAND ${PYTHON_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/test/p2_integration.py $<TARGET_FILE:FILEEdo>)
    set_tests_properties(p2_integration PROPERTIES ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
    add_test(NAME p3_integration COMMAND ${PYTHON_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/test/p3_integration.py $<TARGET_FILE:FILEEdo>)
    set_tests_properties(p3_integration PROPERTIES ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
    add_test(NAME p4_integration COMMAND ${PYTHON_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/test/p4_integration.py $<TARGET_FILE:FILEEdo>)
    set_tests_properties(p4_integration PROPERTIES ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
    add_test(NAME p5_integration COMMAND ${PYTHON_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/test/p5_integration.py $<TARGET_FILE:FILEEdo>)
    set_tests_properties(p5_integration PROPERTIES ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
    add_test(NAME integration
        COMMAND ${CMAKE_COMMAND}
            -DPROGRAM=$<TARGET_FILE:FILEEdo>
            -DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/integration
            -DPYTHON=${PYTHON_EXECUTABLE}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/test/integration.cmake)
endif()
