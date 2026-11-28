#pragma once

#include <array>
#include <cstdint>
#include <fstream>
#include <span>
#include <vector>

// Read-only GameCube RVZ access, with a single decompressed group cached.
class RvzDisc {
public:
    bool open(const char* path);
    bool read(std::uint64_t offset, std::span<std::uint8_t> output);
    std::uint64_t size() const { return discBytes_; }

private:
    struct Region {
        std::uint64_t start;
        std::uint64_t end;
        std::uint32_t group;
    };
    struct Group {
        std::uint64_t offset;
        std::uint32_t stored;
        std::uint32_t packed;
    };

    bool readFile(std::uint64_t offset, std::span<std::uint8_t> output);
    bool readStored(std::uint64_t offset, std::uint32_t stored, bool compressed,
                    std::span<std::uint8_t> output);
    bool loadGroup(std::uint32_t index, std::uint64_t discOffset, std::size_t bytes);

    std::ifstream file_;
    std::uint64_t fileBytes_ = 0;
    std::uint64_t discBytes_ = 0;
    std::uint32_t chunkBytes_ = 0;
    bool compressed_ = false;
    std::array<std::uint8_t, 128> discHeader_{};
    std::vector<Region> regions_;
    std::vector<Group> groups_;
    std::vector<std::uint8_t> unpacked_;
    std::vector<std::uint8_t> packed_;
    std::vector<std::uint8_t> stored_;
    std::uint64_t cachedOffset_ = UINT64_MAX;
    std::uint32_t cachedGroup_ = UINT32_MAX;
};
