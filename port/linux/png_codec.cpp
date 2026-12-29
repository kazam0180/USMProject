// PNG codec for the Linux port. See png_codec.h for the supported subset.
#include "png_codec.h"

#include <zlib.h>

#include <cstring>

namespace openusm::port {
namespace {
std::uint32_t be32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) |
           (std::uint32_t{p[2]} << 8) | std::uint32_t{p[3]};
}
void put_be32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(std::uint8_t(v >> 24));
    out.push_back(std::uint8_t(v >> 16));
    out.push_back(std::uint8_t(v >> 8));
    out.push_back(std::uint8_t(v));
}
void chunk(std::vector<std::uint8_t>& out, const char type[4],
           const std::uint8_t* data, std::size_t size) {
    put_be32(out, static_cast<std::uint32_t>(size));
    const std::size_t crc_begin = out.size();
    out.insert(out.end(), type, type + 4);
    if (size) out.insert(out.end(), data, data + size);
    put_be32(out, static_cast<std::uint32_t>(
                      ::crc32(::crc32(0, nullptr, 0), out.data() + crc_begin,
                              static_cast<uInt>(4 + size))));
}
int paeth(int a, int b, int c) {
    const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}
}  // namespace

bool decode_png(const std::uint8_t* data, std::size_t size,
                std::uint32_t& width, std::uint32_t& height,
                std::vector<std::uint8_t>& rgba) {
    static const std::uint8_t signature[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (size < 8 || std::memcmp(data, signature, 8) != 0) return false;
    std::uint32_t w = 0, h = 0;
    unsigned bit_depth = 0, colour_type = 0, interlace = 0;
    std::vector<std::uint8_t> palette, compressed;
    bool have_ihdr = false, have_iend = false;
    for (std::size_t pos = 8; pos + 12 <= size;) {
        const std::uint32_t length = be32(data + pos);
        if (length > size - pos - 12) return false;
        const std::uint8_t* type = data + pos + 4;
        const std::uint8_t* body = type + 4;
        const std::uint32_t stored_crc = be32(body + length);
        if (static_cast<std::uint32_t>(::crc32(::crc32(0, nullptr, 0), type, static_cast<uInt>(4 + length))) != stored_crc)
            return false;
        if (!std::memcmp(type, "IHDR", 4)) {
            if (length != 13 || have_ihdr) return false;
            w = be32(body); h = be32(body + 4);
            bit_depth = body[8]; colour_type = body[9]; interlace = body[12];
            if (body[10] != 0 || body[11] != 0) return false;
            have_ihdr = true;
        } else if (!std::memcmp(type, "PLTE", 4)) {
            palette.assign(body, body + length);
        } else if (!std::memcmp(type, "IDAT", 4)) {
            compressed.insert(compressed.end(), body, body + length);
        } else if (!std::memcmp(type, "IEND", 4)) {
            have_iend = true;
            break;
        }
        pos += 12 + length;
    }
    if (!have_ihdr || !have_iend || !w || !h || bit_depth != 8 || interlace != 0) return false;
    unsigned channels = 0;
    switch (colour_type) {
        case 0: channels = 1; break;
        case 2: channels = 3; break;
        case 3: channels = 1; break;
        case 4: channels = 2; break;
        case 6: channels = 4; break;
        default: return false;
    }
    if (colour_type == 3 && palette.empty()) return false;
    const std::size_t stride = std::size_t{w} * channels;
    std::vector<std::uint8_t> raw((stride + 1) * std::size_t{h});
    z_stream stream{};
    if (::inflateInit(&stream) != Z_OK) return false;
    stream.next_in = compressed.data();
    stream.avail_in = static_cast<uInt>(compressed.size());
    stream.next_out = raw.data();
    stream.avail_out = static_cast<uInt>(raw.size());
    const int result = ::inflate(&stream, Z_FINISH);
    const bool complete = result == Z_STREAM_END && stream.total_out == raw.size();
    ::inflateEnd(&stream);
    if (!complete) return false;
    rgba.assign(std::size_t{w} * h * 4, 0);
    std::vector<std::uint8_t> previous(stride, 0);
    for (std::uint32_t y = 0; y < h; ++y) {
        const std::uint8_t* row = raw.data() + std::size_t{y} * (stride + 1);
        std::uint8_t* cur = const_cast<std::uint8_t*>(row + 1);
        const std::uint8_t filter = row[0];
        for (std::size_t x = 0; x < stride; ++x) {
            const int a = x >= channels ? cur[x - channels] : 0;
            const int b = previous[x];
            const int c = x >= channels ? previous[x - channels] : 0;
            int pred = 0;
            switch (filter) {
                case 0: pred = 0; break;
                case 1: pred = a; break;
                case 2: pred = b; break;
                case 3: pred = (a + b) / 2; break;
                case 4: pred = paeth(a, b, c); break;
                default: return false;
            }
            cur[x] = std::uint8_t(cur[x] + pred);
        }
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint8_t* px = cur + std::size_t{x} * channels;
            std::uint8_t* out = rgba.data() + (std::size_t{y} * w + x) * 4;
            switch (colour_type) {
                case 0: out[0] = out[1] = out[2] = px[0]; out[3] = 255; break;
                case 2: out[0] = px[0]; out[1] = px[1]; out[2] = px[2]; out[3] = 255; break;
                case 3: {
                    const std::size_t index = std::size_t{px[0]} * 3;
                    if (index + 2 >= palette.size()) return false;
                    out[0] = palette[index]; out[1] = palette[index + 1]; out[2] = palette[index + 2]; out[3] = 255;
                    break;
                }
                case 4: out[0] = out[1] = out[2] = px[0]; out[3] = px[1]; break;
                case 6: std::memcpy(out, px, 4); break;
            }
        }
        previous.assign(cur, cur + stride);
    }
    width = w;
    height = h;
    return true;
}

bool encode_png_rgba(std::uint32_t width, std::uint32_t height,
                     const std::uint8_t* rgba, std::size_t rgba_size,
                     std::vector<std::uint8_t>& png) {
    if (!width || !height || rgba_size != std::size_t{width} * height * 4) return false;
    const std::size_t stride = std::size_t{width} * 4;
    std::vector<std::uint8_t> raw((stride + 1) * std::size_t{height});
    for (std::uint32_t y = 0; y < height; ++y) {
        std::uint8_t* row = raw.data() + std::size_t{y} * (stride + 1);
        row[0] = 0;
        std::memcpy(row + 1, rgba + std::size_t{y} * stride, stride);
    }
    std::vector<std::uint8_t> compressed(::compressBound(static_cast<uLong>(raw.size())));
    uLongf compressed_size = compressed.size();
    if (::compress2(compressed.data(), &compressed_size, raw.data(),
                    static_cast<uLong>(raw.size()), Z_BEST_COMPRESSION) != Z_OK)
        return false;
    compressed.resize(compressed_size);
    static const std::uint8_t signature[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    png.assign(signature, signature + 8);
    std::uint8_t ihdr[13]{};
    ihdr[0] = std::uint8_t(width >> 24); ihdr[1] = std::uint8_t(width >> 16);
    ihdr[2] = std::uint8_t(width >> 8); ihdr[3] = std::uint8_t(width);
    ihdr[4] = std::uint8_t(height >> 24); ihdr[5] = std::uint8_t(height >> 16);
    ihdr[6] = std::uint8_t(height >> 8); ihdr[7] = std::uint8_t(height);
    ihdr[8] = 8; ihdr[9] = 6;
    chunk(png, "IHDR", ihdr, sizeof(ihdr));
    chunk(png, "IDAT", compressed.data(), compressed.size());
    chunk(png, "IEND", nullptr, 0);
    return true;
}
}  // namespace openusm::port
