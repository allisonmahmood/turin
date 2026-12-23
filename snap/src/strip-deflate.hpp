/** @fileoverview Deflate for one strip of an image, so png.cpp can compress a
 *  screenshot on every core at once. */
#pragma once

#include <cstdint>
#include <span>
#include <vector>

/// Appends `input` to `output` as deflate blocks that refer to nothing before
/// them and end on a whole byte. Strips written one after another, only the
/// final one with `last` set, are one ordinary deflate stream; each can also
/// be inflated alone. Any thread. zlib and libdeflate cannot be asked for
/// this: libdeflate only ends a stream, and zlib takes twice as long.
/// `rowBytes` is how far apart the image's rows are, where repeats are likely.
void deflateStrip(std::span<const std::uint8_t> input, std::size_t rowBytes, bool last,
                  std::vector<std::uint8_t> &output);
