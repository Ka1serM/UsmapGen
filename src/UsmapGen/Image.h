#pragma once

#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "UsmapGen/UsmapGen.h"
#include "UsmapGen/Version.h"

namespace UsmapGen {

struct Section {
    std::uint64_t address = 0;
    std::uint32_t virtualSize = 0;
    std::uint32_t fileOffset = 0;
    std::uint32_t fileSize = 0;
    bool executable = false;
    bool writable = false;

    bool contains(std::uint64_t at) const { return at >= address && at < address + virtualSize; }
};

class Image {
public:
    explicit Image(const Source& source);
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;

    std::expected<void, Error> open();

    std::optional<FileVersion> readFileVersion();

    const Section& getCode() const { return code; }
    const Section& getReadOnlyData() const { return readOnlyData; }
    const Section& getData() const { return data; }
    std::uint64_t getEntryPoint() const { return entryPoint; }
    bool isCode(std::uint64_t address) const { return address && code.contains(address); }
    bool hasMovedCode() const { return movedCode; }
    bool isElf() const { return elf; }
    std::uint64_t getStackCheckFailureSlot() const { return stackCheckFailureSlot; }
    const std::vector<std::uint64_t>& getElfInitializers() const { return elfInitializers; }
    bool hasAdditionalCode() const {
        return std::ranges::any_of(sections, [&](const Section& section) {
            return section.executable && section.address != code.address && section.fileSize != 0;
        });
    }
    const Section* instructionSection(std::uint64_t address) const {
        const Section* section = code.contains(address) ? &code : findSection(address);
        if (!section || (section != &code && !section->executable) || address - section->address >= section->fileSize)
            return nullptr;
        return section;
    }
    bool isData(std::uint64_t address) const { return isReadOnlyData(address) || isWritableData(address); }
    bool isWritableData(std::uint64_t address) const {
        if (!elf) return data.contains(address);
        const auto* segment = findSection(address);
        return segment && segment->writable;
    }
    bool isReadOnlyData(std::uint64_t address) const { return address && readOnlyData.contains(address); }

    void read(std::uint64_t address, std::span<std::byte> out);
    template <class T>
    T read(std::uint64_t address) {
        std::byte bytes[sizeof(T)];
        read(address, bytes);
        T value;
        std::memcpy(&value, bytes, sizeof(T));
        return value;
    }
    std::string readUtf8(std::uint64_t address);
    std::string readUtf16(std::uint64_t address);
    bool startsWithUtf16(std::uint64_t address, std::u16string_view prefix);

    void write(std::uint64_t address, std::span<const std::byte> bytes);

    bool isFunctionStart(std::uint64_t address);
    bool hasRelocations() const { return relocationsSize != 0; }
    std::optional<std::uint64_t> findFunction(std::uint64_t address);
    std::vector<std::uint64_t> readPointerSlots(const Section& section);

    //! Visits a section in chunks: `visit(address, bytes, positions)` gets `bytes` that extend past the first `positions` bytes by `overlap`, so a pattern that starts at a position lies inside them.
    template <class Visit>
    void scan(const Section& section, std::size_t overlap, Visit visit);

    const std::optional<Error>& getError() const { return error; }
    void fail(std::string message);

private:
    bool elf = false;
    bool movedCode = false;
    std::uint64_t stackCheckFailureSlot = 0;
    std::vector<std::uint64_t> elfInitializers;
    std::optional<FileVersion> readElfVersion();
    std::expected<void, Error> openElf();
    void readFile(std::uint64_t offset, std::span<std::byte> out);
    void readSections(std::uint64_t address, std::span<std::byte> out);
    void applyWrites(std::uint64_t address, std::span<std::byte> out) const;
    std::span<const std::byte> loadPage(std::uint64_t page);
    const Section* findSection(std::uint64_t address) const;

    const Source& source;
    std::span<const std::byte> fileBytes;
    std::uint64_t base = 0;
    std::vector<Section> sections;
    Section code;
    Section readOnlyData;
    Section data;
    std::uint64_t functionTable = 0;
    std::uint32_t functionCount = 0;
    std::uint64_t entryPoint = 0;
    std::uint32_t resourceRva = 0;
    std::uint32_t resourceSize = 0;
    std::uint64_t relocations = 0;
    std::uint32_t relocationsSize = 0;
    std::unordered_map<std::uint64_t, std::size_t> writtenPageOffsets;
    std::vector<std::byte> writtenPages;

    std::vector<std::byte> pages;
    std::vector<std::uint32_t> slotOfPage;
    std::vector<std::uint64_t> pageOfSlot;
    std::vector<std::uint8_t> recentlyUsed;
    std::uint32_t usedSlots = 0;
    std::uint32_t clockHand = 0;

    std::optional<Error> error;
};

template <class Visit>
void Image::scan(const Section& section, const std::size_t overlap, Visit visit) {
    constexpr std::size_t chunk = 1 << 20;
    const std::uint64_t end = section.address + section.virtualSize;
    std::uint64_t at = section.address;
    //! A section in memory is visited in place unless a write changed it; the last bytes of its file data are copied, since a pattern may continue into the zero-initialized rest.
    const std::size_t fileEnd = std::min(section.fileSize, section.virtualSize);
    if (!fileBytes.empty() && (writtenPageOffsets.empty() || !data.contains(section.address)) && fileEnd > overlap && section.fileOffset + std::uint64_t(fileEnd) <= fileBytes.size()) {
        visit(at, fileBytes.subspan(section.fileOffset, fileEnd), fileEnd - overlap);
        at += fileEnd - overlap;
    }
    std::vector<std::byte> buffer;
    for (; at < end && !error; at += chunk) {
        const std::size_t size = std::size_t(std::min<std::uint64_t>(chunk + overlap, end - at));
        buffer.resize(size);
        read(at, buffer);
        visit(at, std::span<const std::byte>(buffer), std::min(chunk, size));
    }
}

}
