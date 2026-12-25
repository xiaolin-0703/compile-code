#pragma once

#include "../regalloc/LocalRegisterAllocator.hpp"
#include <utility>

namespace mips {
namespace peephole {

// 在机器指令上处理普通算术和数组下标缩放。窄整数的 andi 仍由后续指令执行。
inline void simplifyArithmetic(Instruction& inst) {
    const auto op = inst.opcode;
    if (op != "addu" && op != "subu" && op != "mul") return;
    auto& lhs = std::get<Value>(inst.operands[0]);
    auto& rhs = std::get<Value>(inst.operands[1]);
    if (op != "subu" && std::holds_alternative<std::int64_t>(lhs)) std::swap(lhs, rhs);
    const auto* constant = std::get_if<std::int64_t>(&rhs);
    if (!constant) return;
    const auto n = *constant;
    if (const auto* left = std::get_if<std::int64_t>(&lhs)) {
        // 取低 32 位，避免宿主机有符号溢出，并用有符号十进制输出给 MARS。
        const auto a = static_cast<std::uint32_t>(*left);
        const auto b = static_cast<std::uint32_t>(n);
        const auto bits = op == "mul" ? a * b : op == "addu" ? a + b : a - b;
        const std::int64_t result = bits < 0x80000000u ? bits : std::int64_t(bits) - 0x100000000LL;
        inst.opcode = "move";
        inst.operands = {Value(result)};
    } else if (op == "mul") {
        if (n <= 0 || (n & (n - 1)) != 0) return;
        std::int64_t shift = 0;
        for (auto factor = n; factor > 1; factor >>= 1) ++shift;
        inst.opcode = "sll";
        inst.operands[1] = shift;
    } else {
        const auto offset = op == "subu" ? -n : n;
        if (!fitsSignedImmediate(offset)) return;
        inst.opcode = "addiu";
        inst.operands[1] = offset;
    }
}

// 仅合并紧邻的唯一定义和唯一使用，不能越过标签、调用或其他赋值。
inline bool combine(const Instruction& prev, Instruction& next,
                    const std::vector<std::size_t>& references) {
    if (!prev.destination) return false;
    const auto* dest = std::get_if<VirtualRegister>(&*prev.destination);
    if (!dest || references[dest->id] != 2) return false;
    auto matches = [&](const Value& value) {
        const auto* reg = std::get_if<VirtualRegister>(&value);
        return reg && reg->id == dest->id;
    };
    if (prev.opcode == "move") {
        for (auto& operand : next.operands) {
            auto* value = std::get_if<Value>(&operand);
            if (auto* mem = std::get_if<Memory>(&operand)) value = &mem->address;
            if (value && matches(*value)) {
                *value = std::get<Value>(prev.operands[0]);
                return true;
            }
        }
    }
    if ((prev.opcode == "seq" || prev.opcode == "sne") && next.opcode == "beq"
        && matches(std::get<Value>(next.operands[0]))) {
        const auto* rhs = std::get_if<Register>(&std::get<Value>(next.operands[1]));
        if (!rhs || rhs->name != zeroRegister.name) return false;
        // beq (x == y), $zero, L 等价于 bne x, y, L，仍跳向原来的近标签。
        next.opcode = prev.opcode == "seq" ? "bne" : "beq";
        next.operands[0] = prev.operands[0];
        next.operands[1] = prev.operands[1];
        return true;
    }
    return false;
}

inline void run(Function& function) {
    std::vector<std::size_t> references(function.virtualRegisters);
    for (auto& statement : function.body) {
        if (auto* inst = std::get_if<Instruction>(&statement)) {
            visitRegisterOperands(*inst, [&](const auto& operand) {
                if (auto* reg = std::get_if<VirtualRegister>(&operand)) ++references[reg->id];
            });
        }
    }
    std::vector<Statement> body;
    body.reserve(function.body.size());
    for (std::size_t i = 0; i < function.body.size(); ++i) {
        auto& statement = function.body[i];
        if (auto* inst = std::get_if<Instruction>(&statement)) {
            if (inst->opcode == "j" && i + 1 < function.body.size()) {
                const auto* next = std::get_if<Label>(&function.body[i + 1]);
                if (next && next->name == std::get<Label>(inst->operands[0]).name) continue;
            }
            if (!body.empty()) {
                const auto* prev = std::get_if<Instruction>(&body.back());
                if (prev && combine(*prev, *inst, references)) body.pop_back();
            }
            simplifyArithmetic(*inst);
        }
        body.push_back(std::move(statement));
    }
    function.body = std::move(body);
}

} // namespace peephole

inline void optimize(Program& program) {
    for (auto& function : program.functions) peephole::run(function);
    LocalRegisterAllocator().run(program);
}

} // namespace mips
