#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "UsmapGen/Reflection.h"
#include "UsmapGen/UsmapGen.h"

namespace {

int checks = 0;
int failures = 0;

void check(bool condition, const char* label) {
    checks++;
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", label);
        failures++;
    }
}

constexpr std::uint32_t batch = 0x1200, seedConstruct = 0x1900, rootConstruct = 0x1A00, packageConstruct = 0x1B00;
constexpr std::uint32_t stub = 0x1C00, getter = 0x1D00;
constexpr std::uint32_t packageWide = 0x3100, nameWide = 0x3180, rootWide = 0x3200;
constexpr std::uint32_t packageName = 0x3280, seedName = 0x3340;
constexpr std::uint32_t firstName = 0x3380, secondName = 0x33C0;
constexpr std::uint32_t classRecords = 0x3500, structRecords = 0x3580;
constexpr std::uint32_t seedParams = 0x5180, rootParams = 0x5200, packageParams = 0x5280;
constexpr std::uint32_t properties = 0x5400, firstProperty = 0x5480, secondProperty = 0x5500;

class Fixture final : public UsmapGen::Source {
public:
    std::vector<std::byte> bytes = std::vector<std::byte>(0x6000);
    std::uint32_t cursor = 0;
    std::uint64_t getSize() const noexcept override { return bytes.size(); }
    std::expected<void, UsmapGen::Error> read(std::uint64_t offset, std::span<std::byte> out) const noexcept override {
        if (offset > bytes.size() || out.size() > bytes.size() - offset)
            return std::unexpected(UsmapGen::Error{"Synthetic ELF read outside file"});
        std::memcpy(out.data(), bytes.data() + offset, out.size());
        return {};
    }
    template <class T> void put(std::uint32_t at, T value) {
        std::memcpy(bytes.data() + at, &value, sizeof(value));
    }
    void pointer(std::uint32_t at, std::uint32_t rva) { put(at, std::uint64_t(rva)); }
    template <class C, std::size_t N> void text(std::uint32_t at, const C (&value)[N]) {
        std::memcpy(bytes.data() + at, value, sizeof(value));
    }
    Fixture() {
        text(packageWide, u"/Script/Synthetic");
        text(nameWide, u"SeedFixture");
        text(rootWide, u"UFixtureRoot");
        text(packageName, "/Script/Synthetic");
        text(seedName, "SeedFixture");
        text(firstName, "First");
        text(secondName, "Second");
        text(0x3900, u"++UE5+Release-5.6");
        pointer(classRecords, rootConstruct);
        pointer(classRecords + 8, getter);
        pointer(classRecords + 16, rootWide);
        pointer(structRecords, seedConstruct);
        pointer(structRecords + 16, nameWide);
        pointer(seedParams, packageConstruct);
        pointer(seedParams + 24, seedName);
        pointer(seedParams + 32, properties);
        put<std::uint16_t>(seedParams + 40, 2);
        pointer(properties, firstProperty);
        pointer(properties + 8, secondProperty);
        for (auto property : {firstProperty, secondProperty}) {
            pointer(property, property == firstProperty ? firstName : secondName);
            put<std::uint8_t>(property + 24, 3);
            put<std::uint16_t>(property + 48, 1);
        }
        pointer(rootParams, getter);
        pointer(rootParams + 24, 0x3700);
        pointer(0x3700, packageConstruct);
        put<std::uint32_t>(rootParams + 56, 1);
        pointer(packageParams, packageName);
    }
};

void run(Fixture& fixture, const char* label) {
    UsmapGen::Image image(fixture);
    check(bool(image.open()), label);
    if (image.getError()) return;
    check(image.readFileVersion() == UsmapGen::FileVersion{5, 6, 0, 0}, "release branch");
    const auto schema = UsmapGen::readReflection(image);
    check(schema && schema->structs.size() == 2 && schema->properties.size() == 2, label);
    if (!schema || schema->structs.size() != 2 || schema->properties.size() != 2) return;
    const auto& names = schema->names.getNames();
    check(names[schema->structs[0].name] == "FixtureRoot", "class registration");
    check(names[schema->structs[1].name] == "SeedFixture", "struct registration");
    check(names[schema->properties[0].name] == "First" && names[schema->properties[1].name] == "Second", "property order");
    const auto output = UsmapGen::generateUsmap(fixture, {.compression = UsmapGen::Compression::None});
    check(output && output->bytes.size() > 16 && output->bytes[2] == std::byte{5}, "serialized mapping");
}

}

int main() {
    Fixture android;
    android.text(0, "\177ELF\2\1\1");
    android.put(16, 0x00b70003u);
    android.put(32, 64u);
    android.put(54, 0x40038u);
    const auto segment = [&](unsigned index, unsigned type, unsigned flags, unsigned start, unsigned size) {
        const auto at = 64 + 56 * index;
        android.put(at, type);
        android.put(at + 4, flags);
        android.put(at + 8, start);
        android.put(at + 16, start);
        android.put(at + 32, size);
        android.put(at + 40, size);
    };
    segment(0, 1, 5, 0x1000, 0x2000);
    segment(1, 1, 4, 0x3000, 0x2000);
    segment(2, 1, 6, 0x5000, 0x1000);
    segment(3, 2, 6, 0x5800, 80);
    android.put(0x5800, std::array<std::uint64_t, 10>{25, 0x5900, 27, 8, 7, 0x4000, 8, 24, 0, 0});
    android.put(0x4000, std::array<std::uint64_t, 3>{0x5900, 1027, batch});
    const auto emit = [&](unsigned op) {
        android.put(android.cursor, op);
        android.cursor += 4;
    };
    const auto adr = [&](unsigned reg, unsigned target) {
        emit(0x10000000 | ((target - android.cursor) >> 2 << 5) | reg);
    };
    const auto finish = [&] {
        emit(0x94000000 | ((stub - android.cursor) >> 2));
        emit(0xd65f03c0);
    };
    android.cursor = batch;
    adr(0, packageWide);
    adr(1, classRecords);
    emit(0x52800022);
    adr(3, structRecords);
    emit(0x52800024);
    emit(0xaa1f03e5);
    emit(0xaa1f03e6);
    finish();
    for (auto [fn, table] : {std::pair{seedConstruct, seedParams}, {rootConstruct, rootParams}, {packageConstruct, packageParams}}) {
        android.cursor = fn;
        adr(1, table);
        finish();
    }
    android.put(stub, 0xd65f03c0u);
    android.put(getter, 0xd65f03c0u);
    run(android, "ARM64 ELF batch with RELA");
    //! A StaticStruct wrapper passes its constructor in X0. The helper it calls also uses a different, valid FStructParams table.
    constexpr unsigned wrapper = 0x1500, helper = 0x1600, unrelated = 0x5600;
    android.pointer(structRecords, wrapper);
    android.cursor = wrapper;
    adr(0, seedConstruct);
    adr(2, nameWide);
    emit(0x94000000 | ((helper - android.cursor) >> 2));
    emit(0xd65f03c0);
    android.cursor = helper;
    adr(1, unrelated);
    finish();
    android.pointer(unrelated, packageConstruct);
    android.pointer(unrelated + 24, 0x3800);
    android.text(0x3800, "OtherFixture");
    run(android, "ARM64 StaticStruct selects its explicit constructor");
    android.pointer(structRecords, seedConstruct);
    //! The stack guard's failure path ends with BL and no return. A different constructor begins immediately after that call.
    Fixture beforeGuard = android;
    segment(3, 2, 6, 0x5800, 176);
    android.put(0x5840, std::array<std::uint64_t, 14>{20, 7, 23, 0x4100, 2, 24, 6, 0x4200, 5, 0x4300, 10, 64, 0, 0});
    android.put(0x4100, std::array<std::uint64_t, 3>{0x5908, (1ULL << 32) | 1026, 0});
    android.put(0x4218, 1u);
    android.text(0x4301, "__stack_chk_fail");
    constexpr unsigned plt = 0x1e00;
    android.put(plt, std::array<unsigned, 4>{0x90000030, 0xf9448611, 0x91242210, 0xd61f0220});
    android.cursor = seedConstruct;
    adr(1, seedParams);
    emit(0x94000000 | ((stub - android.cursor) >> 2));
    emit(0x54000041);
    emit(0xd65f03c0);
    emit(0x94000000 | ((plt - android.cursor) >> 2));
    adr(1, unrelated);
    finish();
    run(android, "ARM64 stack check stops before the next constructor");
    android = beforeGuard;
    android.cursor = seedConstruct;
    adr(1, seedParams);
    emit(0x94000000 | ((stub - android.cursor) >> 2));
    emit(0xb4000040); // CBZ X0, failure
    emit(0xd65f03c0);
    emit(0x94000000 | ((stub - android.cursor) >> 2));
    emit(0xd10103ff); // SUB SP, SP, #64
    emit(0xa9027bfd); // STP FP, LR, [SP, #32]
    adr(1, unrelated);
    finish();
    run(android, "ARM64 fatal call stops before the next stack frame");
    android = beforeGuard;
    Fixture protectedNames = android;
    protectedNames.put<std::uint16_t>(rootWide, 0x87d2);
    const auto unreadable = UsmapGen::generateUsmap(protectedNames, {.compression = UsmapGen::Compression::None});
    check(!unreadable && unreadable.error().message.contains("no readable identifier"), "reject unreadable class names");
    android.put(0x5820, 0x60000011u);
    android.put(0x5830, 0x60000012u);
    android.put(0x5838, 15u);
    android.text(0x4000, "APS2\1\0\1\10\200\262\1\203\10\200\44");
    run(android, "ARM64 ELF batch with Android packed RELA");
    android.put(0x5838, 14u);
    check(!UsmapGen::generateUsmap(android, {.compression = UsmapGen::Compression::None}), "truncated packed relocation rejected");
    android.put(16, 0x003e0003u);
    check(!UsmapGen::generateUsmap(android, {.compression = UsmapGen::Compression::None}), "unsupported ELF machine rejected");

    android.put(16, 0x00b70003u);
    android.put<std::uint16_t>(56, 5);
    segment(4, 1, 5, 0x600, 0x100);
    android.text(0x600, "libunpacker.so");
    android.put(0x5800, std::array<std::uint64_t, 10>{12, 0x640});
    const auto packed = UsmapGen::generateUsmap(android, {.compression = UsmapGen::Compression::None});
    check(!packed && packed.error().message.contains("runtime unpacker"), "identify separate unpacker startup");
    android.put(0x600, 0u);
    const auto missing = UsmapGen::generateUsmap(android, {.compression = UsmapGen::Compression::None});
    check(!missing && missing.error().message.contains("no recognizable initializer"), "missing table alone does not imply protection");

    std::printf("%d Android checks, %d failures\n", checks, failures);
    return failures != 0;
}
