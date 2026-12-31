function(movecheck_add_test name)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE movecheck::movecheck)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/tools)
    movecheck_set_warnings(${name})
    if(MSVC)
        target_compile_definitions(${name} PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
    add_test(NAME ${name} COMMAND ${name})
endfunction()

movecheck_add_test(test_clock test_clock.c)
movecheck_add_test(test_move test_move.c)
movecheck_add_test(test_rate test_rate.c)
movecheck_add_test(test_snapshot test_snapshot.c)

# Every regular CI build generates the standalone artifact from the same
# sources, then compiles it in two C99 translation units without the library
# target or its include directory. The second unit defines the implementation.
set(single_header "${CMAKE_CURRENT_BINARY_DIR}/movecheck_single.h")
file(GLOB single_sources CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/src/*.c")
add_custom_command(OUTPUT "${single_header}"
    COMMAND "${CMAKE_COMMAND}" "-DOUTPUT=${single_header}" -P "${PROJECT_SOURCE_DIR}/cmake/Amalgamate.cmake"
    DEPENDS "${PROJECT_SOURCE_DIR}/cmake/Amalgamate.cmake"
            "${PROJECT_SOURCE_DIR}/include/movecheck/movecheck.h"
            "${PROJECT_SOURCE_DIR}/src/mc_internal.h"
            "${PROJECT_SOURCE_DIR}/LICENSE"
            ${single_sources}
    VERBATIM)
add_executable(test_single_header test_single_header.c test_single_header_impl.c "${single_header}")
target_include_directories(test_single_header PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
set_target_properties(test_single_header PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
movecheck_set_warnings(test_single_header)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_single_header PRIVATE -ffp-contract=off)
endif()
if(UNIX AND NOT APPLE)
    target_link_libraries(test_single_header PRIVATE m)
endif()
add_test(NAME test_single_header COMMAND test_single_header)


# Fuzz targets driven by a seeded random generator; run on every compiler.
function(movecheck_add_fuzz_smoke name source)
    add_executable(${name} ${PROJECT_SOURCE_DIR}/fuzz/${source} ${PROJECT_SOURCE_DIR}/fuzz/standalone.c)
    target_link_libraries(${name} PRIVATE movecheck::movecheck)
    target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/tools)
    movecheck_set_warnings(${name})
    if(MSVC)
        target_compile_definitions(${name} PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
    add_test(NAME ${name} COMMAND ${name} 20000 1)
endfunction()
movecheck_add_fuzz_smoke(fuzz_smoke fuzz_update.c)
movecheck_add_fuzz_smoke(fuzz_deserialize_smoke fuzz_deserialize.c)

movecheck_add_test(test_determinism test_determinism.c)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_determinism PRIVATE -ffp-contract=off)
endif()
