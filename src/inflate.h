// A small DEFLATE / zlib decompressor (RFC 1950/1951), for the game's BGFA archives.

#pragma once

#include <cstdint>
#include <vector>

// Inflate `in` (a zlib stream, or raw deflate when it has no zlib header) into `out`, which is
// grown as needed (reserve the expected size first). Returns false on corrupt data.
bool NbaInflate(const uint8_t* in, size_t in_size, std::vector<uint8_t>& out);
