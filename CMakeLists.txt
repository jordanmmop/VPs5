cmake_minimum_required(VERSION 3.21)

project(PS5Virtual
    VERSION 0.12.0
    DESCRIPTION "Environnement d'emulation experimental (PS5 Virtual)"
    LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(PS5V_BUILD_GUI          "Construire l'interface graphique Qt 6"                ON)
option(PS5V_BUILD_CLI          "Construire l'outil en ligne de commande ps5v-cli"      ON)
option(PS5V_BUILD_TESTS        "Construire les tests GoogleTest"                      ON)
option(PS5V_WITH_VULKAN        "Activer la sonde et le moteur de rendu Vulkan"        ON)
option(PS5V_WITH_SDL3          "Activer la gestion des manettes via SDL3"             ON)
option(PS5V_FETCH_DEPS         "Telecharger les dependances manquantes (FetchContent)" ON)
option(PS5V_WARNINGS_AS_ERRORS "Traiter les avertissements comme des erreurs"        OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Type de build" FORCE)
endif()

# All executables land in <build>/bin (<build>/bin/<Config> with Visual Studio).
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
include(CompilerWarnings)
include(Dependencies)

# Build metadata exposed to the code (About page, sysinfo).
configure_file(src/core/BuildInfo.h.in ${CMAKE_BINARY_DIR}/generated/ps5v/BuildInfo.h @ONLY)

# The GUI library and ps5v-cli use <exe dir>/homebrew as their default program
# directory: copy the test/demo programs next to each executable after it is
# built (works with single- and multi-config generators such as Visual Studio).
# The x86-64 test programs (tests/x86/bin, built by scripts/build-x86-tests.sh)
# go to <exe dir>/x86-tests for the analysis page and ps5v-cli elf/x86dis.
file(GLOB PS5V_HOMEBREW_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/homebrew/*.pvxasm)
file(GLOB PS5V_X86_TEST_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/x86/bin/*.elf)
function(ps5v_copy_homebrew target)
    # A separate always-run target (copy_if_different is cheap) so that edited
    # programs are refreshed even when the executable itself is up to date.
    add_custom_target(${target}_homebrew ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target}>/homebrew"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PS5V_HOMEBREW_FILES} "$<TARGET_FILE_DIR:${target}>/homebrew"
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target}>/x86-tests"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PS5V_X86_TEST_FILES} "$<TARGET_FILE_DIR:${target}>/x86-tests"
        COMMENT "Copie des programmes homebrew a cote de ${target}"
        VERBATIM)
    add_dependencies(${target}_homebrew ${target})
endfunction()

add_subdirectory(src)

if(PS5V_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

message(STATUS "PS5 Virtual ${PROJECT_VERSION}")
message(STATUS "  GUI Qt 6        : ${PS5V_BUILD_GUI}")
message(STATUS "  CLI             : ${PS5V_BUILD_CLI}")
message(STATUS "  Tests           : ${PS5V_BUILD_TESTS}")
message(STATUS "  Vulkan          : ${PS5V_HAS_VULKAN}")
message(STATUS "  SDL3 (manettes) : ${PS5V_HAS_SDL3}")
