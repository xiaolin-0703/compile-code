#pragma once

#include "ScalarOptimizer.hpp"

namespace ir {
inline bool sinkConditionalExpressions(const CFG& cfg) {
    bool changed = false;
    for (const auto* block : cfg.reversePostorder) {
        const auto& successors = cfg.successors.at(block);
        if (successors.size() < 2) continue;
        std::vector<Instruction*> pending;
        for (const auto& inst : block->getInstructions()) {
            if (!inst->useEmpty() && scalar_opt::expressionFor(*inst) && !scalar_opt::mayTrap(*inst)) {
                pending.push_back(inst.get());
            }
        }

        // 优化：用户先下沉，依赖项才能紧接着移动到目标块开头，保持定义顺序。
        for (auto candidate = pending.rbegin(); candidate != pending.rend(); ++candidate) {
            auto* inst = *candidate;
            for (const auto* target : successors) {
                // 只有当前块能进入该分支，操作数的定义仍支配目标，也不会引入额外的循环执行。
                if (cfg.predecessors.at(target).size() != 1) continue;
                const bool allUsesInBranch = std::all_of(inst->getUses().begin(), inst->getUses().end(),
                    [&](const Use* use) {
                        const auto* user = dynamic_cast<const Instruction*>(use->getUser());
                        if (!user) return false;
                        const auto* useBlock = user->getParent();
                        // phi 的值在对应前驱边上使用，必须以该前驱判断支配关系。
                        if (user->getOpcode() == Opcode::Phi) {
                            useBlock = static_cast<const BasicBlock*>(user->getOperand(use->getOperandIndex() + 1));
                        }
                        return cfg.dominates(target, useBlock);
                    });
                if (!allUsesInBranch) continue;

                // 优化：只在使用结果的分支里计算，保留访存、调用和可能异常的运算位置。
                const auto& instructions = target->getInstructions();
                auto anchor = std::find_if(instructions.begin(), instructions.end(),
                    [](const auto& item) { return item->getOpcode() != Opcode::Phi; });
                inst->getParent()->moveBefore(inst, anchor->get());
                changed = true;
                break;
            }
        }
    }
    return changed;
}
} // namespace ir
