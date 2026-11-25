# Cross-compilation Linux -> Windows x64 with MinGW-w64 (posix threads).
# Used to check the Windows-specific code paths (Win32 APIs, LoadLibrary,
# psapi, timeapi) and to run the test suite under Wine. It is not the
# supported Windows toolchain (MSVC is): Qt is not available in this mode.
#   cmake -S . -B build-mingw -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/mingw-w64-x86_64.cmake \
#         -DPS5V_BUILD_GUI=OFF -DCMAKE_CROSSCOMPILING_EMULATOR=wine
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR AMD64)
set(CMAKE_C_COMPILER x86_64-w64-mingw32-gcc-posix)
set(CMAKE_CXX_COMPILER x86_64-w64-mingw32-g++-posix)
set(CMAKE_RC_COMPILER x86_64-w64-mingw32-windres)
set(CMAKE_FIND_ROOT_PATH /usr/x86_64-w64-mingw32)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
# Self-contained executables (no libstdc++/winpthread DLLs to ship).
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static")
