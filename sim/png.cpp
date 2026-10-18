#include "png.h"

#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace ws_sim {

namespace {

// CRC-32 (reflected, poly 0xEDB88320), zlib/PNG semantics — same algorithm as
// crc32_update in ws_screenshot.cpp.
uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
  crc = ~crc;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int k = 0; k < 8; k++)
      crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

uint32_t read_be32(const uint8_t *p) {
  return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | (uint32_t) p[3];
}

void write_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t) (v >> 24);
  p[1] = (uint8_t) (v >> 16);
  p[2] = (uint8_t) (v >> 8);
  p[3] = (uint8_t) v;
}

void write_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t) v;
  p[1] = (uint8_t) (v >> 8);
}

[[noreturn]] void fail(const std::string &path, const std::string &what) {
  throw std::runtime_error("png: " + path + ": " + what);
}

std::vector<uint8_t> read_file(const std::string &path) {
  std::FILE *f = std::fopen(path.c_str(), "rb");
  if (f == nullptr)
    fail(path, "cannot open");
  std::vector<uint8_t> data;
  uint8_t buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
    data.insert(data.end(), buf, buf + n);
  bool err = std::ferror(f) != 0;
  std::fclose(f);
  if (err)
    fail(path, "read error");
  return data;
}

void write_file(const std::string &path, const std::vector<uint8_t> &data) {
  std::FILE *f = std::fopen(path.c_str(), "wb");
  if (f == nullptr)
    fail(path, "cannot open for writing");
  if (!data.empty() && std::fwrite(data.data(), 1, data.size(), f) != data.size()) {
    std::fclose(f);
    fail(path, "write error");
  }
  if (std::fclose(f) != 0)
    fail(path, "close error");
}

// Inflate a stream of stored deflate blocks only (BTYPE=00). Returns the raw
// bytes and validates the trailing Adler-32.
std::vector<uint8_t> inflate_stored(const std::string &path, const std::vector<uint8_t> &z, size_t expect) {
  if (z.size() < 2)
    fail(path, "zlib stream too short");
  if ((z[0] & 0x0F) != 0x08)
    fail(path, "not a zlib deflate stream (header)");
  if ((((uint32_t) z[0] << 8) | z[1]) % 31 != 0)
    fail(path, "zlib header FCHECK mismatch");
  std::vector<uint8_t> out;
  out.reserve(expect);
  size_t i = 2;
  bool final_block = false;
  while (!final_block) {
    if (i + 5 > z.size())
      fail(path, "truncated deflate block header");
    final_block = (z[i] & 1) != 0;
    if ((z[i] & 0x06) != 0)
      fail(path, "deflate block is not stored (BTYPE!=00)");
    i++;
    uint16_t len = (uint16_t) (z[i] | (z[i + 1] << 8));
    uint16_t nlen = (uint16_t) (z[i + 2] | (z[i + 3] << 8));
    i += 4;
    if (len != (uint16_t) ~nlen)
      fail(path, "deflate LEN/NLEN mismatch");
    if (i + len > z.size())
      fail(path, "truncated deflate block data");
    out.insert(out.end(), z.begin() + i, z.begin() + i + len);
    i += len;
  }
  // Adler-32 trailer over the raw data
  if (i + 4 > z.size())
    fail(path, "missing Adler-32 trailer");
  uint32_t a = 1, b = 0;
  for (uint8_t c : out) {
    a = (a + c) % 65521;
    b = (b + a) % 65521;
  }
  uint32_t want = read_be32(z.data() + i);
  if (((b << 16) | a) != want)
    fail(path, "Adler-32 mismatch");
  return out;
}

}  // namespace

Frame decode_png(const std::string &path) {
  std::vector<uint8_t> data = read_file(path);
  static const uint8_t SIG[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
  if (data.size() < 8 || std::memcmp(data.data(), SIG, 8) != 0)
    fail(path, "not a PNG file (signature)");

  size_t off = 8;
  int w = 0, h = 0;
  bool ihdr_seen = false;
  std::vector<uint8_t> idat;
  bool stream_done = false;

  while (off + 8 <= data.size()) {
    uint32_t len = read_be32(data.data() + off);
    if (off + 12 + len > data.size())
      fail(path, "truncated chunk");
    const uint8_t *type = data.data() + off + 4;
    const uint8_t *payload = data.data() + off + 8;
    uint32_t want_crc = read_be32(data.data() + off + 8 + len);
    uint32_t got_crc = crc32_update(0, type, 4);
    if (len != 0)
      got_crc = crc32_update(got_crc, payload, len);
    if (got_crc != want_crc)
      fail(path, "chunk CRC mismatch");

    if (std::memcmp(type, "IHDR", 4) == 0) {
      if (len != 13)
        fail(path, "IHDR length != 13");
      w = (int) read_be32(payload);
      h = (int) read_be32(payload + 4);
      if (w < 1 || h < 1)
        fail(path, "bad dimensions");
      if (payload[8] != 8 || payload[9] != 2)
        fail(path, "unsupported format (need bit depth 8, truecolor RGB)");
      if (payload[10] != 0 || payload[11] != 0 || payload[12] != 0)
        fail(path, "unsupported compression/filter/interlace");
      ihdr_seen = true;
    } else if (std::memcmp(type, "IDAT", 4) == 0) {
      if (!ihdr_seen)
        fail(path, "IDAT before IHDR");
      if (stream_done)
        fail(path, "IDAT after the final deflate block");
      idat.insert(idat.end(), payload, payload + len);
      // The producer writes one row per chunk; the last row's block is
      // BFINAL — treat any stream end as final and let inflate validate.
      // Detection: scan chunks until IEND, then inflate once (below).
    } else if (std::memcmp(type, "IEND", 4) == 0) {
      if (!ihdr_seen)
        fail(path, "IEND before IHDR");
      stream_done = true;
      break;
    } else if (std::memcmp(type, "PLTE", 4) == 0 || std::memcmp(type, "tRNS", 4) == 0) {
      fail(path, "unexpected ancillary chunk");
    }
    // other chunk types: skipped
    off += 12 + len;
  }
  if (!ihdr_seen)
    fail(path, "missing IHDR");
  if (!stream_done)
    fail(path, "missing IEND (truncated file)");

  std::vector<uint8_t> raw = inflate_stored(path, idat, (size_t) w * 3 * h + (size_t) h);
  const size_t row_len = 1 + (size_t) w * 3;
  if (raw.size() != row_len * (size_t) h)
    fail(path, "raw image size mismatch");

  Frame f;
  f.w = w;
  f.h = h;
  f.words.resize((size_t) w * h);
  for (int y = 0; y < h; y++) {
    const uint8_t *row = raw.data() + (size_t) y * row_len;
    if (row[0] != 0)
      fail(path, "row filter type != None");
    for (int x = 0; x < w; x++) {
      const uint8_t *px = row + 1 + (size_t) x * 3;
      f.words[(size_t) y * w + x] =
          (uint16_t) (((px[0] & 0xF8) << 8) | ((px[1] & 0xFC) << 3) | (px[2] >> 3));
    }
  }
  return f;
}

void encode_png(const std::string &path, const std::vector<uint16_t> &words, int w, int h) {
  if (w < 1 || h < 1 || words.size() != (size_t) w * h)
    throw std::runtime_error("png: encode: bad dimensions or word count");

  std::vector<uint8_t> out;
  out.reserve(64 + (size_t) h * (12 + 2 + 5 + 1 + (size_t) w * 3) + 40);

  static const uint8_t SIG[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
  out.insert(out.end(), SIG, SIG + 8);

  uint8_t ihdr[25];
  write_be32(ihdr, 13);
  std::memcpy(ihdr + 4, "IHDR", 4);
  write_be32(ihdr + 8, (uint32_t) w);
  write_be32(ihdr + 12, (uint32_t) h);
  ihdr[16] = 8;  // bit depth
  ihdr[17] = 2;  // truecolor RGB
  ihdr[18] = 0;
  ihdr[19] = 0;
  ihdr[20] = 0;
  write_be32(ihdr + 21, crc32_update(crc32_update(0, ihdr + 4, 4), ihdr + 8, 13));
  out.insert(out.end(), ihdr, ihdr + 25);

  // Adler-32 over all inflated data (rows including filter bytes)
  uint32_t a = 1, b = 0;
  const size_t row_len = 1 + (size_t) w * 3;
  std::vector<uint8_t> payload(2 + 5 + row_len);
  for (int y = 0; y < h; y++) {
    size_t plen = 0;
    if (y == 0) {
      payload[plen++] = 0x78;
      payload[plen++] = 0x01;
    }
    payload[plen++] = (y == h - 1) ? 1 : 0;  // BFINAL, BTYPE=00
    write_le16(payload.data() + plen, (uint16_t) row_len);
    plen += 2;
    write_le16(payload.data() + plen, (uint16_t) ~row_len);
    plen += 2;
    payload[plen++] = 0;  // filter None
    for (int x = 0; x < w; x++) {
      expand565(words[(size_t) y * w + x], payload.data() + plen);
      plen += 3;
    }
    const size_t inflated_start = (y == 0) ? 2u : 0u;
    for (size_t i = inflated_start + 5; i < inflated_start + 5 + row_len; i++) {
      a = (a + payload[i]) % 65521;
      b = (b + a) % 65521;
    }
    std::vector<uint8_t> chunk(12 + plen);
    write_be32(chunk.data(), (uint32_t) plen);
    std::memcpy(chunk.data() + 4, "IDAT", 4);
    std::memcpy(chunk.data() + 8, payload.data(), plen);
    write_be32(chunk.data() + 8 + plen, crc32_update(crc32_update(0, chunk.data() + 4, 4), chunk.data() + 8, plen));
    out.insert(out.end(), chunk.begin(), chunk.end());
  }

  uint8_t tail[28];  // IDAT trailer chunk (12 + 4) + IEND chunk (12)
  uint8_t adler_be[4];
  write_be32(adler_be, (b << 16) | a);
  write_be32(tail, 4);
  std::memcpy(tail + 4, "IDAT", 4);
  std::memcpy(tail + 8, adler_be, 4);
  write_be32(tail + 12, crc32_update(crc32_update(0, tail + 4, 4), tail + 8, 4));
  write_be32(tail + 16, 0);
  std::memcpy(tail + 20, "IEND", 4);
  write_be32(tail + 24, crc32_update(0, tail + 20, 4));
  out.insert(out.end(), tail, tail + 28);

  write_file(path, out);
}

}  // namespace ws_sim
