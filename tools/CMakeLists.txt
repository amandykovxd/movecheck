add_executable(mcsim mcsim.c)
target_link_libraries(mcsim PRIVATE movecheck::movecheck)
target_include_directories(mcsim PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
movecheck_set_warnings(mcsim)
if(MSVC)
    target_compile_definitions(mcsim PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

if(MOVECHECK_BUILD_TESTS)
    # Smoke run: small and short, so it also runs under the sanitizers.
    add_test(NAME mcsim_smoke COMMAND mcsim --sessions 4 --cheaters 2 --duration 45)
endif()
