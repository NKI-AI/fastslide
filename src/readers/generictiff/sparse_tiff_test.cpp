// Copyright 2026 Jonas Teuwen. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/// @file sparse_tiff_test.cpp
/// @brief A sparse TIFF leaves out background tiles (byte count 0, as Philips
///        scanners do). Those tiles read as background, not as an error.

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "fastslide/image.h"
#include "fastslide/readers/generictiff/generictiff.h"
#include "fastslide/slide_reader.h"

namespace fastslide {
namespace {

constexpr uint32_t kTile = 16;
constexpr uint32_t kSize = 2 * kTile;  // 2 x 2 tiles
constexpr uint32_t kPixelBytes = kTile * kTile * 3;
// A stored tile is a zlib stream holding one uncompressed ("stored") block:
// 2 bytes of header, 5 of block header, the pixels, 4 of Adler-32.
constexpr uint32_t kTileBytes = 2 + 5 + kPixelBytes + 4;

using Rgb = std::array<uint8_t, 3>;
constexpr Rgb kWhite = {255, 255, 255};
constexpr Rgb kTopRight = {200, 10, 20};
constexpr Rgb kBottomLeft = {10, 20, 200};

void AppendU16(std::vector<uint8_t>& buf, uint16_t value) {
  buf.push_back(static_cast<uint8_t>(value & 0xFF));
  buf.push_back(static_cast<uint8_t>(value >> 8));
}

void AppendU32(std::vector<uint8_t>& buf, uint32_t value) {
  AppendU16(buf, static_cast<uint16_t>(value & 0xFFFF));
  AppendU16(buf, static_cast<uint16_t>(value >> 16));
}

void AppendEntry(std::vector<uint8_t>& buf, uint16_t tag, uint16_t type,
                 uint32_t count, uint32_t value) {
  AppendU16(buf, tag);
  AppendU16(buf, type);
  AppendU32(buf, count);
  if (type == 3 && count == 1) {
    AppendU16(buf, static_cast<uint16_t>(value));  // SHORT, left-justified
    AppendU16(buf, 0);
  } else {
    AppendU32(buf, value);
  }
}

/// @brief Append `pixels` as a zlib stream of one stored block.
void AppendZlibStored(std::vector<uint8_t>& buf,
                      const std::vector<uint8_t>& pixels) {
  const auto size = static_cast<uint16_t>(pixels.size());
  buf.push_back(0x78);
  buf.push_back(0x01);
  buf.push_back(0x01);  // final block, stored
  AppendU16(buf, size);
  AppendU16(buf, static_cast<uint16_t>(~size));
  uint32_t a = 1;
  uint32_t b = 0;
  for (const uint8_t byte : pixels) {
    a = (a + byte) % 65521;
    b = (b + a) % 65521;
  }
  buf.insert(buf.end(), pixels.begin(), pixels.end());
  for (const uint32_t part : {b >> 8, b & 0xFF, a >> 8, a & 0xFF}) {
    buf.push_back(static_cast<uint8_t>(part));  // Adler-32, big-endian
  }
}

/// @brief Write a 32 x 32 Deflate RGB TIFF of four 16 x 16 tiles.
///
/// Only the top-right and bottom-left tiles are stored. The other two have
/// offset 0 and the byte count given by `absent_byte_count`: 0 makes a proper
/// sparse TIFF; a non-zero value makes a corrupt one whose tile data is
/// missing.
void WriteSparseTiff(const std::filesystem::path& path,
                     uint32_t absent_byte_count) {
  constexpr uint32_t kTopRightOffset = 8;
  constexpr uint32_t kBottomLeftOffset = kTopRightOffset + kTileBytes;
  constexpr uint32_t kBitsOffset = kBottomLeftOffset + kTileBytes;
  constexpr uint32_t kOffsetsOffset = kBitsOffset + 6;
  constexpr uint32_t kByteCountsOffset = kOffsetsOffset + 16;
  constexpr uint32_t kIfdOffset = kByteCountsOffset + 16;

  std::vector<uint8_t> buf;
  buf.push_back('I');
  buf.push_back('I');
  AppendU16(buf, 42);
  AppendU32(buf, kIfdOffset);

  for (const Rgb& colour : {kTopRight, kBottomLeft}) {
    std::vector<uint8_t> pixels;
    for (uint32_t i = 0; i < kTile * kTile; ++i) {
      pixels.insert(pixels.end(), colour.begin(), colour.end());
    }
    AppendZlibStored(buf, pixels);
  }
  for (int i = 0; i < 3; ++i) {
    AppendU16(buf, 8);  // BitsPerSample
  }
  // Tiles in row-major order: top-left, top-right, bottom-left, bottom-right.
  for (const uint32_t offset : {0U, kTopRightOffset, kBottomLeftOffset, 0U}) {
    AppendU32(buf, offset);
  }
  for (const uint32_t count :
       {absent_byte_count, kTileBytes, kTileBytes, absent_byte_count}) {
    AppendU32(buf, count);
  }

  AppendU16(buf, 11);                           // entry count
  AppendEntry(buf, 256, 3, 1, kSize);           // ImageWidth
  AppendEntry(buf, 257, 3, 1, kSize);           // ImageLength
  AppendEntry(buf, 258, 3, 3, kBitsOffset);     // BitsPerSample
  AppendEntry(buf, 259, 3, 1, 8);               // Compression = Adobe Deflate
  AppendEntry(buf, 262, 3, 1, 2);               // Photometric = RGB
  AppendEntry(buf, 277, 3, 1, 3);               // SamplesPerPixel
  AppendEntry(buf, 284, 3, 1, 1);               // PlanarConfig = contig
  AppendEntry(buf, 322, 3, 1, kTile);           // TileWidth
  AppendEntry(buf, 323, 3, 1, kTile);           // TileLength
  AppendEntry(buf, 324, 4, 4, kOffsetsOffset);  // TileOffsets
  AppendEntry(buf, 325, 4, 4, kByteCountsOffset);  // TileByteCounts
  AppendU32(buf, 0);                               // no next IFD

  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(buf.data()),
            static_cast<std::streamsize>(buf.size()));
}

class SparseTiffTest : public ::testing::Test {
 protected:
  void SetUp() override {
    path_ =
        std::filesystem::temp_directory_path() /
        ("fastslide_sparse_tiff_test_" +
         std::string(
             ::testing::UnitTest::GetInstance()->current_test_info()->name()) +
         ".tif");
  }

  void TearDown() override {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }

  [[nodiscard]] aifocore::Result<Image> Read(uint32_t x, uint32_t y,
                                             uint32_t width,
                                             uint32_t height) const {
    auto reader_or = GenericTiffReader::Create(path_);
    if (!reader_or.ok()) {
      return reader_or.status();
    }
    RegionSpec region;
    region.top_left = {x, y};
    region.size = {width, height};
    region.level = 0;
    return (*reader_or)->ReadRegion(region);
  }

  std::filesystem::path path_;
};

Rgb PixelAt(const Image& image, uint32_t x, uint32_t y) {
  const uint8_t* p = image.GetDataAs<uint8_t>() +
                     (static_cast<size_t>(y) * image.GetWidth() + x) * 3;
  return {p[0], p[1], p[2]};
}

TEST_F(SparseTiffTest, AbsentTilesReadAsBackground) {
  WriteSparseTiff(path_, /*absent_byte_count=*/0);

  const auto image_or = Read(0, 0, kSize, kSize);
  ASSERT_TRUE(image_or.ok()) << image_or.status().message();
  const Image& image = *image_or;
  ASSERT_EQ(image.GetChannels(), 3U);

  for (uint32_t y = 0; y < kSize; ++y) {
    for (uint32_t x = 0; x < kSize; ++x) {
      const bool right = x >= kTile;
      const bool bottom = y >= kTile;
      const Rgb expected =
          right == bottom ? kWhite : (right ? kTopRight : kBottomLeft);
      ASSERT_EQ(PixelAt(image, x, y), expected) << "pixel " << x << "," << y;
    }
  }
}

TEST_F(SparseTiffTest, RegionOfOnlyAbsentTilesReadsAsBackground) {
  WriteSparseTiff(path_, /*absent_byte_count=*/0);

  const auto image_or = Read(0, 0, kTile, kTile);
  ASSERT_TRUE(image_or.ok()) << image_or.status().message();
  for (uint32_t y = 0; y < kTile; ++y) {
    for (uint32_t x = 0; x < kTile; ++x) {
      ASSERT_EQ(PixelAt(*image_or, x, y), kWhite) << "pixel " << x << "," << y;
    }
  }
}

// Only a byte count of 0 means "not stored". A tile that claims data the file
// does not hold is damage, and still fails the read.
TEST_F(SparseTiffTest, TileWithMissingDataStillFailsTheRead) {
  WriteSparseTiff(path_, /*absent_byte_count=*/kTileBytes);
  {
    // Point the two tiles past the end of the file instead of at offset 0.
    std::fstream file(path_, std::ios::binary | std::ios::in | std::ios::out);
    const uint32_t offsets_offset = 8 + 2 * kTileBytes + 6;
    const std::array<uint8_t, 4> past_end = {0x00, 0x00, 0x10, 0x00};  // 1 MiB
    for (const uint32_t tile : {0U, 3U}) {
      file.seekp(offsets_offset + 4 * tile);
      file.write(reinterpret_cast<const char*>(past_end.data()), 4);
    }
  }

  EXPECT_FALSE(Read(0, 0, kSize, kSize).ok());
  // The stored tiles are unaffected.
  const auto stored = Read(kTile, 0, kTile, kTile);
  ASSERT_TRUE(stored.ok()) << stored.status().message();
  EXPECT_EQ(PixelAt(*stored, 0, 0), kTopRight);
}

}  // namespace
}  // namespace fastslide
