#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "rvz_disc.hpp"

class GameCubeDisc {
public:
    struct File {
        std::uint32_t offset;
        std::uint32_t size;
    };

    bool open(const char* path);
    std::optional<std::uint32_t> findEntry(std::string_view path) const;
    std::optional<File> fileAt(std::uint32_t entry) const;
    std::optional<std::string> pathAt(std::uint32_t entry) const;
    std::optional<std::uint32_t> directoryEnd(std::uint32_t entry) const;
    const char* nameAt(std::uint32_t entry) const;
    bool read(const File& file, std::uint32_t offset, std::span<std::uint8_t> output);
    std::size_t entryCount() const { return entries_.size(); }
    const std::array<std::uint8_t, 32>& discId() const { return discId_; }

private:
    struct Entry {
        std::uint32_t nameOffset;
        std::uint32_t location;
        std::uint32_t sizeOrEnd;
        std::uint32_t parent;
        bool directory;
    };

    RvzDisc image_;
    std::vector<Entry> entries_;
    std::vector<char> names_;
    std::array<std::uint8_t, 32> discId_{};
};
