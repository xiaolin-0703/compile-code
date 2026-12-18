#pragma once

#include "ScalarOptimizer.hpp"

namespace ir {
namespace loop_opt {
struct Loop {
    BasicBlock* preheader;
    std::vector<const BasicBlock*> latches;
    std::vector<const BasicBlock*> blocks;
    std::unordered_set<const BasicBlock*> members;
};

inline std::vector<Loop> findLoops(const CFG& cfg) {
    std::unordered_map<const BasicBlock*, std::size_t> order;
    for (auto* block : cfg.reversePostorder) order.emplace(block, order.size());
    std::vector<Loop> loops;
    for (auto* header : cfg.reversePostorder) {
        const BasicBlock* outside = nullptr;
        std::vector<const BasicBlock*> latches;
        bool multipleEntries = false;
        for (auto* predecessor : cfg.predecessors.at(header)) {
            if (!cfg.reachable.count(predecessor)) continue;
            if (cfg.dominates(header, predecessor)) latches.push_back(predecessor);
            else if (outside) multipleEntries = true;
            else outside = predecessor;
        }
        if (latches.empty() || multipleEntries || !outside || cfg.successors.at(outside).size() != 1) continue;

        // 优化：沿回边反向收集自然循环。多个 continue 产生的回边归入同一个循环。
        Loop loop{const_cast<BasicBlock*>(outside), std::move(latches), {header}, {header}};
        auto work = loop.latches;
        while (!work.empty()) {
            const auto* block = work.back();
            work.pop_back();
            if (!loop.members.insert(block).second) continue;
            loop.blocks.push_back(block);
            for (auto* predecessor : cfg.predecessors.at(block)) {
                if (cfg.dominates(header, predecessor)) work.push_back(predecessor);
            }
        }
        std::sort(loop.blocks.begin(), loop.blocks.end(), [&](auto a, auto b) {
            return order.at(a) < order.at(b);
        });
        loops.push_back(std::move(loop));
    }
    // 先处理内层循环，外层可以继续外提内层计算。
    std::stable_sort(loops.begin(), loops.end(), [](const Loop& a, const Loop& b) {
        return a.blocks.size() < b.blocks.size();
    });
    return loops;
}

inline const Value* baseObject(const Value* address) {
    while (const auto* gep = dynamic_cast<const GetElementPtrInst*>(address)) address = gep->getOperand(0);
    return address;
}

struct LoopWrites {
    bool unknown = false;
    std::unordered_set<const GlobalVariable*> globals;

    explicit LoopWrites(const Loop& loop) {
        for (auto* block : loop.blocks) {
            for (const auto& inst : block->getInstructions()) {
                if (!inst->writesMemory()) continue;
                if (inst->getOpcode() == Opcode::Store) {
                    const auto* object = baseObject(inst->getOperand(1));
                    if (const auto* global = dynamic_cast<const GlobalVariable*>(object)) {
                        globals.insert(global);
                        continue;
                    }
                    if (dynamic_cast<const AllocaInst*>(object)) continue;
                }
                unknown = true;
                return;
            }
        }
    }

    bool canHoistLoad(const Value* address) const {
        if (unknown) return false;
        const auto* global = dynamic_cast<const GlobalVariable*>(address);
        if (!global) {
            // 零次循环也可安全执行外提后的读取，只接受已知全局对象内的固定下标。
            const auto* gep = dynamic_cast<const GetElementPtrInst*>(address);
            if (!gep) return false;
            global = dynamic_cast<const GlobalVariable*>(gep->getOperand(0));
            const auto* index = dynamic_cast<const ConstantInt*>(gep->getOperand(1));
            if (!global || !global->getStoredType()->isArray() || !index ||
                index->getBits() >= global->getStoredType()->getArrayLength()) return false;
        }
        return !globals.count(global);
    }
};

inline bool movable(const Instruction& inst, const LoopWrites& writes) {
    if (inst.useEmpty()) return false;
    if (inst.getOpcode() == Opcode::Load) return writes.canHoistLoad(inst.getOperand(0));
    // 保留后端可以直接合入本块跳转的比较。
    if (inst.getOpcode() == Opcode::ICmp && inst.getUseCount() == 1 &&
        dynamic_cast<const BranchInst*>((*inst.getUses().begin())->getUser())) return false;
    return scalar_opt::expressionFor(inst).has_value() && !scalar_opt::mayTrap(inst);
}

inline bool hoist(const Loop& loop, const CFG& cfg) {
    const LoopWrites writes(loop);
    bool changed = false;
    for (auto* block : loop.blocks) {
        // 优化：优先外提每次走完迭代都会执行的代码，避免把冷分支计算放到入口。
        if (!std::all_of(loop.latches.begin(), loop.latches.end(), [&](auto* latch) {
            return cfg.dominates(block, latch);
        })) continue;
        std::vector<Instruction*> candidates;
        for (const auto& inst : block->getInstructions()) {
            if (movable(*inst, writes)) candidates.push_back(inst.get());
        }
        for (auto* inst : candidates) {
            bool invariant = true;
            for (std::size_t i = 0; i < inst->getOperandCount(); ++i) {
                const auto* operand = dynamic_cast<const Instruction*>(inst->getOperand(i));
                if (operand && (loop.members.count(operand->getParent()) ||
                    !cfg.dominates(operand->getParent(), loop.preheader))) {
                    invariant = false;
                    break;
                }
            }
            if (!invariant) continue;
            // 优化：操作数已在循环外或先一步外提，以依赖顺序插到 preheader 的终结指令前。
            inst->getParent()->moveBefore(inst, loop.preheader->getTerminator());
            changed = true;
        }
    }
    return changed;
}
} // namespace loop_opt

inline bool optimizeLoops(const CFG& cfg) {
    bool changed = false;
    for (const auto& loop : loop_opt::findLoops(cfg)) {
        if (loop_opt::hoist(loop, cfg)) changed = true;
    }
    return changed;
}
} // namespace ir
