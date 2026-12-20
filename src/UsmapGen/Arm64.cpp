#include "UsmapGen/Code.h"

#include <bit>

namespace UsmapGen {

//! Recover address construction and integer arguments under AAPCS64.
Analysis Code::analyzeArm64(std::uint64_t function) {
    Analysis result;
    std::array<Value, 32> regs{};
    std::unordered_map<std::uint64_t, Value> stack;
    regs[31] = {ValueKind::StackAddress, 0x100000};
    const auto constant = [](std::uint64_t n) { return Value{ValueKind::Constant, n}; };
    const auto reg = [&](unsigned index) { return index == 31 ? constant(0) : regs[index]; };
    const auto sign = [](unsigned n, unsigned bits) {
        return std::uint64_t(std::int64_t(std::uint64_t(n) << (64 - bits)) >> (64 - bits));
    };
    const auto pageAddress = [&](std::uint64_t at, std::uint32_t op) {
        const auto offset = sign(((op >> 3) & 0x1ffffc) | ((op >> 29) & 3), 21);
        return (at & ~4095ULL) + offset * 4096;
    };
    //! Clang places a non-returning stack check after RET, sometimes immediately before the next constructor. Recognize its PLT stub.
    const auto stackCheckFailure = [&](std::uint64_t target) {
        const auto slot = image.getStackCheckFailureSlot();
        if (!slot || !image.isCode(target) || !image.isCode(target + 15)) return false;
        const auto page = image.read<std::uint32_t>(target);
        if ((page & 0x9f00001f) != 0x90000010) return false;
        const auto load = image.read<std::uint32_t>(target + 4);
        return (load & 0xffc003ff) == 0xf9400211 &&
               pageAddress(target, page) + ((load >> 10) & 4095) * 8 == slot &&
               image.read<std::uint32_t>(target + 12) == 0xd61f0220;
    };
    const auto reference = [&](std::uint64_t address) {
        if (image.isCode(address)) result.references.code.push_back(address);
        else if (image.isData(address)) result.references.data.push_back(address);
    };
    auto end = function;
    bool sawReturn = false;
    std::vector<std::uint64_t> forwardTargets;
    auto pc = function;
    for (unsigned step = 0; step < 65536 && image.isCode(pc + 3); ++step, pc += 4) {
        auto op = image.read<std::uint32_t>(pc);
        //! The linker moves a load/store into a Cortex-A53 erratum stub.
        if ((op & 0xfc000000) == 0x14000000) {
            const auto stub = pc + sign(op & 0x3ffffff, 26) * 4;
            if (image.isCode(stub) && image.isCode(stub + 7)) {
                const auto back = image.read<std::uint32_t>(stub + 4);
                if ((back & 0xfc000000) == 0x14000000 && stub + sign(back & 0x3ffffff, 26) * 4 == pc)
                    op = image.read<std::uint32_t>(stub);
            }
        }
        const auto rd = op & 31;
        const auto rn = (op >> 5) & 31;
        const auto rm = (op >> 16) & 31;
        if ((op & 0x7c000000) == 0x14000000 || (op & 0xfffffc1f) == 0xd63f0000) {
            const bool indirect = (op & 0xfffffc1f) == 0xd63f0000;
            const auto target = indirect ? regs[rn].value : pc + sign(op & 0x3ffffff, 26) * 4;
            const bool tail = !(op >> 31);
            if (!tail && pc >= end && stackCheckFailure(target)) break;
            //! A loop can start with a jump over its increment and exit test.
            if (tail && target > pc && target - pc <= 128 && image.isCode(target)) {
                for (auto at = pc + 4; at < target; at += 4) {
                    const auto test = image.read<std::uint32_t>(at);
                    if ((test & 0xff000000) == 0x54000000) {
                        const auto exit = at + sign((test >> 5) & 0x7ffff, 19) * 4;
                        if (exit > target && exit - target < 4096) end = std::max(end, exit);
                    }
                }
            }
            if (tail && target > pc && target <= end) {
                //! UE 5.8 can put construction and the class body on separate paths that branch to a common epilogue.
                auto next = target;
                for (auto at : forwardTargets)
                    if (at > pc && at < next) next = at;
                pc = next - 4;
                continue;
            }
            Call call{};
            call.target = target;
            reference(target);
            for (unsigned i = 0; i < 8; ++i) {
                call.arguments[i] = regs[i];
                call.arguments[8 + i] = stack[regs[31].value + 8 * i];
            }
            result.calls.push_back(call);
            if (tail && pc >= end) break;
            //! A fatal error path after RET can end in BL. Stop before the next function's SUB SP / STP FP, LR.
            if (sawReturn && pc >= end && image.isCode(pc + 11) &&
                (image.read<std::uint32_t>(pc + 4) & 0xffc003ff) == 0xd10003ff &&
                (image.read<std::uint32_t>(pc + 8) & 0xffc07fff) == 0xa9007bfd)
                break;
            std::fill_n(regs.begin(), 19, Value{});
        } else if ((op & 0xfffffc1f) == 0xd65f0000 || (op & 0xfffffc1f) == 0xd61f0000) {
            if (pc >= end) break;
            if ((op & 0xfffffc1f) == 0xd65f0000) sawReturn = true;
        } else if ((op & 0xff000000) == 0x54000000 || (op & 0x7c000000) == 0x34000000) {
            const unsigned bits = (op & 0x7e000000) == 0x36000000 ? 14 : 19;
            auto next = pc + sign((op >> 5) & ((1u << bits) - 1), bits) * 4;
            if (next > pc && next - pc < 262144) {
                end = std::max(end, next);
                forwardTargets.push_back(next);
            }
        } else if ((op & 0x1f000000) == 0x10000000) {
            const auto offset = sign(((op >> 3) & 0x1ffffc) | ((op >> 29) & 3), 21);
            const bool page = op >> 31;
            regs[rd] = constant(page ? pageAddress(pc, op) : pc + offset);
            if (!page) reference(regs[rd].value);
        } else if ((op & 0x3f000000) == 0x11000000) {
            auto value = regs[rn];
            const auto imm = std::uint64_t((op >> 10) & 4095) << ((op & (1 << 22)) ? 12 : 0);
            value.value += op & (1 << 30) ? -imm : imm;
            regs[rd] = value;
            if (value.kind == ValueKind::Constant) reference(value.value);
        } else if ((op & 0x7fe0ffe0) == 0x2a0003e0 && rd != 31) {
            regs[rd] = reg(rm);
        } else if ((op & 0x1f800000) == 0x12800000 && rd != 31) {
            const auto shift = ((op >> 21) & 3) * 16;
            const auto imm = std::uint64_t((op >> 5) & 65535) << shift;
            const auto kind = (op >> 29) & 3;
            if (kind == 3)
                regs[rd].value = (regs[rd].value & ~(65535ULL << shift)) | imm;
            else
                regs[rd] = constant(kind == 0 ? ~imm : imm);
            if (!(op >> 31)) regs[rd].value &= UINT32_MAX;
        } else if ((op & 0x3f000000) == 0x39000000 || (op & 0x3e000000) == 0x28000000) {
            const bool pair = !(op & (1 << 28));
            const unsigned size = pair ? (op >> 31 ? 8 : 4) : 1 << (op >> 30);
            const auto mode = (op >> 23) & 3;
            const auto delta = size * (pair ? sign((op >> 15) & 127, 7) : (op >> 10) & 4095);
            auto base = regs[rn];
            if (!pair || mode != 1) base.value += delta;
            if (pair && (mode & 1)) regs[rn].value += delta;
            for (unsigned i = 0; i < (pair ? 2u : 1u); ++i) {
                const auto index = i ? (op >> 10) & 31 : rd;
                const auto at = base.value + size * i;
                const bool local = base.kind == ValueKind::StackAddress;
                const bool global = base.kind == ValueKind::Constant && image.isData(at) && image.isData(at + size - 1);
                if (op & (1 << 22)) {
                    if (index == 31) continue;
                    regs[index] = local ? stack[at] : Value{};
                    if (global) {
                        std::uint64_t value = 0;
                        image.read(at, std::as_writable_bytes(std::span(&value, 1)).first(size));
                        regs[index] = constant(value);
                        reference(value);
                    }
                } else if (local) {
                    stack[at] = reg(index);
                } else if (global && image.isWritableData(at) && reg(index).kind == ValueKind::Constant) {
                    result.stores.push_back({at, reg(index).value, std::uint8_t(size)});
                }
            }
        } else if ((op & 0x7f8003e0) == 0x320003e0 && rd != 31) {
            //! ORR immediate with the zero register is also a MOV alias.
            const unsigned pattern = ((op >> 16) & 64) | (~(op >> 10) & 63);
            const unsigned width = std::bit_floor(pattern);
            if (width < 2) continue;
            const auto ones = ((op >> 10) & (width - 1)) + 1;
            auto bits = UINT64_MAX >> (64 - ones);
            for (auto n = width; n < 64; n *= 2) bits |= bits << n;
            bits = std::rotr(bits, int((op >> 16) & 63));
            regs[rd] = constant(op >> 31 ? bits : bits & UINT32_MAX);
        } else if ((op & 0x0e000000) == 0x0e000000 || (op & 0x0e000000) == 0x0c000000) {
            continue;
        } else if (rd != 31 && (op & 0xff000000) != 0xd5000000) {
            regs[rd] = {};
        }
    }
    return result;
}

}
