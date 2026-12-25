#pragma once

#include "../../diagnostic.hpp"
#include "../ir/Instructions.hpp"
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace ir {
// CFG 从终结指令推导，每次分析重新构造，避免使用过期缓存。
class CFG {
    using Block = const BasicBlock*;
    std::unordered_map<Block, std::pair<std::size_t, std::size_t>> dominanceIntervals;

public:
    std::unordered_map<const BasicBlock*, std::vector<const BasicBlock*>> predecessors;
    std::unordered_map<const BasicBlock*, std::vector<const BasicBlock*>> successors;
    std::unordered_set<const BasicBlock*> reachable;

    bool dominates(Block ancestor, Block block) const {
        auto a = dominanceIntervals.find(ancestor), b = dominanceIntervals.find(block);
        return a != dominanceIntervals.end() && b != dominanceIntervals.end() &&
            a->second.first <= b->second.first && b->second.first < a->second.second;
    }

    explicit CFG(const Function& function) {
        for (const auto& block : function.getBlocks()) {
            predecessors[block.get()];
            successors[block.get()];
        }
        for (const auto& block : function.getBlocks()) {
            const auto* branch = dynamic_cast<const BranchInst*>(block->getTerminator());
            if (branch == nullptr) continue;
            for (std::size_t i = branch->isConditional() ? 1 : 0; i < branch->getOperandCount(); ++i) {
                auto* target = dynamic_cast<const BasicBlock*>(branch->getOperand(i));
                if (target == nullptr || target->getParent() != &function) throw std::logic_error(COMPILER_DIAG("Invalid branch target"));
                auto& next = successors[block.get()];
                if (std::find(next.begin(), next.end(), target) != next.end()) continue;
                next.push_back(target);
                predecessors[target].push_back(block.get());
            }
        }
        if (function.isDeclaration()) return;
        const auto* entry = function.getEntry();
        std::vector<Block> reversePostorder;
        std::vector<std::pair<Block, std::size_t>> work = {{entry, 0}};
        reachable.insert(entry);
        while (!work.empty()) {
            auto& [block, edge] = work.back();
            const auto& targets = successors.at(block);
            if (edge == targets.size()) {
                reversePostorder.push_back(block);
                work.pop_back();
            } else {
                auto next = targets[edge++];
                if (reachable.insert(next).second) work.emplace_back(next, 0);
            }
        }
        std::reverse(reversePostorder.begin(), reversePostorder.end());
        buildDominatorTree(reversePostorder);
    }

private:
    void buildDominatorTree(const std::vector<Block>& reversePostorder) {
        const auto entry = reversePostorder.front();
        std::unordered_map<Block, std::vector<Block>> dominatorChildren;
        // 优化：按 CFG 逆后序迭代直接支配节点，避免为每个块存储整个支配集合。
        std::unordered_map<Block, std::size_t> order;
        std::unordered_map<Block, Block> idom;
        for (auto* block : reversePostorder) {
            order.emplace(block, order.size());
            dominatorChildren[block];
        }
        idom.emplace(entry, entry);
        auto intersect = [&](Block x, Block y) {
            while (x != y) {
                if (order.at(x) > order.at(y)) x = idom.at(x);
                else y = idom.at(y);
            }
            return x;
        };
        bool changed;
        do {
            changed = false;
            for (std::size_t i = 1; i < reversePostorder.size(); ++i) {
                auto block = reversePostorder[i];
                Block ancestor = nullptr;
                for (auto previous : predecessors.at(block)) {
                    if (!idom.count(previous)) continue;
                    ancestor = ancestor ? intersect(ancestor, previous) : previous;
                }
                if (!ancestor) continue;
                auto& parent = idom[block];
                if (parent != ancestor) {
                    parent = ancestor;
                    changed = true;
                }
            }
        } while (changed);
        for (std::size_t i = 1; i < reversePostorder.size(); ++i) {
            auto block = reversePostorder[i];
            dominatorChildren.at(idom.at(block)).push_back(block);
        }

        // 优化：支配树子树的编号连续，支配判断只需检查两个编号区间。
        std::size_t number = 0;
        dominanceIntervals[entry].first = number++;
        std::vector<std::pair<Block, std::size_t>> work = {{entry, 0}};
        while (!work.empty()) {
            auto& [block, child] = work.back();
            const auto& children = dominatorChildren.at(block);
            if (child == children.size()) {
                dominanceIntervals.at(block).second = number;
                work.pop_back();
            } else {
                auto next = children[child++];
                dominanceIntervals[next].first = number++;
                work.emplace_back(next, 0);
            }
        }
    }
};
} // namespace ir
