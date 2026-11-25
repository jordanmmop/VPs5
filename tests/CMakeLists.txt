include(GoogleTest)

set(PS5V_TEST_LIBS ps5v_storage ps5v_graphics_base ps5v_input ps5v_profile GTest::gtest_main)

# --- Unit tests: one component at a time ---------------------------------------------
add_executable(ps5v_unit_tests
    unit/TestHelpers.h
    unit/LoggerTest.cpp
    unit/ConfigTest.cpp
    unit/GuestMemoryTest.cpp
    unit/SchedulerTest.cpp
    unit/InterruptControllerTest.cpp
    unit/CpuTest.cpp
    unit/AssemblerTest.cpp
    unit/ProgramImageTest.cpp
    unit/CompatibilityTest.cpp
    unit/HostAndGraphicsTest.cpp
    unit/GamepadTest.cpp
    unit/HostTest.cpp
    unit/HardwareProfileTest.cpp)
target_include_directories(ps5v_unit_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/unit)
target_link_libraries(ps5v_unit_tests PRIVATE ${PS5V_TEST_LIBS})
ps5v_set_warnings(ps5v_unit_tests)
gtest_discover_tests(ps5v_unit_tests DISCOVERY_MODE PRE_TEST PROPERTIES LABELS unit)

# --- Integration tests: full machine, threaded execution, program library -------------
add_executable(ps5v_integration_tests
    integration/MachineTest.cpp
    integration/ExecutionControllerTest.cpp
    integration/ProgramLibraryTest.cpp
    integration/SmpTest.cpp)
target_include_directories(ps5v_integration_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/unit)
target_link_libraries(ps5v_integration_tests PRIVATE ${PS5V_TEST_LIBS})
target_compile_definitions(ps5v_integration_tests PRIVATE
    PS5V_HOMEBREW_DIR="${CMAKE_CURRENT_SOURCE_DIR}/homebrew")
ps5v_set_warnings(ps5v_integration_tests)
gtest_discover_tests(ps5v_integration_tests DISCOVERY_MODE PRE_TEST PROPERTIES LABELS integration)

# --- Homebrew tests: every tests/homebrew/*.pvxasm against its @expect annotations -----
add_executable(ps5v_homebrew_tests homebrew/HomebrewTest.cpp)
target_link_libraries(ps5v_homebrew_tests PRIVATE ${PS5V_TEST_LIBS})
target_compile_definitions(ps5v_homebrew_tests PRIVATE
    PS5V_HOMEBREW_DIR="${CMAKE_CURRENT_SOURCE_DIR}/homebrew")
ps5v_set_warnings(ps5v_homebrew_tests)
gtest_discover_tests(ps5v_homebrew_tests DISCOVERY_MODE PRE_TEST PROPERTIES LABELS homebrew)

# --- CLI smoke tests (end-to-end through the real executable) --------------------------
if(PS5V_BUILD_CLI)
    add_test(NAME cli.version COMMAND ps5v-cli version)
    add_test(NAME cli.run_hello COMMAND ps5v-cli run ${CMAKE_CURRENT_SOURCE_DIR}/homebrew/hello.pvxasm)
    set_tests_properties(cli.run_hello PROPERTIES PASS_REGULAR_EXPRESSION "Bonjour depuis PVX-1 !")
    # A fault must be reported with exit code 3 (WILL_FAIL inverts the non-zero exit status).
    add_test(NAME cli.run_fault_reports_error
             COMMAND ps5v-cli run ${CMAKE_CURRENT_SOURCE_DIR}/homebrew/null_pointer_fault.pvxasm --quiet)
    set_tests_properties(cli.run_fault_reports_error PROPERTIES WILL_FAIL TRUE)
    add_test(NAME cli.asm_roundtrip
             COMMAND ${CMAKE_COMMAND}
                 -DCLI=$<TARGET_FILE:ps5v-cli>
                 -DSRC=${CMAKE_CURRENT_SOURCE_DIR}/homebrew/fibonacci.pvxasm
                 -DOUT=${CMAKE_CURRENT_BINARY_DIR}/fibonacci.pvx
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/integration/cli_asm_roundtrip.cmake)
    add_test(NAME cli.probe_rejects_unknown
             COMMAND ps5v-cli probe ${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt)
    set_tests_properties(cli.probe_rejects_unknown PROPERTIES WILL_FAIL TRUE)
    set_tests_properties(cli.version cli.run_hello cli.run_fault_reports_error cli.asm_roundtrip
                         cli.probe_rejects_unknown PROPERTIES LABELS cli)
endif()
