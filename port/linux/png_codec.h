#pragma once
// Minimal PNG codec for the Linux port (replaces WIC in load_png/decode_image/
// export_image). 8-bit non-interlaced PNGs: colour types 0/2/3/4/6 in,
// RGBA8 out; RGBA8 in, colour type 6 out. Anything else returns false.
#include <cstdint>
#include <vector>

namespace openusm::port {
bool decode_png(const std::uint8_t* data, std::size_t size,
                std::uint32_t& width, std::uint32_t& height,
                std::vector<std::uint8_t>& rgba);
bool encode_png_rgba(std::uint32_t width, std::uint32_t height,
                     const std::uint8_t* rgba, std::size_t rgba_size,
                     std::vector<std::uint8_t>& png);
}  // namespace openusm::port
