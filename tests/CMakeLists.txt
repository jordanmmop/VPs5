include(GoogleTest)

set(PS5V_TEST_LIBS ps5v_storage ps5v_graphics_base ps5v_input ps5v_profile ps5v_loader ps5v_x86 GTest::gtest_main)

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
    unit/HardwareProfileTest.cpp
    unit/ElfLoaderTest.cpp
    unit/X86DisassemblerTest.cpp
    unit/X86InterpreterTest.cpp
    unit/X86SystemTest.cpp
    unit/GpuTestSupport.h
    unit/GpuTest.cpp
    unit/ShaderTest.cpp
    unit/RdnaTest.cpp
    unit/RdnaComputeTest.cpp
    unit/RdnaGraphicsTest.cpp
    unit/Rdna3dTest.cpp
    unit/RdnaSampleTest.cpp
    unit/RdnaMipTest.cpp
    unit/RdnaMipSupport.h
    unit/RdnaDerivTest.cpp)
target_include_directories(ps5v_unit_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/unit)
target_link_libraries(ps5v_unit_tests PRIVATE ${PS5V_TEST_LIBS})
target_compile_definitions(ps5v_unit_tests PRIVATE PS5V_X86_DIR="${CMAKE_CURRENT_SOURCE_DIR}/x86"
    PS5V_RDNA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/rdna")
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
    # ELF64 / x86-64 analysis (nothing is executed).
    add_test(NAME cli.elf_load_pie
             COMMAND ps5v-cli elf ${CMAKE_CURRENT_SOURCE_DIR}/x86/bin/relocations-pie.elf --load)
    set_tests_properties(cli.elf_load_pie PROPERTIES
        PASS_REGULAR_EXPRESSION "entree 0x800001330, 6 relocation\\(s\\) appliquee\\(s\\), 1 page\\(s\\) RELRO")
    add_test(NAME cli.elf_refuses_non_elf COMMAND ps5v-cli elf ${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt)
    set_tests_properties(cli.elf_refuses_non_elf PROPERTIES WILL_FAIL TRUE)
    add_test(NAME cli.x86dis_static COMMAND ps5v-cli x86dis ${CMAKE_CURRENT_SOURCE_DIR}/x86/bin/hello-static.elf)
    set_tests_properties(cli.x86dis_static PROPERTIES
        PASS_REGULAR_EXPRESSION "=> +201150: 55 +push rbp.*0 octet\\(s\\) non decodable")
    # x86-64 interpreter (and, with --compare, native execution as the reference).
    add_test(NAME cli.x86run_relocations COMMAND ps5v-cli x86run ${CMAKE_CURRENT_SOURCE_DIR}/x86/bin/relocations-pie.elf)
    set_tests_properties(cli.x86run_relocations PROPERTIES
        PASS_REGULAR_EXPRESSION "carre \\(7\\) = 49.*double \\(7\\) = 14.*plus un \\(7\\) = 8.*code de sortie : 71")
    add_test(NAME cli.x86run_fault_is_reported COMMAND ps5v-cli x86run ${CMAKE_CURRENT_SOURCE_DIR}/x86/bin/fault-static.elf)
    set_tests_properties(cli.x86run_fault_is_reported PROPERTIES WILL_FAIL TRUE)
    add_test(NAME cli.x86run_compare COMMAND ps5v-cli x86run ${CMAKE_CURRENT_SOURCE_DIR}/x86/bin/simd-static.elf --compare)
    set_tests_properties(cli.x86run_compare PROPERTIES PASS_REGULAR_EXPRESSION "IDENTIQUES")
    # x86-64 system layer (v0.5): threads on several cores, deadlock detection.
    add_test(NAME cli.x86run_threads_4_cores
             COMMAND ps5v-cli x86run ${CMAKE_CURRENT_SOURCE_DIR}/x86/bin/threads-pie.elf --cores 4 --quantum 500)
    set_tests_properties(cli.x86run_threads_4_cores PROPERTIES
        PASS_REGULAR_EXPRESSION "compteur atomique : 160000.*compteur sous mutex : 40000.*4 coeur\\(s\\) en parallele")
    add_test(NAME cli.x86run_deadlock_is_reported COMMAND ps5v-cli x86run ${CMAKE_CURRENT_SOURCE_DIR}/x86/bin/deadlock-static.elf)
    set_tests_properties(cli.x86run_deadlock_is_reported PROPERTIES PASS_REGULAR_EXPRESSION "interblocage")
    set_tests_properties(cli.version cli.run_hello cli.run_fault_reports_error cli.asm_roundtrip
                         cli.probe_rejects_unknown cli.elf_load_pie cli.elf_refuses_non_elf cli.x86dis_static
                         cli.x86run_relocations cli.x86run_fault_is_reported cli.x86run_compare
                         cli.x86run_threads_4_cores cli.x86run_deadlock_is_reported
                         PROPERTIES LABELS cli)
endif()
