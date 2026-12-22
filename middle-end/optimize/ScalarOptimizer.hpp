
#pragma once

#include "../analysis/CFG.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ir {
namespace scalar_opt {

// 优化：除法遵循操作数自身的位宽，除零和有符号最小值除以 -1 留待运行时处理。
inline bool mayTrap(const Instruction& inst) {
    const Opcode op = inst.getOpcode();
    const bool signedOp = op == Opcode::SDiv || op == Opcode::SRem;
    if (!signedOp && op != Opcode::UDiv && op != Opcode::URem) return false;
    const auto* divisor = dynamic_cast<const ConstantInt*>(inst.getOperand(1));
    if (!divisor || divisor->getBits() == 0) return true;
    if (!signedOp || divisor->getSignedValue() != -1) return false;
    const auto* dividend = dynamic_cast<const ConstantInt*>(inst.getOperand(0));
    const auto minimum = -(std::int64_t{1} << (inst.getType()->getBitWidth() - 1));
    return !dividend || dividend->getSignedValue() == minimum;
}

inline Value* simplifyBinary(Instruction& inst) {
    const Opcode op = inst.getOpcode();
    const Type* type = inst.getType();
    Value* left = inst.getOperand(0);
    Value* right = inst.getOperand(1);
    const auto* a = dynamic_cast<const ConstantInt*>(left);
    const auto* b = dynamic_cast<const ConstantInt*>(right);
    auto integer = [type](std::int64_t n) { return type->getContext().getInt(type, n); };

    // 优化：用无符号位模式计算加、减、乘，再由 IRContext 截回目标位宽。
    if (a && b && !mayTrap(inst)) {
        const std::uint32_t x = a->getBits(), y = b->getBits();
        switch (op) {
            case Opcode::Add: return integer(x + y);
            case Opcode::Sub: return integer(x - y);
            case Opcode::Mul: return integer(x * y);
            case Opcode::SDiv: return integer(a->getSignedValue() / b->getSignedValue());
            case Opcode::SRem: return integer(a->getSignedValue() % b->getSignedValue());
            case Opcode::UDiv: return integer(x / y);
            case Opcode::URem: return integer(x % y);
            default: break;
        }
    }

    // 优化：恒等式只替换 SSA 结果；实参中的调用仍由副作用规则保留。
    switch (op) {
        case Opcode::Add:
            if (a && a->getBits() == 0) return right;
            if (b && b->getBits() == 0) return left;
            break;
        case Opcode::Sub:
            if (left == right) return integer(0);
            if (b && b->getBits() == 0) return left;
            break;
        case Opcode::Mul:
            if ((a && a->getBits() == 0) || (b && b->getBits() == 0)) return integer(0);
            if (a && a->getBits() == 1) return right;
            if (b && b->getBits() == 1) return left;
            break;
        case Opcode::SDiv: case Opcode::SRem:
            if (b && b->getSignedValue() == 1) return op == Opcode::SDiv ? left : integer(0);
            break;
        case Opcode::UDiv: case Opcode::URem:
            if (b && b->getBits() == 1) return op == Opcode::UDiv ? left : integer(0);
            break;
        default: break;
    }
    return nullptr;
}

inline Value* simplifyCompare(ICmpInst& inst) {
    Value* left = inst.getOperand(0);
    Value* right = inst.getOperand(1);
    const auto* a = dynamic_cast<const ConstantInt*>(left);
    const auto* b = dynamic_cast<const ConstantInt*>(right);
    const std::string& predicate = inst.getPredicate();
    if ((a && b) || left == right) {
        // 同一 SSA 值比较时，用一对相等的零代表它们的相对大小。
        const bool signedCmp = !predicate.empty() && predicate.front() == 's';
        auto number = [signedCmp](const ConstantInt* c) -> std::int64_t {
            if (!c) return 0;
            return signedCmp ? c->getSignedValue() : c->getBits();
        };
        const auto x = number(a), y = number(b);
        std::optional<bool> result;
        if (predicate == "eq") result = x == y;
        else if (predicate == "ne") result = x != y;
        else if (predicate == "slt" || predicate == "ult") result = x < y;
        else if (predicate == "sle" || predicate == "ule") result = x <= y;
        else if (predicate == "sgt" || predicate == "ugt") result = x > y;
        else if (predicate == "sge" || predicate == "uge") result = x >= y;
        if (result) return inst.getType()->getContext().getInt(inst.getType(), *result);
    }
    // 优化：条件翻译常生成 zext i1、icmp ne 0，分支可以直接使用原 i1。
    if (a) {
        std::swap(left, right);
        std::swap(a, b);
    }
    if (b && ((predicate == "ne" && b->getBits() == 0) ||
              (predicate == "eq" && b->getBits() == 1))) {
        if (auto* ext = dynamic_cast<CastInst*>(left); ext && ext->getOpcode() == Opcode::ZExt)
            left = ext->getOperand(0);
        if (left->getType()->isInteger(1)) return left;
    }
    return nullptr;
}

inline Value* simplify(Instruction& inst) {
    switch (inst.getOpcode()) {
        case Opcode::Add: case Opcode::Sub: case Opcode::Mul:
        case Opcode::SDiv: case Opcode::UDiv: case Opcode::SRem: case Opcode::URem:
            return simplifyBinary(inst);
        case Opcode::ICmp:
            return simplifyCompare(static_cast<ICmpInst&>(inst));
        case Opcode::ZExt: case Opcode::Trunc: {
            Value* input = inst.getOperand(0);
            if (const auto* c = dynamic_cast<ConstantInt*>(input))
                return inst.getType()->getContext().getInt(inst.getType(), c->getBits());
            auto* ext = dynamic_cast<CastInst*>(input);
            if (inst.getOpcode() == Opcode::Trunc && ext && ext->getOpcode() == Opcode::ZExt &&
                ext->getOperand(0)->getType() == inst.getType()) return ext->getOperand(0);
            break;
        }
        case Opcode::GetElementPtr: {
            const auto* index = dynamic_cast<ConstantInt*>(inst.getOperand(1));
            if (index && index->getBits() == 0 && inst.getType() == inst.getOperand(0)->getType())
                return inst.getOperand(0);
            break;
        }
        default: break;
    }
    return nullptr;
}

// 优化：纯表达式按操作码、结果类型、谓词和 SSA 操作数匹配，地址计算也可复用。
struct Expression {
    Opcode opcode;
    const Type* type;
    const Value* left;
    const Value* right;
    std::string_view predicate;

    bool operator==(const Expression& other) const {
        return opcode == other.opcode && type == other.type && left == other.left &&
               right == other.right && predicate == other.predicate;
    }
};

struct ExpressionHash {
    std::size_t operator()(const Expression& e) const {
        std::size_t hash = static_cast<std::size_t>(e.opcode);
        auto combine = [&hash](std::size_t part) {
            hash ^= part + 0x9e3779b9u + (hash << 6) + (hash >> 2);
        };
        std::hash<const void*> pointerHash;
        combine(pointerHash(e.type));
        combine(pointerHash(e.left));
        combine(pointerHash(e.right));
        combine(std::hash<std::string_view>{}(e.predicate));
        return hash;
    }
};

inline std::optional<Expression> expressionFor(const Instruction& inst) {
    const Opcode op = inst.getOpcode();
    std::string_view predicate;
    switch (op) {
        case Opcode::ICmp: predicate = static_cast<const ICmpInst&>(inst).getPredicate(); break;
        case Opcode::Add: case Opcode::Sub: case Opcode::Mul:
        case Opcode::SDiv: case Opcode::UDiv: case Opcode::SRem: case Opcode::URem:
        case Opcode::Trunc: case Opcode::ZExt: case Opcode::GetElementPtr: break;
        default: return std::nullopt;
    }
    Expression key{op, inst.getType(), inst.getOperand(0),
                   inst.getOperandCount() == 2 ? inst.getOperand(1) : nullptr, predicate};
    const bool commutative = op == Opcode::Add || op == Opcode::Mul || predicate == "eq" || predicate == "ne";
    if (commutative && std::less<const Value*>{}(key.right, key.left))
        std::swap(key.left, key.right);
    return key;
}

struct AvailableValues {
    using Memory = std::unordered_map<Value*, Value*>;
    std::unordered_map<Expression, Instruction*, ExpressionHash> expressions;
    std::vector<Expression> introduced;

    void leaveScope(std::size_t checkpoint) {
        while (introduced.size() > checkpoint) {
            expressions.erase(introduced.back());
            introduced.pop_back();
        }
    }

    void rewrite(const BasicBlock& block, Memory& memory, std::unordered_set<Instruction*>& replaced) {
        for (const auto& item : block.getInstructions()) {
            Instruction* inst = item.get();
            Value* result = simplify(*inst);
            if (!result) {
                if (auto key = expressionFor(*inst)) {
                    auto [position, inserted] = expressions.emplace(*key, inst);
                    if (inserted) introduced.push_back(*key);
                    else result = position->second;
                } else if (inst->getOpcode() == Opcode::Load) {
                    // 优化：同一地址中间没有写入时，复用先前的读取或写入值。
                    auto [position, inserted] = memory.emplace(inst->getOperand(0), inst);
                    if (!inserted) result = position->second;
                }
            }
            // 任意 store 或 call 都可能经别名改写地址，清空内存记录后只登记本次写入。
            if (inst->writesMemory()) {
                memory.clear();
                if (inst->getOpcode() == Opcode::Store) {
                    memory.emplace(inst->getOperand(1), inst->getOperand(0));
                }
            }
            if (result) {
                inst->replaceAllUsesWith(result);
                replaced.insert(inst);
            }
        }
    }
};

inline void rewriteAvailableValues(const Function& function, const CFG& cfg,
                                   std::unordered_set<Instruction*>& replaced) {
    if (function.isDeclaration()) return;
    struct Visit {
        const BasicBlock* block;
        AvailableValues::Memory memory;
        std::size_t checkpoint = 0;  // block 为空时退出当前支配树作用域。
    };
    AvailableValues values;
    std::vector<Visit> work = {{function.getEntry(), {}}};
    while (!work.empty()) {
        auto visit = std::move(work.back());
        work.pop_back();
        if (!visit.block) {
            values.leaveScope(visit.checkpoint);
            continue;
        }
        // 优化：全局值编号沿支配树共享纯表达式。离开子树时撤销登记，防止跨互斥分支误用。
        auto checkpoint = values.introduced.size();
        const auto* block = visit.block;
        values.rewrite(*block, visit.memory, replaced);
        work.push_back({nullptr, {}, checkpoint});

        // 内存状态仍只沿唯一前驱边传递，汇合路径中可能有写入或调用。
        auto inherits = [&](const BasicBlock* child) {
            const auto& predecessors = cfg.predecessors.at(child);
            return predecessors.size() == 1 && predecessors.front() == block;
        };
        const auto& children = cfg.dominatorChildren.at(block);
        auto remaining = std::count_if(children.begin(), children.end(), inherits);
        for (auto child = children.rbegin(); child != children.rend(); ++child) {
            AvailableValues::Memory memory;
            if (inherits(*child)) memory = --remaining == 0 ? std::move(visit.memory) : visit.memory;
            work.push_back({*child, std::move(memory)});
        }
    }
    for (const auto& block : function.getBlocks()) {
        if (cfg.reachable.count(block.get())) continue;
        AvailableValues::Memory memory;
        values.rewrite(*block, memory, replaced);
        values.leaveScope(0);
    }
}

} // namespace scalar_opt

inline bool optimizeScalars(Function& function, const CFG& cfg) {
    std::unordered_set<Instruction*> replaced;
    scalar_opt::rewriteAvailableValues(function, cfg, replaced);

    // 优化：从写内存、函数调用、终结指令和可能发生异常的除法反向标记。
    // 一起删除未标记的定义，可以清理相互引用、但对程序输出无贡献的 Phi 环。
    std::unordered_set<Instruction*> live;
    std::vector<Instruction*> work;
    auto mark = [&](Instruction* inst) {
        if (live.insert(inst).second) work.push_back(inst);
    };
    for (const auto& block : function.getBlocks()) {
        for (const auto& inst : block->getInstructions()) {
            if (!replaced.count(inst.get()) && (inst->hasSideEffects() || scalar_opt::mayTrap(*inst)))
                mark(inst.get());
        }
    }
    while (!work.empty()) {
        Instruction* inst = work.back();
        work.pop_back();
        for (std::size_t i = 0; i < inst->getOperandCount(); ++i) {
            if (auto* operand = dynamic_cast<Instruction*>(inst->getOperand(i))) mark(operand);
        }
    }
    std::unordered_set<Instruction*> dead;
    for (const auto& block : function.getBlocks()) {
        for (const auto& inst : block->getInstructions()) {
            if (!live.count(inst.get())) dead.insert(inst.get());
        }
    }
    if (dead.empty()) return false;
    for (Instruction* inst : dead) inst->dropAllReferences();
    for (const auto& block : function.getBlocks()) block->eraseInstructions(dead);
    return true;
}

inline bool optimizeScalars(Function& function) {
    return optimizeScalars(function, CFG(function));
}

} // namespace ir
