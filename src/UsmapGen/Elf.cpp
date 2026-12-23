#include "UsmapGen/Image.h"

namespace UsmapGen {

namespace {

struct Header {
    unsigned char ident[16];
    std::uint16_t type, machine;
    std::uint32_t version;
    std::uint64_t entry, programs, sections;
    std::uint32_t flags;
    std::uint16_t size, stride, count, sectionStride, sectionCount, names;
};

struct Program {
    std::uint32_t type, flags;
    std::uint64_t offset, address, physical, fileSize, size, alignment;
};

struct Relocation {
    std::uint64_t address, info, addend;
};

//! Android packed RELA groups share offsets, symbol indices or addend deltas.
template<class Apply>
bool unpack(std::span<const std::byte> bytes, Apply apply) {
    if (bytes.size() < 4 || std::memcmp(bytes.data(), "APS2", 4))
        return false;
    bytes = bytes.subspan(4);
    bool valid = true;
    const auto sleb = [&]() -> std::uint64_t {
        std::uint64_t value = 0;
        for (unsigned shift = 0; shift < 64 && !bytes.empty(); shift += 7) {
            const auto part = std::to_integer<unsigned>(bytes.front());
            bytes = bytes.subspan(1);
            value |= std::uint64_t(part & 127) << shift;
            if (!(part & 128)) {
                if ((part & 64) && shift < 57)
                    value |= UINT64_MAX << (shift + 7);
                return value;
            }
        }
        valid = false;
        return 0;
    };
    auto remaining = sleb();
    Relocation item{sleb(), 0, 0};
    if (remaining > 32000000)
        return false;
    while (remaining && valid) {
        const auto count = sleb();
        const auto flags = sleb();
        if (!count || count > remaining || flags > 15)
            return false;
        const auto delta = flags & 2 ? sleb() : 0;
        if (flags & 1)
            item.info = sleb();
        if (!(flags & 8))
            item.addend = 0;
        else if (flags & 4)
            item.addend += sleb();
        for (std::uint64_t i = 0; i < count; ++i) {
            item.address += flags & 2 ? delta : sleb();
            if (!(flags & 1))
                item.info = sleb();
            if ((flags & 12) == 8)
                item.addend += sleb();
            if (!valid || !apply(item))
                return false;
        }
        remaining -= count;
    }
    return valid;
}

}

//! Release builds can retain the branch literal even without a changelist.
std::optional<FileVersion> Image::readElfVersion() {
    constexpr std::u16string_view prefix = u"++UE5+Release-5.";
    const auto pattern = std::as_bytes(std::span(prefix));
    std::optional<FileVersion> version;
    bool conflict = false;
    scan(readOnlyData, pattern.size() + 4, [&](auto, auto bytes, auto positions) {
        for (std::size_t i = 0; i < positions && i + pattern.size() + 4 <= bytes.size(); ++i) {
            if (bytes[i] != pattern.front() || std::memcmp(bytes.data() + i, pattern.data(), pattern.size()))
                continue;
            char16_t suffix[2];
            std::memcpy(suffix, bytes.data() + i + pattern.size(), sizeof(suffix));
            if (suffix[0] < u'0' || suffix[0] > u'9' || (suffix[1] && suffix[1] != u'-'))
                continue;
            const FileVersion candidate{5, std::uint16_t(suffix[0] - u'0'), 0, 0};
            if (version && *version != candidate) conflict = true;
            version = candidate;
        }
    });
    return conflict ? std::nullopt : version;
}

std::expected<void, Error> Image::openElf() {
    elf = true;
    Header header{};
    const auto load = [&](std::uint64_t at, auto& value) {
        readFile(at, std::as_writable_bytes(std::span(&value, 1)));
    };
    load(0, header);
    if (error || header.ident[4] != 2 || header.ident[5] != 1 || header.machine != 183 || header.type != 3)
        return std::unexpected(Error{"Expected a little-endian ARM64 ELF shared library."});
    const auto invalid = std::unexpected(Error{"Invalid ELF program headers or dynamic tables."});
    if (header.stride != sizeof(Program) || header.programs > source.getSize() || header.count > 1024)
        return invalid;
    Program dynamic{};
    for (unsigned i = 0; i < header.count; ++i) {
        Program p{};
        load(header.programs + i * sizeof(p), p);
        if (error || p.offset > source.getSize() || p.fileSize > source.getSize() - p.offset)
            return invalid;
        if (p.type == 2)
            dynamic = p;
        if (p.type != 1 || !p.size)
            continue;
        if (p.fileSize > p.size || p.size > UINT32_MAX || p.offset > UINT32_MAX || p.address > UINT32_MAX)
            return invalid;
        Section segment{p.address, std::uint32_t(p.size), std::uint32_t(p.offset), std::uint32_t(p.fileSize), bool(p.flags & 1), bool(p.flags & 2)};
        sections.push_back(segment);
        if (segment.executable && segment.contains(0))
            readOnlyData = segment;
        auto& largest = segment.executable ? code : (p.flags & 2) ? data : readOnlyData;
        if (largest.virtualSize < p.size)
            largest = segment;
    }
    if (!code.virtualSize || !dynamic.fileSize || dynamic.fileSize > 1048576)
        return invalid;
    std::unordered_map<std::uint64_t, std::uint64_t> tags;
    for (std::uint64_t i = 0; i + 16 <= dynamic.fileSize; i += 16) {
        std::uint64_t pair[2];
        readFile(dynamic.offset + i, std::as_writable_bytes(std::span(pair)));
        if (!pair[0]) break;
        tags[pair[0]] = pair[1];
    }
    const auto range = [&](std::uint64_t at, std::uint64_t size) {
        const auto* segment = findSection(at);
        return segment && size <= segment->fileSize && at - segment->address <= segment->fileSize - size;
    };
    //! Resolve the GOT slot by symbol name. The order of PLT entries and the address of the failure handler vary between linkers.
    if (tags[20] == 7 && tags[2] && range(tags[23], tags[2]) && range(tags[5], tags[10])) {
        constexpr char failure[] = "__stack_chk_fail";
        for (std::uint64_t i = 0; i + sizeof(Relocation) <= tags[2]; i += sizeof(Relocation)) {
            const auto item = read<Relocation>(tags[23] + i);
            const auto symbol = tags[6] + (item.info >> 32) * 24;
            if (std::uint32_t(item.info) != 1026 || !range(symbol, 24)) continue;
            const auto offset = read<std::uint32_t>(symbol);
            if (offset + sizeof(failure) > tags[10]) continue;
            char name[sizeof(failure)];
            read(tags[5] + offset, std::as_writable_bytes(std::span(name)));
            if (!std::memcmp(name, failure, sizeof(failure))) {
                stackCheckFailureSlot = item.address;
                break;
            }
        }
    }
    //! At load bias zero RELR slots already contain their final values.
    const auto apply = [&](Relocation item) {
        const auto type = std::uint32_t(item.info);
        if (type == 257 || type == 1025) {
            const auto symbol = tags[6] + (item.info >> 32) * 24;
            if (!range(symbol, 24)) return false;
            item.addend += read<std::uint64_t>(symbol + 8);
        } else if (type != 1027) {
            return true;
        }
        if (!isWritableData(item.address) || !isWritableData(item.address + 7))
            return false;
        write(item.address, std::as_bytes(std::span(&item.addend, 1)));
        return !error;
    };
    if (tags[8]) {
        if (!range(tags[7], tags[8]) || tags[8] % sizeof(Relocation))
            return invalid;
        for (std::uint64_t i = 0; i < tags[8]; i += sizeof(Relocation))
            if (!apply(read<Relocation>(tags[7] + i)))
                return invalid;
    }
    if (const auto size = tags[0x60000012]) {
        const auto at = tags[0x60000011];
        if (!range(at, size)) return invalid;
        std::vector<std::byte> packed(size);
        read(at, packed);
        if (!unpack(packed, apply)) return invalid;
    }
    //! A DT_INIT dispatcher can still have an SHT_INIT_ARRAY section. Some linkers leave just its address and no explicit length.
    if (!tags[27] && tags[12] && header.sectionStride == 64 && header.sections <= source.getSize() &&
        header.sectionCount <= (source.getSize() - header.sections) / 64) {
        for (unsigned i = 0; i < header.sectionCount; ++i) {
            const auto offset = header.sections + 64 * i;
            std::uint32_t type{};
            load(offset + 4, type);
            if (type != 14) continue;
            std::uint64_t start{}, size{};
            load(offset + 16, start);
            load(offset + 32, size);
            if (!isWritableData(start)) continue;
            if (!size) {
                while (size < 8388608 && range(start + size, 8)) {
                    const auto fn = read<std::uint64_t>(start + size);
                    if (!isCode(fn) || fn % 4) break;
                    size += 8;
                }
            }
            tags[25] = start;
            tags[27] = size;
            break;
        }
    }
    if (!tags[27]) {
        //! A separate DT_INIT segment can belong to a runtime unpacker. Diagnose only after both sources of initializer metadata failed.
        const auto* init = instructionSection(tags[12]);
        if (init && init->address != code.address && init->fileSize <= 1024 * 1024) {
            std::string bytes(init->fileSize, '\0');
            readFile(init->fileOffset, std::as_writable_bytes(std::span(bytes)));
            if (bytes.contains("libunpacker.so") || bytes.contains("libunpacker_16k_align.so"))
                return std::unexpected(Error{"ELF startup references a runtime unpacker. No static initializer array is available."});
        }
        return std::unexpected(Error{"ELF has no recognizable initializer array."});
    }
    if (!range(tags[25], tags[27]) || tags[27] % 8 || tags[27] > 8388608)
        return invalid;
    for (std::uint64_t i = 0; i < tags[27]; i += 8) {
        const auto function = read<std::uint64_t>(tags[25] + i);
        if (isCode(function))
            elfInitializers.push_back(function);
    }
    return {};
}

}
