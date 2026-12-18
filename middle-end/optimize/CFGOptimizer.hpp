#pragma once

#include "../analysis/CFG.hpp"

namespace ir {
inline bool optimizeCFG(Function& function) {
    if (function.isDeclaration()) return false;
    bool changed = false;
    // 优化：常量条件只保留实际采用的边，两个出口相同的条件跳转也可直接跳转。
    for (const auto& block : function.getBlocks()) {
        auto* branch = dynamic_cast<BranchInst*>(block->getTerminator());
        if (branch == nullptr || !branch->isConditional()) continue;
        auto* condition = dynamic_cast<ConstantInt*>(branch->getOperand(0));
        if (condition == nullptr && branch->getOperand(1) != branch->getOperand(2)) continue;
        auto targetIndex = condition != nullptr && condition->getBits() == 0 ? 2 : 1;
        auto* target = static_cast<BasicBlock*>(branch->getOperand(targetIndex));
        block->erase(branch);
        block->append(std::make_unique<BranchInst>(target));
        changed = true;
    }

    // 优化：从入口重新计算可达块，清理消失的边在 phi 中对应的输入。
    // 即便分支的两个目标都仍可达，也必须删除被折掉的那条边的输入。
    CFG cfg(function, false);
    std::unordered_set<const BasicBlock*> deadBlocks;
    for (const auto& block : function.getBlocks()) {
        if (!cfg.reachable.count(block.get())) {
            deadBlocks.insert(block.get());
            continue;
        }
        const auto& predecessors = cfg.predecessors.at(block.get());
        std::unordered_set<Instruction*> deadPhis;
        for (const auto& instruction : block->getInstructions()) {
            auto* phi = dynamic_cast<PhiInst*>(instruction.get());
            if (phi == nullptr) break;
            for (std::size_t pairs = phi->getOperandCount() / 2; pairs > 0; --pairs) {
                auto* source = static_cast<BasicBlock*>(phi->getOperand(2 * pairs - 1));
                if (!cfg.reachable.count(source) ||
                    std::find(predecessors.begin(), predecessors.end(), source) == predecessors.end()) {
                    phi->removeIncoming(pairs - 1);
                    changed = true;
                }
            }

            // 优化：仅有一个不同的外来值时，循环回边上的自身引用也等于该值。
            Value* common = nullptr;
            for (std::size_t i = 0; i < phi->getOperandCount(); i += 2) {
                Value* value = phi->getOperand(i);
                if (value == phi) continue;
                if (common != nullptr && common != value) {
                    common = nullptr;
                    break;
                }
                common = value;
            }
            if (common != nullptr) {
                phi->replaceAllUsesWith(common);
                deadPhis.insert(phi);
                changed = true;
            }
        }
        if (!deadPhis.empty()) block->eraseInstructions(deadPhis);
    }
    if (!deadBlocks.empty()) {
        function.eraseBlocks(deadBlocks);
        changed = true;
    }
    return changed;
}
} // namespace ir
