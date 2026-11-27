# Third-party dependencies.
#
# Policy: use an installed package when CMake can find it, otherwise download a
# pinned version with FetchContent (unless PS5V_FETCH_DEPS=OFF). Every pinned
# version is listed in docs/dependencies.md.
include(FetchContent)

set(PS5V_HAS_VULKAN OFF)
set(PS5V_HAS_SDL3 OFF)

# ---------------------------------------------------------------------------
# Vulkan headers (header-only). The Vulkan *loader* is not linked: it ships
# with the GPU driver (vulkan-1.dll / libvulkan.so.1) and is loaded at runtime,
# so the Vulkan SDK is NOT required to build PS5 Virtual.
# ---------------------------------------------------------------------------
if(PS5V_WITH_VULKAN)
    find_package(Vulkan QUIET)
    if(TARGET Vulkan::Headers)
        message(STATUS "Vulkan headers: systeme (${Vulkan_INCLUDE_DIRS})")
        set(PS5V_HAS_VULKAN ON)
    elseif(PS5V_FETCH_DEPS)
        message(STATUS "Vulkan headers: telechargement Vulkan-Headers v1.4.335")
        FetchContent_Declare(vulkan_headers
            GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
            GIT_TAG        v1.4.335
            GIT_SHALLOW    TRUE)
        FetchContent_MakeAvailable(vulkan_headers)
        # Third-party headers: no project warnings on them (their macros use C casts).
        get_target_property(_vkinc Vulkan-Headers INTERFACE_INCLUDE_DIRECTORIES)
        set_target_properties(Vulkan-Headers PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_vkinc}")
        set(PS5V_HAS_VULKAN ON)
    else()
        message(WARNING "Vulkan headers introuvables : le rendu Vulkan est desactive.")
    endif()
endif()

# ---------------------------------------------------------------------------
# SDL3 (gamepads only: Xbox, DualSense, ...). Built statically when fetched.
# ---------------------------------------------------------------------------
if(PS5V_WITH_SDL3)
    find_package(SDL3 CONFIG QUIET)
    if(TARGET SDL3::SDL3)
        message(STATUS "SDL3: systeme (${SDL3_VERSION})")
        set(PS5V_HAS_SDL3 ON)
    elseif(PS5V_FETCH_DEPS)
        message(STATUS "SDL3: telechargement SDL 3.4.18")
        set(SDL_SHARED OFF CACHE BOOL "" FORCE)
        set(SDL_STATIC ON CACHE BOOL "" FORCE)
        set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
        set(SDL_TESTS OFF CACHE BOOL "" FORCE)
        set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
        # Only the joystick/gamepad path is used: skip unrelated subsystems.
        set(SDL_AUDIO OFF CACHE BOOL "" FORCE)
        set(SDL_RENDER OFF CACHE BOOL "" FORCE)
        set(SDL_GPU OFF CACHE BOOL "" FORCE)
        set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
        if(NOT WIN32)
            # Gamepads do not need SDL's video subsystem on Linux/macOS (evdev/HIDAPI);
            # disabling it avoids requiring the X11/Wayland development packages.
            # On Windows video stays enabled for the joystick helper window.
            set(SDL_VIDEO OFF CACHE BOOL "" FORCE)
            set(SDL_UNIX_CONSOLE_BUILD ON CACHE BOOL "" FORCE)
        endif()
        FetchContent_Declare(sdl3
            URL      https://github.com/libsdl-org/SDL/releases/download/release-3.4.18/SDL3-3.4.18.tar.gz
            URL_HASH SHA256=9c75cf16330322c217dedd2e0609f1124f1b54b8633e763467b4684d0f4334a3
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
        FetchContent_MakeAvailable(sdl3)
        set(PS5V_HAS_SDL3 ON)
    else()
        message(WARNING "SDL3 introuvable : seules les entrees clavier seront disponibles.")
    endif()
endif()

# ---------------------------------------------------------------------------
# Zydis (x86-64 instruction decoder, MIT). Decoder, formatter and encoder (JIT).
# ---------------------------------------------------------------------------
set(PS5V_HAS_ZYDIS OFF)
find_package(Zydis CONFIG QUIET)
if(TARGET Zydis::Zydis)
    add_library(ps5v_zydis INTERFACE)
    target_link_libraries(ps5v_zydis INTERFACE Zydis::Zydis)
    set(PS5V_HAS_ZYDIS ON)
    message(STATUS "Zydis: systeme")
elseif(PS5V_FETCH_DEPS)
    message(STATUS "Zydis: telechargement v4.1.1")
    set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(ZYDIS_BUILD_DOXYGEN OFF CACHE BOOL "" FORCE)
    set(ZYDIS_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
    set(ZYDIS_FEATURE_ENCODER ON CACHE BOOL "" FORCE)  # dynamic recompiler (v0.6)
    set(ZYAN_SYSTEM_ZYCORE OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(zydis
        GIT_REPOSITORY https://github.com/zyantific/zydis.git
        GIT_TAG        v4.1.1
        GIT_SHALLOW    TRUE
        GIT_SUBMODULES dependencies/zycore)
    FetchContent_MakeAvailable(zydis)
    # Third-party headers: no project warnings on them.
    foreach(_zt Zydis Zycore)
        get_target_property(_zinc ${_zt} INTERFACE_INCLUDE_DIRECTORIES)
        set_target_properties(${_zt} PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_zinc}")
    endforeach()
    add_library(ps5v_zydis INTERFACE)
    target_link_libraries(ps5v_zydis INTERFACE Zydis)
    # The v4.1.1 tag still declares 0x0004000100000000 (4.1.0) in Zydis.h.
    target_compile_definitions(ps5v_zydis INTERFACE PS5V_ZYDIS_RELEASE="4.1.1")
    set(PS5V_HAS_ZYDIS ON)
else()
    message(FATAL_ERROR "Zydis introuvable et PS5V_FETCH_DEPS=OFF")
endif()

# ---------------------------------------------------------------------------
# Qt 6 (GUI only)
# ---------------------------------------------------------------------------
if(PS5V_BUILD_GUI)
    find_package(Qt6 6.4 REQUIRED COMPONENTS Core Gui Widgets)
    message(STATUS "Qt: ${Qt6_VERSION} (${Qt6_DIR})")
endif()

# ---------------------------------------------------------------------------
# GoogleTest
# ---------------------------------------------------------------------------
if(PS5V_BUILD_TESTS)
    find_package(GTest 1.14 CONFIG QUIET)
    if(TARGET GTest::gtest_main)
        message(STATUS "GoogleTest: systeme (${GTest_VERSION})")
    elseif(PS5V_FETCH_DEPS)
        message(STATUS "GoogleTest: telechargement v1.17.0")
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(googletest
            GIT_REPOSITORY https://github.com/google/googletest.git
            GIT_TAG        v1.17.0
            GIT_SHALLOW    TRUE)
        FetchContent_MakeAvailable(googletest)
    else()
        message(FATAL_ERROR "GoogleTest introuvable et PS5V_FETCH_DEPS=OFF")
    endif()
endif()
