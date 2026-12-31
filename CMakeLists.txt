cmake_minimum_required(VERSION 3.14)

project(movecheck
    VERSION 0.1.0
    DESCRIPTION "Server-side movement and timing validation for multiplayer games"
    HOMEPAGE_URL "https://github.com/amandykovxd/movecheck"
    LANGUAGES C)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(MOVECHECK_TOP_LEVEL ON)
else()
    set(MOVECHECK_TOP_LEVEL OFF)
endif()

option(MOVECHECK_INSTALL "Install the library, headers and package metadata" ${MOVECHECK_TOP_LEVEL})
option(MOVECHECK_BUILD_TESTS "Build unit and property tests" ${MOVECHECK_TOP_LEVEL})
option(MOVECHECK_BUILD_TOOLS "Build the mcsim evaluation simulator" ${MOVECHECK_TOP_LEVEL})
option(MOVECHECK_BUILD_FUZZ "Build the libFuzzer target (clang only)" OFF)
option(MOVECHECK_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(MOVECHECK_WERROR "Treat warnings as errors" OFF)

include(GNUInstallDirs)
include(cmake/MovecheckWarnings.cmake)

add_library(movecheck
    src/common.c
    src/clock.c
    src/move.c
    src/rate.c)
add_library(movecheck::movecheck ALIAS movecheck)

target_include_directories(movecheck PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
set_target_properties(movecheck PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    WINDOWS_EXPORT_ALL_SYMBOLS ON)
movecheck_set_warnings(movecheck)
# Determinism: forbid fused multiply-add contraction so results do not
# depend on whether the target has FMA instructions.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(movecheck PRIVATE -ffp-contract=off)
endif()
# sqrt/isfinite: libm is a separate library on most non-Apple Unix systems.
if(UNIX AND NOT APPLE)
    target_link_libraries(movecheck PUBLIC m)
endif()

if(MOVECHECK_SANITIZE)
    if(MSVC)
        message(FATAL_ERROR "MOVECHECK_SANITIZE is only supported with GCC/Clang")
    endif()
    set(MOVECHECK_SAN_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_compile_options(${MOVECHECK_SAN_FLAGS})
    add_link_options(${MOVECHECK_SAN_FLAGS})
    target_compile_options(movecheck PRIVATE ${MOVECHECK_SAN_FLAGS})
    target_link_options(movecheck PUBLIC ${MOVECHECK_SAN_FLAGS})
endif()

if(MOVECHECK_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
if(MOVECHECK_BUILD_TOOLS)
    add_subdirectory(tools)
endif()
if(MOVECHECK_BUILD_FUZZ)
    add_subdirectory(fuzz)
endif()

if(MOVECHECK_INSTALL)
    include(CMakePackageConfigHelpers)
    set(movecheck_cmake_dir "${CMAKE_INSTALL_LIBDIR}/cmake/movecheck")
    install(TARGETS movecheck EXPORT movecheckTargets
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
    install(DIRECTORY include/ DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
        FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp")

    configure_package_config_file(cmake/movecheckConfig.cmake.in
        "${CMAKE_CURRENT_BINARY_DIR}/movecheckConfig.cmake"
        INSTALL_DESTINATION "${movecheck_cmake_dir}")
    if(PROJECT_VERSION_MAJOR EQUAL 0)
        set(movecheck_version_compat SameMinorVersion)
    else()
        set(movecheck_version_compat SameMajorVersion)
    endif()
    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/movecheckConfigVersion.cmake"
        VERSION "${PROJECT_VERSION}" COMPATIBILITY "${movecheck_version_compat}")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/movecheckConfig.cmake"
                  "${CMAKE_CURRENT_BINARY_DIR}/movecheckConfigVersion.cmake"
        DESTINATION "${movecheck_cmake_dir}")
    install(EXPORT movecheckTargets NAMESPACE movecheck::
        DESTINATION "${movecheck_cmake_dir}")

    # Derive the prefix from the installed .pc file, including multiarch libdirs.
    file(RELATIVE_PATH movecheck_pc_prefix "${CMAKE_INSTALL_FULL_LIBDIR}/pkgconfig"
        "${CMAKE_INSTALL_PREFIX}")
    file(RELATIVE_PATH movecheck_pc_libdir "${CMAKE_INSTALL_PREFIX}" "${CMAKE_INSTALL_FULL_LIBDIR}")
    file(RELATIVE_PATH movecheck_pc_incdir "${CMAKE_INSTALL_PREFIX}" "${CMAKE_INSTALL_FULL_INCLUDEDIR}")
    if(UNIX AND NOT APPLE)
        set(movecheck_pc_private "-lm")
    endif()
    configure_file(cmake/movecheck.pc.in movecheck.pc @ONLY)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/movecheck.pc"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
endif()
