#pragma once

// PNG codec for the device screenshot format (sim/ host tool).
//
// The producer is WsScreenshot (ws_screenshot.cpp): 128x64 (or any w x h)
// truecolor RGB, bit depth 8, non-interlaced, one IDAT chunk per image row,
// each carrying a stored (uncompressed) deflate block with one row
// (filter type None), zlib header 78 01 on the first row, Adler-32 trailer.
// The decoder implements exactly that subset (strict validation, clear
// errors on anything else); the encoder writes the same layout so sim frame
// dumps are byte-format compatible with device screenshots — a dump can be
// fed back into the parser (round-trip self-test).

#include <cstdint>
#include <string>
#include <vector>

namespace ws_sim {

// Decoded frame: RGB565 words (lv_color_make layout, row-major y*w+x).
struct Frame {
  int w = 0;
  int h = 0;
  std::vector<uint16_t> words;
};

// Decode a device-format PNG. Throws std::runtime_error on any deviation
// from the expected layout (dimensions, color type, filter types, deflate
// method, truncation, CRC mismatches).
Frame decode_png(const std::string &path);

// Encode words (RGB565, y*w+x) as a device-format PNG file.
void encode_png(const std::string &path, const std::vector<uint16_t> &words, int w, int h);

// RGB565 (lv_color_make layout) -> RGB888 with MSB replication (same math as
// expand565 in ws_screenshot.cpp).
inline void expand565(uint16_t word, uint8_t *out) {
  const uint8_t r5 = (word >> 11) & 0x1F;
  const uint8_t g6 = (word >> 5) & 0x3F;
  const uint8_t b5 = word & 0x1F;
  out[0] = (uint8_t) ((r5 << 3) | (r5 >> 2));
  out[1] = (uint8_t) ((g6 << 2) | (g6 >> 4));
  out[2] = (uint8_t) ((b5 << 3) | (b5 >> 2));
}

}  // namespace ws_sim
