#include "rvz_disc.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

#include <zstd.h>

namespace {
constexpr std::uint32_t SectorBytes = 0x8000;
constexpr std::uint32_t ChunkLimit = 16 * 1024 * 1024;
constexpr std::uint32_t Flag = 0x80000000;
constexpr std::uint32_t TableLimit = 1024 * 1024;

std::uint64_t bigEndian(std::span<const std::uint8_t> bytes) {
    std::uint64_t value = 0;
    for (const auto byte : bytes) {
        value = (value << 8) | byte;
    }
    return value;
}

std::uint32_t word(std::span<const std::uint8_t> bytes, std::size_t offset) {
    return bigEndian(bytes.subspan(offset, 4));
}

std::uint64_t longWord(std::span<const std::uint8_t> bytes, std::size_t offset) {
    return bigEndian(bytes.subspan(offset, 8));
}

void expandPadding(std::span<const std::uint8_t> seed, std::uint64_t offset, std::span<std::uint8_t> output) {
    std::array<std::uint32_t, 521> state{};
    for (std::size_t i = 0; i < 17; ++i) {
        state[i] = word(seed, i * 4);
    }
    for (std::size_t i = 17; i < state.size(); ++i) {
        state[i] = (state[i - 17] << 23) ^ (state[i - 16] >> 9) ^ state[i - 1];
    }
    const auto advance = [&] {
        for (std::size_t i = 0; i < state.size(); ++i) {
            state[i] ^= state[(i + state.size() - 32) % state.size()];
        }
    };
    for (int i = 0; i < 4; ++i) {
        advance();
    }

    std::size_t skip = offset % SectorBytes;
    constexpr std::size_t StateBytes = 521 * 4;
    while (skip >= StateBytes) {
        advance();
        skip -= StateBytes;
    }
    constexpr std::array shifts{24, 18, 8, 0};
    for (auto& byte : output) {
        if (skip == StateBytes) {
            advance();
            skip = 0;
        }
        byte = static_cast<std::uint8_t>(state[skip / 4] >> shifts[skip % 4]);
        ++skip;
    }
}

bool unpack(std::span<const std::uint8_t> input, std::uint64_t offset, std::span<std::uint8_t> output) {
    while (!input.empty()) {
        if (input.size() < 4) {
            return false;
        }
        const auto entry = word(input, 0);
        const auto bytes = entry & ~Flag;
        const bool padding = (entry & Flag) != 0;
        const auto encoded = padding ? 68u : bytes;
        input = input.subspan(4);
        if (bytes > output.size() || encoded > input.size()) {
            return false;
        }
        if (padding) {
            expandPadding(input.first(encoded), offset, output.first(bytes));
        } else {
            std::copy_n(input.begin(), bytes, output.begin());
        }
        input = input.subspan(encoded);
        output = output.subspan(bytes);
        offset += bytes;
    }
    return output.empty();
}
}

bool RvzDisc::open(const char* path) {
    *this = RvzDisc{};
    file_.open(path, std::ios::binary | std::ios::ate);
    const auto length = file_.tellg();
    if (length < 72) {
        return false;
    }
    fileBytes_ = static_cast<std::uint64_t>(length);
    std::array<std::uint8_t, 72> header{};
    std::array<std::uint8_t, 213> metadata{};
    if (!readFile(0, header) || word(header, 0) != 0x52565a01 ||
        word(header, 8) > 0x01000000 || word(header, 12) < metadata.size() ||
        longWord(header, 44) != fileBytes_ || !readFile(header.size(), metadata)) {
        return false;
    }

    const auto discBytes = longWord(header, 36);
    const auto compression = word(metadata, 4);
    chunkBytes_ = word(metadata, 12);
    if (word(metadata, 0) != 1 || word(metadata, 144) != 0 || (compression != 0 && compression != 5) ||
        chunkBytes_ < SectorBytes || chunkBytes_ > ChunkLimit ||
        (chunkBytes_ < 0x200000 ? !std::has_single_bit(chunkBytes_) : chunkBytes_ % 0x200000 != 0) ||
        discBytes < discHeader_.size()) {
        return false;
    }
    compressed_ = compression == 5;
    std::copy_n(metadata.begin() + 16, discHeader_.size(), discHeader_.begin());

    const auto regionCount = word(metadata, 180);
    const auto groupCount = word(metadata, 196);
    const auto regionStoredBytes = word(metadata, 192);
    const auto groupStoredBytes = word(metadata, 208);
    if (regionCount == 0 || regionCount > TableLimit / 24 || groupCount == 0 || groupCount > TableLimit / 12 ||
        regionStoredBytes > TableLimit || groupStoredBytes > TableLimit) {
        return false;
    }
    std::vector<std::uint8_t> regionTable(regionCount * 24);
    std::vector<std::uint8_t> groupTable(groupCount * 12);
    if (!readStored(longWord(metadata, 184), regionStoredBytes, compressed_, regionTable) ||
        !readStored(longWord(metadata, 200), groupStoredBytes, compressed_, groupTable)) {
        return false;
    }

    std::uint64_t expected = discHeader_.size();
    for (std::size_t i = 0; i < regionTable.size(); i += 24) {
        const auto start = longWord(regionTable, i);
        const auto bytes = longWord(regionTable, i + 8);
        const auto group = word(regionTable, i + 16);
        const auto count = word(regionTable, i + 20);
        if (start != expected || start > discBytes || bytes == 0 || bytes > discBytes - start ||
            group > groupCount || count > groupCount - group) {
            return false;
        }
        const auto aligned = start - start % SectorBytes;
        const auto covered = bytes + start - aligned;
        if (count != (covered - 1) / chunkBytes_ + 1) {
            return false;
        }
        expected = start + bytes;
        regions_.push_back({aligned, expected, group});
    }
    if (expected != discBytes) {
        return false;
    }
    for (std::size_t i = 0; i < groupTable.size(); i += 12) {
        groups_.push_back({static_cast<std::uint64_t>(word(groupTable, i)) * 4,
                           word(groupTable, i + 4), word(groupTable, i + 8)});
    }
    discBytes_ = discBytes;
    return true;
}

bool RvzDisc::readFile(std::uint64_t offset, std::span<std::uint8_t> output) {
    if (offset > fileBytes_ || output.size() > fileBytes_ - offset) {
        return false;
    }
    file_.clear();
    file_.seekg(static_cast<std::streamoff>(offset));
    return static_cast<bool>(file_.read(reinterpret_cast<char*>(output.data()), output.size()));
}

bool RvzDisc::readStored(std::uint64_t offset, std::uint32_t stored, bool compressed,
                         std::span<std::uint8_t> output) {
    if (!compressed) {
        return stored == output.size() && readFile(offset, output);
    }
    stored_.resize(stored);
    if (!readFile(offset, stored_)) {
        return false;
    }
    const auto size = ZSTD_decompress(output.data(), output.size(), stored_.data(), stored_.size());
    return !ZSTD_isError(size) && size == output.size();
}

bool RvzDisc::loadGroup(std::uint32_t index, std::uint64_t discOffset, std::size_t bytes) {
    if (discOffset == cachedOffset_ && index == cachedGroup_ && bytes == unpacked_.size()) {
        return true;
    }
    cachedOffset_ = UINT64_MAX;
    const auto& group = groups_[index];
    const auto stored = group.stored & ~Flag;
    const bool compressed = (group.stored & Flag) != 0;
    if ((compressed && !compressed_) || stored > bytes * 2 || group.packed > bytes * 2 ||
        group.offset > fileBytes_ || stored > fileBytes_ - group.offset) {
        return false;
    }

    unpacked_.resize(bytes);
    if (stored == 0) {
        std::fill(unpacked_.begin(), unpacked_.end(), 0);
    } else if (group.packed != 0) {
        packed_.resize(group.packed);
        if (!readStored(group.offset, stored, compressed, packed_) || !unpack(packed_, discOffset, unpacked_)) {
            return false;
        }
    } else if (!readStored(group.offset, stored, compressed, unpacked_)) {
        return false;
    }
    cachedOffset_ = discOffset;
    cachedGroup_ = index;
    return true;
}

bool RvzDisc::read(std::uint64_t offset, std::span<std::uint8_t> output) {
    if (discBytes_ == 0 || offset > discBytes_ || output.size() > discBytes_ - offset) {
        return false;
    }
    if (offset < discHeader_.size()) {
        const auto bytes = std::min<std::size_t>(output.size(), discHeader_.size() - offset);
        std::copy_n(discHeader_.begin() + offset, bytes, output.begin());
        output = output.subspan(bytes);
        offset += bytes;
    }
    while (!output.empty()) {
        const auto region = std::upper_bound(regions_.begin(), regions_.end(), offset,
                                             [](auto position, const auto& entry) { return position < entry.end; });
        const auto group = (offset - region->start) / chunkBytes_;
        const auto groupOffset = region->start + group * chunkBytes_;
        const auto groupBytes = std::min<std::uint64_t>(chunkBytes_, region->end - groupOffset);
        if (!loadGroup(region->group + group, groupOffset, groupBytes)) {
            return false;
        }
        const auto inGroup = offset - groupOffset;
        const auto bytes = std::min<std::size_t>(output.size(), groupBytes - inGroup);
        std::copy_n(unpacked_.begin() + inGroup, bytes, output.begin());
        output = output.subspan(bytes);
        offset += bytes;
    }
    return true;
}
