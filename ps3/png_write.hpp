// A PNG of 8-bit RGBA rows, filtered and deflated (fixed Huffman codes, LZ77): small pictures such as the XMB's
// ICON0.PNG, which the XMB did not show when written with stored (uncompressed) blocks.
#pragma once

#include <cstdint>
#include <vector>

namespace ps3::png {

// rgba: width * height * 4 bytes, rows top to bottom. comment: a tEXt "Comment" chunk right after the header, or none.
// The file's bytes.
std::vector<uint8_t> encode(const uint8_t* rgba, uint32_t width, uint32_t height, const char* comment = nullptr);

} // namespace ps3::png
