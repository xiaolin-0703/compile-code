#pragma once

#include "CFGOptimizer.hpp"
#include "CodeMotion.hpp"
#include "LeafInliner.hpp"
#include "LoopOptimizer.hpp"
#include "MemoryOptimizer.hpp"
#include "ScalarOptimizer.hpp"

namespace ir {
inline void optimizeFunction(Function& function) {
    // 优化：剪枝可使内存值唯一；提升后的值又可暴露常量分支，故迭代至稳定。
    bool changed;
    do {
        changed = optimizeCFG(function);
        if (optimizeMemory(function)) changed = true;
        const CFG cfg(function);
        if (optimizeScalars(function, cfg)) changed = true;
        if (optimizeLoops(cfg)) changed = true;
        if (sinkConditionalExpressions(cfg)) changed = true;
    } while (changed);
}

inline void optimize(Module& module) {
    for (const auto& function : module.getFunctions()) {
        if (!function->isDeclaration()) optimizeFunction(*function);
    }
    // 优化：先消去形参的栈槽，再内联短叶函数，利用实参继续折叠和复用。
    for (const auto& function : module.getFunctions()) {
        if (inlineSmallLeaves(*function)) optimizeFunction(*function);
    }
}
} // namespace ir
