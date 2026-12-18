#pragma once

#include "../analysis/CFG.hpp"

namespace ir {
namespace memory_optimization {
using Accesses = std::unordered_map<BasicBlock*, std::vector<Instruction*>>;

inline bool isPrivateScalar(const AllocaInst& slot) {
    if (!slot.getAllocatedType()->isScalar()) return false;
    // 优化：只有直接 load/store 的栈槽可以提升；传地址、取下标等用途可能引入别名。
    for (const auto* use : slot.getUses()) {
        auto* user = dynamic_cast<Instruction*>(use->getUser());
        if (user == nullptr) return false;
        const bool load = user->getOpcode() == Opcode::Load && use->getOperandIndex() == 0;
        const bool store = user->getOpcode() == Opcode::Store && use->getOperandIndex() == 1;
        if (!load && !store) return false;
    }
    return true;
}

// 一个定义可以是写栈槽的 store，也可以是直接产生值的 phi。
inline Value* storedValue(Instruction* definition) {
    return definition->getOpcode() == Opcode::Store ? definition->getOperand(0) : definition;
}

inline void promoteSlot(AllocaInst* slot, const Accesses& accesses, const CFG& cfg,
                        std::unordered_set<Instruction*>& dead) {
    std::unordered_map<const BasicBlock*, Instruction*> lastStore;
    std::vector<const BasicBlock*> work;
    Instruction* onlyStore = nullptr;
    std::size_t storeCount = 0;
    for (const auto& [block, operations] : accesses) {
        if (!cfg.reachable.count(block)) return;
        if (operations.front()->getOpcode() == Opcode::Load) work.push_back(block);
        for (Instruction* operation : operations) {
            if (operation->getOpcode() == Opcode::Store) {
                lastStore[block] = operation;
                onlyStore = operation;
                ++storeCount;
            }
        }
    }

    // 优化：从块内第一次写入前的读取反向传播活跃性，遇到写入即停止。
    // 若能追溯到函数入口，某条路径上可能未初始化，完整保留原栈槽。
    std::unordered_set<const BasicBlock*> liveIn;
    while (!work.empty()) {
        const BasicBlock* block = work.back();
        work.pop_back();
        if (!liveIn.insert(block).second) continue;
        if (block == slot->getParent()) return;  // slot 位于函数入口
        for (auto* previous : cfg.predecessors.at(block)) {
            if (!cfg.reachable.count(previous)) return;
            if (!lastStore.count(previous)) work.push_back(previous);
        }
    }

    std::unordered_map<const BasicBlock*, Instruction*> incoming;
    if (storeCount == 1) {
        // 优化：所有读取都经过同一写入时直接复用其值，无需在汇合处插入 phi。
        for (auto* block : liveIn) incoming[block] = onlyStore;
    } else {
        // 优化：仅在值确实需要流入的汇合块插入 phi。先建定义，再连接循环回边。
        std::vector<std::pair<const BasicBlock*, PhiInst*>> phis;
        for (auto* block : liveIn) {
            if (cfg.predecessors.at(block).size() < 2) continue;
            auto phi = std::make_unique<PhiInst>(slot->getAllocatedType());
            incoming[block] = phi.get();
            phis.emplace_back(block, phi.get());
            // CFG 提供只读块指针；这里修改的是调用方传入的可变函数。
            const_cast<BasicBlock*>(block)->prependPhi(std::move(phi));
        }

        // 单前驱链上的块沿用上游定义，同一条链只向上查找一次。
        for (auto* block : liveIn) {
            std::vector<const BasicBlock*> path;
            auto* current = block;
            Instruction* definition = nullptr;
            while (!incoming.count(current)) {
                path.push_back(current);
                current = cfg.predecessors.at(current).front();
                auto store = lastStore.find(current);
                if (store != lastStore.end()) {
                    definition = store->second;
                    break;
                }
            }
            if (definition == nullptr) definition = incoming.at(current);
            for (auto* member : path) incoming[member] = definition;
        }
        for (const auto& [block, phi] : phis) {
            for (auto* previous : cfg.predecessors.at(block)) {
                auto store = lastStore.find(previous);
                auto* definition = store == lastStore.end() ? incoming.at(previous) : store->second;
                phi->addIncoming(storedValue(definition), const_cast<BasicBlock*>(previous));
            }
        }
    }

    // 优化：把 load 的使用者接到当前定义。写入右侧若有调用，其调用指令仍然执行。
    for (const auto& [block, operations] : accesses) {
        Instruction* definition = operations.front()->getOpcode() == Opcode::Load ? incoming.at(block) : nullptr;
        for (Instruction* operation : operations) {
            if (operation->getOpcode() == Opcode::Store) definition = operation;
            else operation->replaceAllUsesWith(storedValue(definition));
            dead.insert(operation);
        }
    }
    dead.insert(slot);
}
} // namespace memory_optimization

inline bool optimizeMemory(Function& function) {
    if (function.isDeclaration()) return false;
    std::vector<AllocaInst*> slots;
    std::unordered_map<Value*, memory_optimization::Accesses> accesses;
    for (const auto& instruction : function.getEntry()->getInstructions()) {
        auto* slot = dynamic_cast<AllocaInst*>(instruction.get());
        if (slot != nullptr && memory_optimization::isPrivateScalar(*slot)) {
            slots.push_back(slot);
            accesses[slot];
        }
    }
    if (slots.empty()) return false;

    // 一次顺序遍历收集各栈槽的访问，保留每个基本块内原有的读写顺序。
    for (const auto& block : function.getBlocks()) {
        for (const auto& instruction : block->getInstructions()) {
            auto opcode = instruction->getOpcode();
            if (opcode != Opcode::Load && opcode != Opcode::Store) continue;
            auto found = accesses.find(instruction->getOperand(opcode == Opcode::Load ? 0 : 1));
            if (found != accesses.end()) found->second[block.get()].push_back(instruction.get());
        }
    }
    CFG cfg(function, false);
    std::unordered_set<Instruction*> dead;
    for (auto* slot : slots) {
        memory_optimization::promoteSlot(slot, accesses.at(slot), cfg, dead);
    }
    if (dead.empty()) return false;
    // 跨块的 store/load 仍引用 alloca，必须在释放任何一个定义前断开整批引用。
    for (auto* instruction : dead) instruction->dropAllReferences();
    for (const auto& block : function.getBlocks()) block->eraseInstructions(dead);
    return true;
}
} // namespace ir
