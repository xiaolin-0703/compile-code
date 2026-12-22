#pragma once

#include "../machine-ir/MachineIR.hpp"
#include <algorithm>
#include <numeric>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace mips {
namespace regalloc {
using RegSet = std::unordered_set<std::size_t>;

struct Block {
    std::size_t begin, end;
    std::vector<std::size_t> successors;
    RegSet uses, defs, liveIn, liveOut;
};

inline bool conditional(const Instruction& inst) {
    return !oppositeBranch(inst.opcode).empty();
}

// 访存的地址也是源操作数。立即数、标签和物理寄存器不参与着色。
template<class Inst, class Visit>
void forEachVirtualUse(Inst& inst, Visit visit) {
    for (auto& operand : inst.operands) {
        auto* value = std::get_if<Value>(&operand);
        if (auto* memory = std::get_if<Memory>(&operand)) value = &memory->address;
        if (value != nullptr) {
            if (auto* reg = std::get_if<VirtualRegister>(value)) visit(*value, reg->id);
        }
    }
}

inline std::vector<Block> buildBlocks(const Function& function) {
    const auto& body = function.body;
    std::vector<Block> blocks;
    std::unordered_map<std::string, std::size_t> labels;
    bool startsBlock = true;
    for (std::size_t i = 0; i < body.size(); ++i) {
        const auto* label = std::get_if<Label>(&body[i]);
        if (startsBlock || label) blocks.push_back(Block{i, i + 1, {}, {}, {}, {}, {}});
        Block& block = blocks.back();
        block.end = i + 1;
        startsBlock = false;
        if (label) {
            labels.emplace(label->name, blocks.size() - 1);
            continue;
        }
        const auto& inst = std::get<Instruction>(body[i]);
        forEachVirtualUse(inst, [&](const Value&, std::size_t id) {
            if (!block.defs.count(id)) block.uses.insert(id);
        });
        if (inst.destination) {
            if (auto* reg = std::get_if<VirtualRegister>(&*inst.destination)) block.defs.insert(reg->id);
        }
        startsBlock = conditional(inst) || inst.opcode == "j";
    }
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        auto& block = blocks[i];
        const auto* tail = std::get_if<Instruction>(&body[block.end - 1]);
        if (tail && (conditional(*tail) || tail->opcode == "j")) {
            const auto& target = std::get<Label>(tail->operands.back());
            block.successors.push_back(labels.at(target.name));
        }
        if ((!tail || tail->opcode != "j") && i + 1 < blocks.size()) block.successors.push_back(i + 1);
    }
    return blocks;
}

// 优化：在机器基本块上反向求活跃变量。迭代至稳定以覆盖循环回边。
inline void computeLiveness(std::vector<Block>& blocks) {
    bool changed;
    do {
        changed = false;
        for (auto it = blocks.rbegin(); it != blocks.rend(); ++it) {
            RegSet out;
            for (auto next : it->successors) {
                out.insert(blocks[next].liveIn.begin(), blocks[next].liveIn.end());
            }
            RegSet in = it->uses;
            for (auto id : out) {
                if (!it->defs.count(id)) in.insert(id);
            }
            it->liveOut = std::move(out);
            if (it->liveIn != in) {
                it->liveIn = std::move(in);
                changed = true;
            }
        }
    } while (changed);
}

// $t0–$t2、$t9 留给汇编打印器展开指令与大栈偏移。
inline constexpr std::array<Register, 14> colors{{
    {"$t3"}, {"$t4"}, {"$t5"}, {"$t6"}, {"$t7"}, {"$t8"},
    {"$s0"}, {"$s1"}, {"$s2"}, {"$s3"}, {"$s4"}, {"$s5"}, {"$s6"}, {"$s7"}
}};
inline constexpr std::size_t firstSaved = 6;

// 只折叠相邻指令之间唯一的一次使用。不能越过标签、调用或其他参数的赋值。
// 例如 addiu %x, ... ; move $a0, %x 可直接写入 $a0，返回值也可直接从 $v0 读取。
inline void foldCallMoves(Function& function) {
    std::vector<std::size_t> uses(function.virtualRegisters);
    for (const auto& statement : function.body) {
        if (const auto* inst = std::get_if<Instruction>(&statement)) {
            forEachVirtualUse(*inst, [&](const Value&, std::size_t id) { ++uses[id]; });
        }
    }
    auto& body = function.body;
    std::size_t end = 0;
    for (std::size_t i = 0; i < body.size(); ++i) {
        auto* prev = end ? std::get_if<Instruction>(&body[end - 1]) : nullptr;
        auto* inst = std::get_if<Instruction>(&body[i]);
        const auto* dest = prev && prev->destination ? std::get_if<VirtualRegister>(&*prev->destination) : nullptr;
        if (inst && dest && uses[dest->id] == 1) {
            if (inst->opcode == "move" && std::holds_alternative<Register>(*inst->destination)) {
                const auto* src = std::get_if<VirtualRegister>(&std::get<Value>(inst->operands.front()));
                if (src && src->id == dest->id) {
                    prev->destination = inst->destination;
                    continue;
                }
            }
            if (prev->opcode == "move") {
                const auto& source = std::get<Value>(prev->operands.front());
                if (std::holds_alternative<Register>(source)) {
                    forEachVirtualUse(*inst, [&](Value& value, std::size_t id) {
                        if (id == dest->id) {
                            value = source;
                            --end;
                        }
                    });
                }
            }
        }
        if (i != end) body[end] = std::move(body[i]);
        ++end;
    }
    body.resize(end);
}

inline void allocate(Function& function) {
    const auto count = function.virtualRegisters;
    if (count == 0) return;
    foldCallMoves(function);
    auto blocks = buildBlocks(function);
    computeLiveness(blocks);

    // 优化：定义与其后的活跃值相冲突。跨 jal 仍活跃的值只能分配保存寄存器或栈槽。
    std::vector<RegSet> conflicts(count);
    std::vector<std::vector<std::size_t>> movePartners(count);
    std::vector<bool> acrossCall(count);
    std::vector<std::size_t> references(count);
    for (const auto& block : blocks) {
        RegSet live = block.liveOut;
        for (auto i = block.end; i > block.begin; --i) {
            const auto* inst = std::get_if<Instruction>(&function.body[i - 1]);
            if (!inst) continue;
            if (inst->opcode == "jal") {
                for (auto id : live) acrossCall[id] = true;
            }
            if (inst->destination) {
                if (auto* reg = std::get_if<VirtualRegister>(&*inst->destination)) {
                    const auto id = reg->id;
                    if (inst->opcode == "move") {
                        const auto& source = std::get<Value>(inst->operands.front());
                        if (const auto* other = std::get_if<VirtualRegister>(&source)) {
                            movePartners[id].push_back(other->id);
                            movePartners[other->id].push_back(id);
                        }
                    }
                    live.erase(id);
                    for (auto other : live) {
                        conflicts[id].insert(other);
                        conflicts[other].insert(id);
                    }
                }
            }
            forEachVirtualUse(*inst, [&](const Value&, std::size_t id) {
                ++references[id];
                live.insert(id);
            });
        }
    }

    // 优化：按引用次数优先着色，不冲突的值复用寄存器。仅为溢出值紧凑分配栈槽。
    std::vector<std::size_t> order(count);
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) {
        if (references[a] != references[b]) return references[a] > references[b];
        return conflicts[a].size() > conflicts[b].size();
    });
    std::vector<std::size_t> color(count, colors.size());
    std::vector<Destination> locations(count);
    std::array<bool, colors.size()> used{};
    std::size_t spilled = 0;
    for (auto id : order) {
        std::array<bool, colors.size()> unavailable{};
        for (auto neighbor : conflicts[id]) {
            if (color[neighbor] < colors.size()) unavailable[color[neighbor]] = true;
        }
        auto c = acrossCall[id] ? firstSaved : std::size_t{0};
        while (c < colors.size() && unavailable[c]) ++c;
        color[id] = c;
    }
    // 优化：着色完成后再看复制两端，只有能严格减少 move 才换色。
    // 不改变溢出集合，也不允许跨调用的值占用临时寄存器。
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        const auto id = *it;
        if (color[id] == colors.size() || movePartners[id].empty()) continue;
        std::array<std::size_t, colors.size()> benefit{};
        for (auto other : movePartners[id]) {
            if (color[other] < colors.size()) ++benefit[color[other]];
        }
        for (auto other : conflicts[id]) {
            if (color[other] < colors.size()) benefit[color[other]] = 0;
        }
        for (auto c = acrossCall[id] ? firstSaved : std::size_t{0}; c < colors.size(); ++c) {
            if (benefit[c] > benefit[color[id]]) color[id] = c;
        }
    }
    for (auto id : order) {
        const auto c = color[id];
        if (c == colors.size()) locations[id] = VirtualRegister{spilled++};
        else {
            used[c] = true;
            locations[id] = colors[c];
        }
    }
    for (auto& statement : function.body) {
        auto* inst = std::get_if<Instruction>(&statement);
        if (!inst) continue;
        forEachVirtualUse(*inst, [&](Value& value, std::size_t id) {
            std::visit([&](auto location) { value = location; }, locations[id]);
        });
        if (inst->destination) {
            if (auto* reg = std::get_if<VirtualRegister>(&*inst->destination)) {
                *inst->destination = locations[reg->id];
            }
        }
    }
    function.virtualRegisters = spilled;

    // 优化：仅保存本函数实际使用的 $s 寄存器。所有返回边均汇合到末尾的出口标签。
    if (function.label.name == "main") return;
    std::vector<Statement> saves;
    for (auto c = firstSaved; c < colors.size(); ++c) {
        if (!used[c]) continue;
        Memory slot{StackAddress{StackArea::Local, function.locals.size()}};
        function.locals.push_back({4, 4});
        saves.emplace_back(Instruction{"sw", std::nullopt, {Value(colors[c]), slot}});
        function.body.emplace_back(Instruction{"lw", colors[c], {slot}});
    }
    function.body.insert(function.body.begin(), saves.begin(), saves.end());
}
} // namespace regalloc
} // namespace mips
