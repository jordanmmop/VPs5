#pragma once

// Guest-visible ABI of the experimental PS5 Virtual machine: memory map,
// device registers, syscalls and gamepad bits. Test programs rely on these
// values (the assembler predefines them as symbols, see Assembler.cpp).
// This describes the *experimental* machine only - not PS5 hardware.

#include <cstdint>

namespace ps5v::emu::abi {

// --- Memory map ----------------------------------------------------------------
inline constexpr uint64_t kRamBase = 0x0000'0000;        // page 0 is left inaccessible (null trap)
inline constexpr uint64_t kDefaultLoadAddress = 0x0001'0000;
inline constexpr uint64_t kFramebufferBase = 0x4000'0000;
inline constexpr uint32_t kFramebufferWidth = 320;
inline constexpr uint32_t kFramebufferHeight = 180;
inline constexpr uint64_t kFramebufferBytes = uint64_t{kFramebufferWidth} * kFramebufferHeight * 4;
inline constexpr uint64_t kMmioBase = 0xF000'0000;
inline constexpr uint64_t kConsoleBase = 0xF000'0000;
inline constexpr uint64_t kTimerBase = 0xF000'1000;
inline constexpr uint64_t kIntcBase = 0xF000'2000;
inline constexpr uint64_t kVideoBase = 0xF000'3000;
inline constexpr uint64_t kInputBase = 0xF000'4000;
inline constexpr uint64_t kSysInfoBase = 0xF000'5000;
inline constexpr uint64_t kSmpBase = 0xF000'6000;
inline constexpr unsigned kMaxCores = 8;
inline constexpr uint64_t kDevicePageSize = 0x1000;

// Framebuffer pixel = 32-bit word 0xAARRGGBB (little-endian bytes B,G,R,A). Alpha is ignored.

// --- Debug console ----------------------------------------------------------------
inline constexpr uint64_t kConsoleData = 0x00;    // w: output one byte
inline constexpr uint64_t kConsoleWritten = 0x08; // r: number of bytes written so far

// --- Timer ------------------------------------------------------------------------
inline constexpr uint64_t kTimerCtrl = 0x00;    // bit0 enable, bit1 IRQ enable, bit2 periodic
inline constexpr uint64_t kTimerPeriod = 0x08;  // period in guest cycles (>= 16)
inline constexpr uint64_t kTimerCount = 0x10;   // r: number of expirations
inline constexpr uint64_t kTimerCtrlEnable = 1, kTimerCtrlIrq = 2, kTimerCtrlPeriodic = 4;
inline constexpr uint64_t kTimerMinPeriod = 16;

// --- Video ------------------------------------------------------------------------
inline constexpr uint64_t kVideoCtrl = 0x00;        // bit0 display enable, bit1 VSync IRQ enable
inline constexpr uint64_t kVideoFrameCount = 0x08;  // r: VSync count
inline constexpr uint64_t kVideoWidth = 0x10;       // r
inline constexpr uint64_t kVideoHeight = 0x18;      // r
inline constexpr uint64_t kVideoFbAddr = 0x20;      // r
inline constexpr uint64_t kVideoPresented = 0x28;   // r: frames copied to the display
inline constexpr uint64_t kVideoCtrlDisplay = 1, kVideoCtrlVsyncIrq = 2;

// --- Input (gamepad 0) ---------------------------------------------------------------
inline constexpr uint64_t kInputButtons = 0x00;
inline constexpr uint64_t kInputLeftX = 0x08;   // signed, -32768..32767
inline constexpr uint64_t kInputLeftY = 0x10;
inline constexpr uint64_t kInputRightX = 0x18;
inline constexpr uint64_t kInputRightY = 0x20;
inline constexpr uint64_t kInputL2 = 0x28;      // 0..32767
inline constexpr uint64_t kInputR2 = 0x30;
inline constexpr uint64_t kInputConnected = 0x38;

// Button bits (Xbox label / DualSense label).
enum ButtonBit : uint32_t {
    BTN_SOUTH = 0,       // A / Cross
    BTN_EAST = 1,        // B / Circle
    BTN_WEST = 2,        // X / Square
    BTN_NORTH = 3,       // Y / Triangle
    BTN_L1 = 4,          // LB / L1
    BTN_R1 = 5,          // RB / R1
    BTN_L2 = 6,          // LT / L2 (digital)
    BTN_R2 = 7,          // RT / R2 (digital)
    BTN_BACK = 8,        // View / Create
    BTN_START = 9,       // Menu / Options
    BTN_L3 = 10,
    BTN_R3 = 11,
    BTN_GUIDE = 12,      // Xbox / PS button
    BTN_TOUCHPAD = 13,   // DualSense touchpad click
    BTN_DPAD_UP = 14,
    BTN_DPAD_DOWN = 15,
    BTN_DPAD_LEFT = 16,
    BTN_DPAD_RIGHT = 17,
    BTN_COUNT = 18,
};

// --- System info (read-only) ----------------------------------------------------------
inline constexpr uint64_t kSysRamSize = 0x00;
inline constexpr uint64_t kSysCpuHz = 0x08;
inline constexpr uint64_t kSysCycles = 0x10;
inline constexpr uint64_t kSysRefreshHz = 0x18;
inline constexpr uint64_t kSysVersion = 0x20;  // 0xMMmmpp
inline constexpr uint64_t kSysCoreCount = 0x28;
inline constexpr uint64_t kMachineVersion = 0x000200;

// --- SMP controller (multi-core guests) --------------------------------------------------
// Secondary cores start parked. Core 0 starts core n by writing START_PC,
// START_SP, then n to START; the request takes effect at the next
// synchronisation point (end of the current quantum).
inline constexpr uint64_t kSmpCoreCount = 0x00;  // r
inline constexpr uint64_t kSmpStartPc = 0x08;    // rw (staged)
inline constexpr uint64_t kSmpStartSp = 0x10;    // rw (staged)
inline constexpr uint64_t kSmpStart = 0x18;      // w: core index to start ; r: mask of started cores
inline constexpr uint64_t kSmpWake = 0x20;       // w: mask of cores to wake from WFI

// --- Syscalls (arguments r1..r3, result r0) ----------------------------------------------
enum Syscall : uint16_t {
    SYS_EXIT = 0,         // r1 = exit code
    SYS_PUTCHAR = 1,      // r1 = byte
    SYS_PUTS = 2,         // r1 = address of a NUL-terminated string (max 4096 bytes)
    SYS_PRINT_INT = 3,    // r1 = signed 64-bit value, printed in decimal
    SYS_PRINT_HEX = 4,    // r1 = value, printed as 0x...
    SYS_GET_CYCLES = 5,   // r0 = guest cycle counter
    SYS_GET_TIME_US = 6,  // r0 = guest time in microseconds (cycles / frequency)
    SYS_RANDOM = 7,       // r0 = next value of a deterministic xorshift64* generator
};

}  // namespace ps5v::emu::abi
