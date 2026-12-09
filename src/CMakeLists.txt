find_package(Threads REQUIRED)

set(PS5V_VULKAN_DEF $<IF:$<BOOL:${PS5V_HAS_VULKAN}>,1,0>)
set(PS5V_SDL3_DEF $<IF:$<BOOL:${PS5V_HAS_SDL3}>,1,0>)

# --- core: logging, configuration -------------------------------------------------
add_library(ps5v_core STATIC
    core/Logger.cpp
    core/Config.cpp)
target_include_directories(ps5v_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_BINARY_DIR}/generated)
target_compile_features(ps5v_core PUBLIC cxx_std_20)
target_link_libraries(ps5v_core PUBLIC Threads::Threads)
ps5v_set_warnings(ps5v_core)

# --- host: CPU topology, thread tuning, host memory (large pages, locking) ---------------
add_library(ps5v_host STATIC
    host/CpuTopology.cpp
    host/ThreadTuning.cpp
    host/HostMemory.cpp)
target_link_libraries(ps5v_host PUBLIC ps5v_core)
if(WIN32)
    target_link_libraries(ps5v_host PRIVATE advapi32)
endif()
ps5v_set_warnings(ps5v_host)

# --- emulator: experimental machine (memory, CPU, interrupts, scheduler, devices) -------
add_library(ps5v_emulator STATIC
    emulator/memory/GuestMemory.cpp
    emulator/interrupts/InterruptController.cpp
    emulator/scheduler/Scheduler.cpp
    emulator/cpu/Isa.cpp
    emulator/cpu/Cpu.cpp
    emulator/cpu/Disassembler.cpp
    emulator/cpu/Assembler.cpp
    emulator/system/ProgramImage.cpp
    emulator/system/Devices.cpp
    emulator/system/Machine.cpp
    emulator/system/QuantumRunner.cpp
    emulator/system/ExecutionController.cpp
    emulator/diagnostics/HostMetrics.cpp
    emulator/diagnostics/MachineReport.cpp)
target_link_libraries(ps5v_emulator PUBLIC ps5v_core ps5v_host)
if(WIN32)
    target_link_libraries(ps5v_emulator PRIVATE psapi winmm)
endif()
ps5v_set_warnings(ps5v_emulator)

# --- loader: ELF64 x86-64 (plain, unencrypted executables) ------------------------------
add_library(ps5v_loader STATIC loader/ElfLoader.cpp)
target_link_libraries(ps5v_loader PUBLIC ps5v_emulator)
ps5v_set_warnings(ps5v_loader)

# --- gpu: experimental graphics command processor (v0.8): CPU reference + headless Vulkan --
add_library(ps5v_gpu STATIC gpu/CommandProcessor.cpp gpu/SoftwareGpu.cpp gpu/VulkanGpu.cpp gpu/Png.cpp
            gpu/rdna/RdnaDecoder.cpp gpu/rdna/RdnaInterpreter.cpp gpu/rdna/RdnaSpirv.cpp
            gpu/ShaderProgram.cpp gpu/SpirvShader.cpp)
target_link_libraries(ps5v_gpu PUBLIC ps5v_core PRIVATE ${CMAKE_DL_LIBS})
target_compile_definitions(ps5v_gpu PRIVATE PS5V_HAS_VULKAN=${PS5V_VULKAN_DEF})
if(PS5V_HAS_VULKAN)
    target_link_libraries(ps5v_gpu PRIVATE Vulkan::Headers)
endif()
ps5v_set_warnings(ps5v_gpu)
# v0.17: the reference renderer and the interpreter compute their floats in the order written, one rounding per
# operation (docs/gpu-rdna.md); no multiply-add fused by the compiler, even when building for a CPU that has FMA.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(ps5v_gpu PRIVATE -ffp-contract=off)
endif()

# --- x86: x86-64 decoder (Zydis), analysis only ------------------------------------------
add_library(ps5v_x86 STATIC x86/X86Disassembler.cpp x86/X86Interpreter.cpp x86/X86Jit.cpp x86/X86Program.cpp
    x86/X86System.cpp x86/NativeRunner.cpp)
target_link_libraries(ps5v_x86 PUBLIC ps5v_loader ps5v_gpu PRIVATE ps5v_zydis)
ps5v_set_warnings(ps5v_x86)

# --- hardware profile: recommended settings for this PC (needs the emulator for calibration)
add_library(ps5v_profile STATIC host/HardwareProfile.cpp)
target_link_libraries(ps5v_profile PUBLIC ps5v_emulator ps5v_graphics_base)
ps5v_set_warnings(ps5v_profile)

# --- compatibility: feature inventory, file identification --------------------------
add_library(ps5v_compat STATIC
    compatibility/FeatureRegistry.cpp
    compatibility/FileProbe.cpp)
target_link_libraries(ps5v_compat PUBLIC ps5v_core PRIVATE ps5v_loader)
ps5v_set_warnings(ps5v_compat)

# --- storage: program library --------------------------------------------------------
add_library(ps5v_storage STATIC storage/ProgramLibrary.cpp)
target_link_libraries(ps5v_storage PUBLIC ps5v_emulator ps5v_compat)
ps5v_set_warnings(ps5v_storage)

# --- input: gamepads (SDL3) -----------------------------------------------------------
add_library(ps5v_input STATIC input/Gamepad.cpp)
target_link_libraries(ps5v_input PUBLIC ps5v_core)
target_compile_definitions(ps5v_input PRIVATE PS5V_HAS_SDL3=${PS5V_SDL3_DEF})
if(PS5V_HAS_SDL3)
    target_link_libraries(ps5v_input PRIVATE SDL3::SDL3)
endif()
ps5v_set_warnings(ps5v_input)

# --- graphics (no Qt): Vulkan runtime probe, frame statistics ---------------------------
add_library(ps5v_graphics_base STATIC
    graphics/VulkanProbe.cpp
    graphics/FrameStats.cpp)
target_link_libraries(ps5v_graphics_base PUBLIC ps5v_core PRIVATE ${CMAKE_DL_LIBS})
target_compile_definitions(ps5v_graphics_base PUBLIC PS5V_HAS_VULKAN=${PS5V_VULKAN_DEF})
if(PS5V_HAS_VULKAN)
    target_link_libraries(ps5v_graphics_base PUBLIC Vulkan::Headers)
endif()
ps5v_set_warnings(ps5v_graphics_base)

# --- command-line tool ---------------------------------------------------------------------
if(PS5V_BUILD_CLI)
    add_executable(ps5v-cli app/main_cli.cpp)
    target_link_libraries(ps5v-cli PRIVATE ps5v_storage ps5v_graphics_base ps5v_input ps5v_profile ps5v_x86)
    target_compile_definitions(ps5v-cli PRIVATE PS5V_HAS_SDL3=${PS5V_SDL3_DEF})
    ps5v_set_warnings(ps5v-cli)
    ps5v_copy_homebrew(ps5v-cli)
endif()

# --- Qt 6 graphical frontend ---------------------------------------------------------------
if(PS5V_BUILD_GUI)
    add_subdirectory(graphics/qt)
    add_subdirectory(frontend)
endif()
