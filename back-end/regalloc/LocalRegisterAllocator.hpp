#pragma once

#include "../machine-ir/MachineIR.hpp"

namespace mips {

class LocalRegisterAllocator {
    // $t0–$t2 和 $t9 留给 MipsPrinter 展开访存和大偏移。
    static constexpr std::array<Register, 6> temporaries{{
        {"$t3"}, {"$t4"}, {"$t5"}, {"$t6"}, {"$t7"}, {"$t8"}
    }};

    struct LiveRange {
        std::size_t first;
        std::size_t last;
        std::size_t region;
        bool crossesBoundary = false;
    };

    static bool endsRegion(const Instruction& instruction) {
        // 跳转和 jal 的目标都是独立的 Label 操作数；取全局地址则是 Value。
        if (instruction.opcode == "syscall") return true;
        for (const auto& operand : instruction.operands) {
            if (std::holds_alternative<Label>(operand)) return true;
        }
        return false;
    }

    static void allocate(Function& function) {
        std::vector<std::optional<LiveRange>> ranges(function.virtualRegisters);
        std::vector<std::size_t> firstAppearance;
        std::size_t region = 0;
        for (std::size_t i = 0; i < function.body.size(); ++i) {
            auto* instruction = std::get_if<Instruction>(&function.body[i]);
            if (!instruction) {
                ++region;
                continue;
            }
            visitRegisterOperands(*instruction, [&](const auto& operand) {
                const auto* virtualRegister = std::get_if<VirtualRegister>(&operand);
                if (!virtualRegister) return;
                auto& range = ranges[virtualRegister->id];
                if (!range) {
                    range = LiveRange{i, i, region};
                    firstAppearance.push_back(virtualRegister->id);
                } else {
                    range->last = i;
                    range->crossesBoundary |= range->region != region;
                }
            });
            if (endsRegion(*instruction)) ++region;
        }

        std::vector<Destination> locations(function.virtualRegisters, VirtualRegister{0});
        std::array<std::optional<std::size_t>, temporaries.size()> occupiedUntil{};
        std::size_t spillCount = 0;
        // 只为同一直线代码段内的临时值分配寄存器，跨段或寄存器不足时保留栈槽。
        for (const auto id : firstAppearance) {
            const auto& range = *ranges[id];
            if (!range.crossesBoundary) {
                for (std::size_t i = 0; i < temporaries.size(); ++i) {
                    if (occupiedUntil[i] && *occupiedUntil[i] >= range.first) continue;
                    occupiedUntil[i] = range.last;
                    locations[id] = temporaries[i];
                    break;
                }
            }
            if (auto* spill = std::get_if<VirtualRegister>(&locations[id])) spill->id = spillCount++;
        }

        // 同步改写定义和使用，剩下的虚拟寄存器从 0 连续编号以缩小栈帧。
        for (auto& statement : function.body) {
            if (auto* instruction = std::get_if<Instruction>(&statement)) {
                visitRegisterOperands(*instruction, [&](auto& operand) {
                    if (const auto* virtualRegister = std::get_if<VirtualRegister>(&operand)) {
                        std::visit([&](auto location) { operand = location; }, locations[virtualRegister->id]);
                    }
                });
            }
        }
        function.virtualRegisters = spillCount;
    }

public:
    void run(Program& program) const {
        for (auto& function : program.functions) allocate(function);
    }
};

} // namespace mips
