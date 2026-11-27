#pragma once

// Minimal PNG writer (RGBA8, uncompressed deflate blocks): images of the
// graphics surfaces for inspection, without an image library.

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace ps5v::gpu {

std::vector<uint8_t> encodePng(uint32_t width, uint32_t height, std::span<const uint8_t> rgba);
// Empty string on success, otherwise why the file could not be written.
std::string writePng(const std::filesystem::path& path, uint32_t width, uint32_t height, std::span<const uint8_t> rgba);

}  // namespace ps5v::gpu
