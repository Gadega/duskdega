#include "gamecube_disc.hpp"

#include <algorithm>
#include <cstring>

namespace {
constexpr std::size_t EntryBytes = 12;
constexpr std::size_t MaxFstBytes = 16 * 1024 * 1024;

std::uint32_t word(std::span<const std::uint8_t> bytes, std::size_t offset) {
    std::uint32_t value = 0;
    for (const auto byte : bytes.subspan(offset, 4)) {
        value = (value << 8) | byte;
    }
    return value;
}

char lowerAscii(char c) {
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

bool sameName(std::string_view first, std::string_view second) {
    if (first.size() != second.size()) {
        return false;
    }
    for (std::size_t i = 0; i < first.size(); ++i) {
        if (lowerAscii(first[i]) != lowerAscii(second[i])) {
            return false;
        }
    }
    return true;
}
}

bool GameCubeDisc::open(const char* path) {
    entries_.clear();
    names_.clear();
    std::array<std::uint8_t, 0x430> header{};
    if (!image_.open(path) || !image_.read(0, header) || word(header, 0x1c) != 0xc2339f3d) {
        return false;
    }
    const auto fstOffset = word(header, 0x424);
    const auto fstSize = word(header, 0x428);
    if (fstSize < EntryBytes || fstSize > MaxFstBytes || fstOffset > image_.size() ||
        fstSize > image_.size() - fstOffset) {
        return false;
    }

    std::vector<std::uint8_t> fst(fstSize);
    if (!image_.read(fstOffset, fst)) {
        return false;
    }
    const auto count = word(fst, 8);
    if (word(fst, 0) != 0x01000000 || word(fst, 4) != 0 || count == 0 || count > fst.size() / EntryBytes) {
        return false;
    }
    const auto names = std::span{fst}.subspan(count * EntryBytes);
    std::vector<Entry> entries{{0, 0, count, 0, true}};
    entries.reserve(count);
    std::vector<std::uint32_t> parents{0};
    for (std::uint32_t i = 1; i < count; ++i) {
        while (i >= entries[parents.back()].sizeOrEnd) {
            parents.pop_back();
        }
        const auto offset = i * EntryBytes;
        const auto name = word(fst, offset);
        const auto type = name >> 24;
        const auto nameOffset = name & 0xffffff;
        const auto location = word(fst, offset + 4);
        const auto sizeOrEnd = word(fst, offset + 8);
        if (type > 1 || nameOffset >= names.size() ||
            !std::memchr(names.data() + nameOffset, 0, names.size() - nameOffset)) {
            return false;
        }
        const auto parent = parents.back();
        if (type == 1) {
            if (location != parent || sizeOrEnd <= i || sizeOrEnd > entries[parent].sizeOrEnd) {
                return false;
            }
            parents.push_back(i);
        } else if (location > image_.size() || sizeOrEnd > image_.size() - location) {
            return false;
        }
        entries.push_back({nameOffset, location, sizeOrEnd, parent, type == 1});
    }
    names_.assign(names.begin(), names.end());
    entries_ = std::move(entries);
    std::copy_n(header.begin(), discId_.size(), discId_.begin());
    return true;
}

std::optional<std::uint32_t> GameCubeDisc::findEntry(std::string_view path) const {
    if (entries_.empty()) {
        return std::nullopt;
    }
    if (path.starts_with('/')) {
        path.remove_prefix(1);
    }
    std::uint32_t parent = 0;
    while (!path.empty()) {
        const auto separator = path.find('/');
        const auto component = path.substr(0, separator);
        if (component.empty()) {
            return std::nullopt;
        }
        const auto end = entries_[parent].sizeOrEnd;
        auto index = parent + 1;
        while (index < end && !sameName(component, names_.data() + entries_[index].nameOffset)) {
            const auto& entry = entries_[index];
            index = entry.directory ? entry.sizeOrEnd : index + 1;
        }
        if (index == end) {
            return std::nullopt;
        }
        const auto& entry = entries_[index];
        if (separator == std::string_view::npos) {
            return index;
        }
        if (!entry.directory) {
            return std::nullopt;
        }
        parent = index;
        path.remove_prefix(separator + 1);
    }
    return parent;
}

std::optional<GameCubeDisc::File> GameCubeDisc::fileAt(std::uint32_t index) const {
    if (index >= entries_.size() || entries_[index].directory) {
        return std::nullopt;
    }
    const auto& entry = entries_[index];
    return File{entry.location, entry.sizeOrEnd};
}

std::optional<std::string> GameCubeDisc::pathAt(std::uint32_t index) const {
    if (index >= entries_.size()) {
        return std::nullopt;
    }
    std::string path;
    for (; index != 0; index = entries_[index].parent) {
        path.insert(0, nameAt(index));
        path.insert(0, 1, '/');
    }
    return path.empty() ? "/" : path;
}

std::optional<std::uint32_t> GameCubeDisc::directoryEnd(std::uint32_t index) const {
    if (index >= entries_.size() || !entries_[index].directory) {
        return std::nullopt;
    }
    return entries_[index].sizeOrEnd;
}

const char* GameCubeDisc::nameAt(std::uint32_t index) const {
    return index > 0 && index < entries_.size() ? names_.data() + entries_[index].nameOffset : nullptr;
}

bool GameCubeDisc::read(const File& file, std::uint32_t offset, std::span<std::uint8_t> output) {
    return offset <= file.size && output.size() <= file.size - offset &&
           image_.read(static_cast<std::uint64_t>(file.offset) + offset, output);
}
