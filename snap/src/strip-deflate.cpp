/** @fileoverview One strip of an image as deflate (RFC 1951): greedy matches
 *  from a one-entry hash table, then one block with its own Huffman codes. */
#include "strip-deflate.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <numeric>
#include <utility>
#include <vector>

namespace {
// Matches are read eight bytes at a time and codes written eight at a time,
// in the byte order of every machine Turin runs on.
static_assert(std::endian::native == std::endian::little);

constexpr int kHashBits = 13;
constexpr std::size_t kMinMatch = 4;
constexpr std::size_t kMaxMatch = 258;
constexpr std::size_t kWindow = 32768;
constexpr std::size_t kMaxStored = 65535;
constexpr int kEndOfBlock = 256;
constexpr int kLiterals = 286;
constexpr int kDistances = 30;
/// Deflate allows 15 bits. Four 12-bit literals fit one write.
constexpr int kLiteralBits = 12;
constexpr int kDistanceBits = 15;
constexpr int kLengthCodeBits = 7;

/// `literals` input bytes as they are, then `length` bytes from `distance`
/// back; no match when `length` is 0.
struct Sequence {
  std::uint32_t literals;
  std::uint16_t length;
  std::uint16_t distance;
};

struct Code {
  std::uint32_t bits = 0;
  std::uint32_t count = 0;
};

/// The code of a match length or distance: its symbol and the extra bits.
struct Slot {
  std::uint16_t symbol;
  std::uint8_t extraBits;
  std::uint16_t extra;
};

/// Lengths and distances share one scheme: `step` codes for each count of
/// extra bits, after the first `direct` values.
constexpr Slot slotFor(unsigned value, int step) {
  // `value` counts from 0; the codes below 2 * step have no extra bits.
  if (value < unsigned(2 * step))
    return {std::uint16_t(value), 0, 0};
  const int stepBits = std::countr_zero(unsigned(step));
  const int extra = std::bit_width(value) - 1 - stepBits;
  return {std::uint16_t(step * (extra + 1) + ((value >> extra) & unsigned(step - 1))),
          std::uint8_t(extra), std::uint16_t(value & ((1U << extra) - 1))};
}

constexpr auto kLengthSlots = [] {
  std::array<Slot, kMaxMatch + 1> table{};
  for (unsigned length = 3; length < kMaxMatch; ++length) {
    table[length] = slotFor(length - 3, 4);
    table[length].symbol += 257;
  }
  table[kMaxMatch] = {285, 0, 0};
  return table;
}();

constexpr Slot distanceSlot(unsigned distance) { return slotFor(distance - 1, 2); }

std::uint32_t load32(const std::uint8_t *at) {
  std::uint32_t value;
  std::memcpy(&value, at, sizeof value);
  return value;
}

std::uint64_t load64(const std::uint8_t *at) {
  std::uint64_t value;
  std::memcpy(&value, at, sizeof value);
  return value;
}

/// How many of up to `limit` bytes at `a` and `b` agree.
std::size_t agreeing(const std::uint8_t *a, const std::uint8_t *b, std::size_t limit) {
  std::size_t count = 0;
  for (; count + 8 <= limit; count += 8)
    if (const std::uint64_t differ = load64(a + count) ^ load64(b + count))
      return count + std::size_t(std::countr_zero(differ)) / 8;
  while (count < limit && a[count] == b[count])
    ++count;
  return count;
}

void findMatches(std::span<const std::uint8_t> input, std::size_t rowBytes,
                 std::vector<Sequence> &sequences) {
  // Where each hash was last seen, plus one; 0 for never.
  std::array<std::uint32_t, 1U << kHashBits> seen{};
  const auto slotAt = [&](std::size_t at) -> std::uint32_t & {
    return seen[(load32(input.data() + at) * 0x9E3779B1U) >> (32 - kHashBits)];
  };
  const std::size_t size = input.size();
  std::size_t at = 0;
  std::size_t pending = 0; // where the literals not yet in a sequence start
  while (at + 8 <= size) {
    // Two places to look: where these bytes were last seen, and right above
    // them, since rows resemble the one before.
    const std::uint32_t wanted = load32(input.data() + at);
    const std::size_t from = std::exchange(slotAt(at), std::uint32_t(at + 1));
    std::size_t distance = 0;
    std::size_t length = 0;
    if (from != 0 && at - (from - 1) <= kWindow && load32(input.data() + from - 1) == wanted) {
      distance = at - (from - 1);
      length = agreeing(input.data() + from - 1, input.data() + at, size - at);
    }
    if (at >= rowBytes && rowBytes <= kWindow && distance != rowBytes &&
        load32(input.data() + at - rowBytes) == wanted) {
      const std::size_t above =
          agreeing(input.data() + at - rowBytes, input.data() + at, size - at);
      if (above >= length) {
        distance = rowBytes;
        length = above;
      }
    }
    // A short match far away takes more bits than the bytes it stands for.
    if (length < kMinMatch + (distance > 64 ? 1 : 0) + (distance > 1024 ? 2 : 0)) {
      // Steps grow over bytes nothing matches, such as a photo's noise.
      at += 1 + ((at - pending) >> 6);
      continue;
    }
    while (at > pending && at > distance && input[at - 1] == input[at - distance - 1]) {
      --at;
      ++length;
    }
    std::uint32_t literals = std::uint32_t(at - pending);
    at += length;
    // Flat areas run far past the longest match deflate can name.
    while (length >= kMinMatch) {
      const std::size_t part = std::min(length, kMaxMatch);
      sequences.push_back({std::exchange(literals, 0U), std::uint16_t(part),
                           std::uint16_t(distance - 1)});
      length -= part;
    }
    at -= length;
    pending = at;
    if (at + 8 <= size)
      for (std::size_t back = std::min<std::size_t>(at, 4); back > 0; --back)
        slotAt(at - back) = std::uint32_t(at - back + 1);
  }
  sequences.push_back({std::uint32_t(size - pending), 0, 0});
}

/// Huffman code lengths of at most `limit` bits for `counts`; 0 for a symbol
/// that never occurs.
template <std::size_t N>
std::array<std::uint8_t, N> codeLengths(const std::array<std::uint32_t, N> &counts, int limit) {
  std::array<std::uint8_t, N> lengths{};
  std::array<std::uint16_t, N> order;
  std::size_t used = 0;
  for (std::size_t symbol = 0; symbol < N; ++symbol)
    if (counts[symbol])
      order[used++] = std::uint16_t(symbol);
  if (used == 0)
    return lengths;
  if (used == 1) {
    // Decoders want a complete code or a single one-bit one.
    lengths[order[0]] = 1;
    return lengths;
  }
  std::sort(order.begin(), order.begin() + used, [&](auto a, auto b) {
    return counts[a] != counts[b] ? counts[a] < counts[b] : a < b;
  });

  // The two lightest nodes join until one is left. Joined nodes come out in
  // order of weight, so two queues stand in for a heap.
  std::array<std::uint64_t, 2 * N> weight;
  std::array<std::uint16_t, 2 * N> parent;
  for (std::size_t leaf = 0; leaf < used; ++leaf)
    weight[leaf] = counts[order[leaf]];
  std::size_t leaf = 0;
  std::size_t joined = used;
  const std::size_t root = 2 * used - 2;
  for (std::size_t node = used; node <= root; ++node) {
    const auto lightest = [&] {
      return leaf < used && (joined >= node || weight[leaf] <= weight[joined]) ? leaf++ : joined++;
    };
    const std::size_t a = lightest();
    const std::size_t b = lightest();
    weight[node] = weight[a] + weight[b];
    parent[a] = parent[b] = std::uint16_t(node);
  }
  std::array<std::uint16_t, 2 * N> depth;
  std::array<std::uint32_t, 32> atDepth{};
  depth[root] = 0;
  for (std::size_t node = root; node-- > 0;) {
    depth[node] = std::uint16_t(depth[parent[node]] + 1);
    if (node < used)
      ++atDepth[std::min<int>(depth[node], limit)];
  }
  // Codes cut down to the limit take more than their share of the code
  // space: lengthen the longest shorter ones until all of them fit.
  std::uint64_t space = 0;
  for (int bits = 1; bits <= limit; ++bits)
    space += std::uint64_t(atDepth[bits]) << (limit - bits);
  while (space > (std::uint64_t(1) << limit)) {
    int bits = limit - 1;
    while (atDepth[bits] == 0)
      --bits;
    --atDepth[bits];
    atDepth[bits + 1] += 2;
    --atDepth[limit];
    --space;
  }
  // The rarest symbols get the longest codes.
  std::size_t next = 0;
  for (int bits = limit; bits > 0; --bits)
    for (std::uint32_t n = atDepth[bits]; n > 0; --n)
      lengths[order[next++]] = std::uint8_t(bits);
  return lengths;
}

/// The canonical codes for `lengths`, bit-reversed as deflate writes them.
template <std::size_t N>
std::array<Code, N> codesFor(const std::array<std::uint8_t, N> &lengths) {
  std::array<std::uint32_t, 17> next{};
  for (const std::uint8_t bits : lengths)
    if (bits)
      ++next[bits + 1];
  for (std::size_t bits = 2; bits < next.size(); ++bits)
    next[bits] = (next[bits] + next[bits - 1]) << 1;
  std::array<Code, N> codes;
  for (std::size_t symbol = 0; symbol < N; ++symbol) {
    const int bits = lengths[symbol];
    if (!bits)
      continue;
    std::uint32_t code = next[bits]++;
    std::uint32_t reversed = 0;
    for (int bit = 0; bit < bits; ++bit, code >>= 1)
      reversed = (reversed << 1) | (code & 1);
    codes[symbol] = {reversed, std::uint32_t(bits)};
  }
  return codes;
}

/// Writes bits, least significant first. The caller reserves the space.
class BitWriter {
public:
  explicit BitWriter(std::uint8_t *at) : at_(at) {}
  /// At most 56 bits between two flushes.
  void put(std::uint64_t bits, std::uint32_t count) {
    pending_ |= bits << count_;
    count_ += count;
  }
  void put(Code code) { put(code.bits, code.count); }
  void flush() {
    std::memcpy(at_, &pending_, sizeof pending_);
    at_ += count_ >> 3;
    pending_ >>= count_ & ~7U;
    count_ &= 7;
  }
  /// Pads to a whole byte and returns the end of what was written.
  std::uint8_t *finish() {
    count_ = (count_ + 7) & ~7U;
    flush();
    return at_;
  }

private:
  std::uint8_t *at_;
  std::uint64_t pending_ = 0;
  std::uint32_t count_ = 0;
};

/// The code lengths of a block, as its header spells them: runs become the
/// symbols 16 (repeat), 17 and 18 (zeros).
struct HeaderSymbol {
  std::uint8_t symbol;
  std::uint8_t extra;
};
constexpr std::array<std::uint8_t, 19> kHeaderExtraBits{0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                                        0, 0, 0, 0, 0, 0, 2, 3, 7};
constexpr std::array<std::uint8_t, 19> kHeaderOrder{16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                                    11, 4,  12, 3, 13, 2, 14, 1, 15};

std::vector<HeaderSymbol> headerSymbols(std::span<const std::uint8_t> lengths) {
  std::vector<HeaderSymbol> symbols;
  symbols.reserve(lengths.size());
  for (std::size_t at = 0; at < lengths.size();) {
    const std::uint8_t value = lengths[at];
    std::size_t run = 1;
    while (at + run < lengths.size() && lengths[at + run] == value)
      ++run;
    at += run;
    if (value != 0) {
      symbols.push_back({value, 0});
      --run;
    }
    while (run >= 3) {
      const std::size_t most = value ? 6 : run >= 11 ? 138 : 10;
      const std::size_t part = std::min(run, most);
      symbols.push_back(value       ? HeaderSymbol{16, std::uint8_t(part - 3)}
                        : part >= 11 ? HeaderSymbol{18, std::uint8_t(part - 11)}
                                     : HeaderSymbol{17, std::uint8_t(part - 3)});
      run -= part;
    }
    for (; run > 0; --run)
      symbols.push_back({value, 0});
  }
  return symbols;
}

/// `input` as it is, for a strip compression would only make longer.
void storeStrip(std::span<const std::uint8_t> input, bool last, std::vector<std::uint8_t> &output) {
  do {
    const std::size_t part = std::min(input.size(), kMaxStored);
    const auto length = std::uint16_t(part);
    const auto check = std::uint16_t(~length);
    output.push_back(last && part == input.size());
    for (const std::uint16_t field : {length, check}) {
      output.push_back(std::uint8_t(field));
      output.push_back(std::uint8_t(field >> 8));
    }
    output.insert(output.end(), input.begin(), input.begin() + std::ptrdiff_t(part));
    input = input.subspan(part);
  } while (!input.empty());
}
} // namespace

void deflateStrip(std::span<const std::uint8_t> input, std::size_t rowBytes, bool last,
                  std::vector<std::uint8_t> &output) {
  thread_local std::vector<Sequence> sequences;
  sequences.clear();
  findMatches(input, rowBytes, sequences);

  std::array<std::uint32_t, kLiterals> literalCounts{};
  std::array<std::uint32_t, kDistances> distanceCounts{};
  literalCounts[kEndOfBlock] = 1;
  const std::uint8_t *at = input.data();
  for (const Sequence &sequence : sequences) {
    for (const std::uint8_t *end = at + sequence.literals; at != end; ++at)
      ++literalCounts[*at];
    if (sequence.length) {
      ++literalCounts[kLengthSlots[sequence.length].symbol];
      ++distanceCounts[distanceSlot(sequence.distance + 1U).symbol];
      at += sequence.length;
    }
  }
  const auto literalLengths = codeLengths(literalCounts, kLiteralBits);
  auto distanceLengths = codeLengths(distanceCounts, kDistanceBits);
  // A block names at least one distance, used or not.
  if (std::ranges::all_of(distanceLengths, [](auto bits) { return bits == 0; }))
    distanceLengths[0] = 1;

  std::array<std::uint8_t, kLiterals + kDistances> described;
  int literalCodes = kLiterals;
  while (literalCodes > 257 && literalLengths[std::size_t(literalCodes - 1)] == 0)
    --literalCodes;
  int distanceCodes = kDistances;
  while (distanceCodes > 1 && distanceLengths[std::size_t(distanceCodes - 1)] == 0)
    --distanceCodes;
  std::copy_n(literalLengths.begin(), literalCodes, described.begin());
  std::copy_n(distanceLengths.begin(), distanceCodes, described.begin() + literalCodes);
  const auto header =
      headerSymbols(std::span(described).first(std::size_t(literalCodes + distanceCodes)));
  std::array<std::uint32_t, 19> headerCounts{};
  for (const HeaderSymbol &entry : header)
    ++headerCounts[entry.symbol];
  const auto headerLengths = codeLengths(headerCounts, kLengthCodeBits);
  int headerCodes = 19;
  while (headerCodes > 4 && headerLengths[kHeaderOrder[std::size_t(headerCodes - 1)]] == 0)
    --headerCodes;

  std::uint64_t bits = 3 + 14 + 3 * std::uint64_t(headerCodes);
  for (std::size_t symbol = 0; symbol < headerCounts.size(); ++symbol)
    bits += std::uint64_t(headerCounts[symbol]) * (headerLengths[symbol] + kHeaderExtraBits[symbol]);
  for (std::size_t symbol = 0; symbol < literalCounts.size(); ++symbol)
    bits += std::uint64_t(literalCounts[symbol]) * literalLengths[symbol];
  for (std::size_t symbol = 0; symbol < distanceCounts.size(); ++symbol)
    bits += std::uint64_t(distanceCounts[symbol]) *
            (distanceLengths[symbol] + (symbol < 4 ? 0 : symbol / 2 - 1));
  for (std::size_t symbol = 265; symbol < 285; ++symbol)
    bits += std::uint64_t(literalCounts[symbol]) * ((symbol - 261) / 4);
  if (bits / 8 >= input.size())
    return storeStrip(input, last, output);

  const std::size_t before = output.size();
  // The codes, the empty block that ends the strip, and one write's overrun.
  output.resize(before + std::size_t(bits / 8) + 24);
  BitWriter writer(output.data() + before);
  writer.put(last ? 1 : 0, 1);
  writer.put(2, 2);
  writer.put(std::uint64_t(literalCodes - 257), 5);
  writer.put(std::uint64_t(distanceCodes - 1), 5);
  writer.put(std::uint64_t(headerCodes - 4), 4);
  writer.flush();
  for (int index = 0; index < headerCodes; ++index) {
    writer.put(headerLengths[kHeaderOrder[std::size_t(index)]], 3);
    writer.flush();
  }
  const auto headerCode = codesFor(headerLengths);
  for (const HeaderSymbol &entry : header) {
    writer.put(headerCode[entry.symbol]);
    writer.put(entry.extra, kHeaderExtraBits[entry.symbol]);
    writer.flush();
  }

  const auto literalCode = codesFor(literalLengths);
  const auto distanceCode = codesFor(distanceLengths);
  // Each match length with its extra bits already behind its code.
  std::array<Code, kMaxMatch + 1> lengthCode;
  for (std::size_t length = kMinMatch; length <= kMaxMatch; ++length) {
    const Slot &slot = kLengthSlots[length];
    const Code code = literalCode[slot.symbol];
    lengthCode[length] = {code.bits | (std::uint32_t(slot.extra) << code.count),
                          code.count + slot.extraBits};
  }
  at = input.data();
  for (const Sequence &sequence : sequences) {
    const std::uint8_t *end = at + sequence.literals;
    for (; end - at >= 4; at += 4) {
      writer.put(literalCode[at[0]]);
      writer.put(literalCode[at[1]]);
      writer.put(literalCode[at[2]]);
      writer.put(literalCode[at[3]]);
      writer.flush();
    }
    for (; at != end; ++at)
      writer.put(literalCode[*at]);
    writer.flush();
    if (!sequence.length)
      continue;
    const Slot slot = distanceSlot(sequence.distance + 1U);
    writer.put(lengthCode[sequence.length]);
    writer.put(distanceCode[slot.symbol]);
    writer.put(slot.extra, slot.extraBits);
    writer.flush();
    at += sequence.length;
  }
  writer.put(literalCode[kEndOfBlock]);
  writer.flush();
  if (!last) {
    // An empty stored block, which ends on a whole byte.
    writer.put(0, 3);
    std::uint8_t *end = writer.finish();
    constexpr std::array<std::uint8_t, 4> kEmpty{0x00, 0x00, 0xFF, 0xFF};
    end = std::ranges::copy(kEmpty, end).out;
    output.resize(std::size_t(end - output.data()));
  } else {
    output.resize(std::size_t(writer.finish() - output.data()));
  }
}
