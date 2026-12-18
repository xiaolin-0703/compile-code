#pragma once

#include "../ir/Instructions.hpp"

namespace ir {
namespace leaf_inline {
// 仅复制单块叶函数，不引入新控制流、栈对象或嵌套调用。
inline bool eligible(const Function& callee) {
    if (callee.getBlocks().size() != 1) return false;
    const auto& body = callee.getEntry()->getInstructions();
    if (body.empty() || body.size() > 9 || body.back()->getOpcode() != Opcode::Return) return false;
    for (const auto& inst : body) {
        switch (inst->getOpcode()) {
            case Opcode::Alloca: case Opcode::Call: case Opcode::Phi: case Opcode::Branch:
                return false;
            default: break;
        }
    }
    return true;
}

inline void expand(CallInst& call) {
    const auto& callee = *call.getCallee();
    auto* block = call.getParent();
    std::unordered_map<Value*, Value*> values;
    for (std::size_t i = 0; i < callee.getArguments().size(); ++i) {
        values.emplace(callee.getArguments()[i].get(), call.getOperand(i + 1));
    }
    // 实参在调用前已求值。常量与全局对象沿用原值，局部定义按原顺序重建。
    for (const auto& inst : callee.getEntry()->getInstructions()) {
        auto operand = [&](std::size_t i) {
            auto* original = inst->getOperand(i);
            const auto it = values.find(original);
            return it == values.end() ? original : it->second;
        };
        const auto op = inst->getOpcode();
        std::unique_ptr<Instruction> copy;
        switch (op) {
            case Opcode::Return:
                if (inst->getOperandCount()) call.replaceAllUsesWith(operand(0));
                block->erase(&call);
                return;
            case Opcode::Load: copy = std::make_unique<LoadInst>(operand(0)); break;
            case Opcode::Store: copy = std::make_unique<StoreInst>(operand(0), operand(1)); break;
            case Opcode::GetElementPtr:
                copy = std::make_unique<GetElementPtrInst>(operand(0), operand(1));
                break;
            case Opcode::ICmp:
                copy = std::make_unique<ICmpInst>(static_cast<ICmpInst&>(*inst).getPredicate(),
                                                  operand(0), operand(1));
                break;
            case Opcode::Trunc: case Opcode::ZExt:
                copy = std::make_unique<CastInst>(op, operand(0), inst->getType());
                break;
            case Opcode::Add: case Opcode::Sub: case Opcode::Mul:
            case Opcode::SDiv: case Opcode::SRem: case Opcode::UDiv: case Opcode::URem:
                copy = std::make_unique<BinaryInst>(op, operand(0), operand(1));
                break;
            default: throw std::logic_error("Unsupported leaf instruction");
        }
        values.emplace(inst.get(), block->insertBefore(&call, std::move(copy)));
    }
}
} // namespace leaf_inline

inline bool inlineSmallLeaves(Function& caller) {
    std::vector<CallInst*> sites;
    std::size_t budget = 128;
    for (const auto& block : caller.getBlocks()) {
        for (const auto& inst : block->getInstructions()) {
            auto* call = dynamic_cast<CallInst*>(inst.get());
            if (!call || !leaf_inline::eligible(*call->getCallee())) continue;
            const auto size = call->getCallee()->getEntry()->getInstructions().size();
            if (size > budget) continue;
            budget -= size;
            sites.push_back(call);
        }
    }
    for (auto* call : sites) leaf_inline::expand(*call);
    return !sites.empty();
}
} // namespace ir
