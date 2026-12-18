#pragma once

#include "../machine-ir/MachineIR.hpp"
#include "../../middle-end/analysis/CFG.hpp"
#include "../../middle-end/ir/Instructions.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace mips {

class MipsLowering {
    const ir::Module& module;
    std::unordered_map<const ir::GlobalVariable*, Label> globalLabels;
    std::unordered_map<const ir::Function*, Label> functionLabels;
    std::unordered_map<const ir::BasicBlock*, Label> blockLabels;
    std::unordered_map<const ir::Value*, Value> values;
    std::unordered_map<const ir::Value*, std::unordered_map<std::int64_t, VirtualRegister>> blockQuotients;
    Function function;
    std::size_t nextLabel = 0;

    static std::int64_t alignment(const ir::Type* type) {
        if (type->isArray()) return alignment(type->getElementType());
        if (type->isInteger(1) || type->isInteger(8)) return 1;
        if (type->isInteger(32) || type->isPointer()) return 4;
        throw std::logic_error("Unsupported MIPS storage type: " + type->toString());
    }

    static std::int64_t sizeOf(const ir::Type* type) {
        if (!type->isArray()) return alignment(type);
        const auto elementSize = sizeOf(type->getElementType());
        if (elementSize == 0) return 0;
        if (type->getArrayLength() > std::numeric_limits<std::int32_t>::max() / std::uint64_t(elementSize)) {
            throw std::logic_error("MIPS array exceeds the address range");
        }
        return static_cast<std::int64_t>(type->getArrayLength()) * elementSize;
    }

    static bool isByteAccess(const ir::Type* type) {
        if (!type->isScalar()) throw std::logic_error("MIPS load/store requires a scalar");
        return sizeOf(type) == 1;
    }

    VirtualRegister newRegister() { return {function.virtualRegisters++}; }

    Label localLabel() {
        return {function.label.name + "_local_" + std::to_string(nextLabel++)};
    }

    void mark(const Label& label) {
        // 优化：课程 MARS 关闭延迟槽，目标紧邻当前跳转时可直接顺序执行。
        if (!function.body.empty()) {
            const auto* last = std::get_if<Instruction>(&function.body.back());
            if (last && last->opcode == "j" && std::get<Label>(last->operands[0]).name == label.name) {
                function.body.back() = label;
                return;
            }
        }
        function.body.emplace_back(label);
    }

    void emit(std::string_view opcode, std::vector<Operand> operands = {}) {
        function.body.emplace_back(Instruction{opcode, std::nullopt, std::move(operands)});
    }

    void define(std::string_view opcode, Destination destination, std::vector<Operand> operands) {
        function.body.emplace_back(Instruction{opcode, destination, std::move(operands)});
    }

    Value read(const ir::Value* value) const {
        if (const auto* integer = dynamic_cast<const ir::ConstantInt*>(value)) {
            return integer->getType()->isInteger(32)
                ? integer->getSignedValue() : std::int64_t(integer->getBits());
        }
        if (const auto* global = dynamic_cast<const ir::GlobalVariable*>(value)) {
            return globalLabels.at(global);
        }
        const auto found = values.find(value);
        if (found != values.end()) return found->second;
        throw std::logic_error("Missing MIPS operand");
    }

    VirtualRegister result(const ir::Instruction& instruction) const {
        return std::get<VirtualRegister>(values.at(&instruction));
    }

    struct ComparisonBranch {
        std::string_view opcode;
        const ir::Value* left;
        const ir::Value* right;
    };

    static std::optional<ComparisonBranch> comparisonBranch(const ir::ICmpInst& compare) {
        const auto& predicate = compare.getPredicate();
        const auto* left = compare.getOperand(0);
        const auto* right = compare.getOperand(1);
        if (predicate == "eq" || predicate == "ne") {
            return ComparisonBranch{predicate == "eq" ? "beq" : "bne", left, right};
        }
        if (!left->getType()->isInteger(32)) return std::nullopt;
        auto isZero = [](const ir::Value* value) {
            auto* constant = dynamic_cast<const ir::ConstantInt*>(value);
            return constant && constant->getBits() == 0;
        };
        const bool reverse = isZero(left);
        if (reverse) std::swap(left, right);
        if (!isZero(right)) return std::nullopt;
        std::string_view opcode;
        if (predicate == "slt") opcode = reverse ? "bgtz" : "bltz";
        if (predicate == "sle") opcode = reverse ? "bgez" : "blez";
        if (predicate == "sgt") opcode = reverse ? "bltz" : "bgtz";
        if (predicate == "sge") opcode = reverse ? "blez" : "bgez";
        if (opcode.empty()) return std::nullopt;
        return ComparisonBranch{opcode, left, nullptr};
    }

    static bool usedByBranchOnly(const ir::ICmpInst& compare) {
        if (compare.getUseCount() != 1) return false;
        const auto* use = *compare.getUses().begin();
        const auto* branch = dynamic_cast<const ir::BranchInst*>(use->getUser());
        return branch && branch->isConditional() && use->getOperandIndex() == 0 &&
            branch->getParent() == compare.getParent();
    }

    bool needsResult(const ir::Instruction& instruction) const {
        // 优化：保留有副作用的调用，仅在返回值有使用者时才分配位置和复制 $v0。
        if (const auto* compare = dynamic_cast<const ir::ICmpInst*>(&instruction)) {
            return !usedByBranchOnly(*compare) || !comparisonBranch(*compare);
        }
        return !instruction.getType()->isVoid() &&
               (instruction.getOpcode() != ir::Opcode::Call || !instruction.useEmpty());
    }

    static std::int64_t mask(const ir::Type* type) {
        return (std::int64_t{1} << type->getBitWidth()) - 1;
    }

    Value signExtend(Value value, const ir::Type* type) {
        if (type->isInteger(32)) return value;
        if (const auto* bits = std::get_if<std::int64_t>(&value)) {
            const auto signBit = std::int64_t{1} << (type->getBitWidth() - 1);
            return (*bits ^ signBit) - signBit;
        }
        const std::int64_t shift = 32 - type->getBitWidth();
        const auto extended = newRegister();
        define("sll", extended, {value, shift});
        define("sra", extended, {Value(extended), shift});
        return extended;
    }

    static std::optional<std::int64_t> powerOfTwoShift(std::int64_t positive) {
        if (positive <= 0 || (positive & (positive - 1)) != 0) return std::nullopt;
        std::int64_t shift = 0;
        while (positive > 1) {
            positive >>= 1;
            ++shift;
        }
        return shift;
    }

    // 优化：小加数放进指令的有符号 16 位立即数字段，较大的常量仍由打印器装入寄存器。
    void addValues(VirtualRegister destination, Value left, Value right) {
        if (std::holds_alternative<std::int64_t>(left)) std::swap(left, right);
        const auto* immediate = std::get_if<std::int64_t>(&right);
        if (immediate && fitsSignedImmediate(*immediate)) {
            define("addiu", destination, {left, *immediate});
        } else {
            define("addu", destination, {left, right});
        }
    }

    // 优化：±2^k 乘法只保留低位，用左移和可选的取负实现，适用于负被乘数。
    void multiply(VirtualRegister destination, Value left, Value right) {
        if (std::holds_alternative<std::int64_t>(left)) std::swap(left, right);
        if (const auto* factor = std::get_if<std::int64_t>(&right)) {
            const auto shift = powerOfTwoShift(*factor < 0 ? -*factor : *factor);
            if (shift) {
                define("sll", destination, {left, *shift});
                if (*factor < 0) define("subu", destination, {Value(zeroRegister), Value(destination)});
                return;
            }
            // 优化：3、5、7 等接近 2 的幂的系数用两条普通指令完成，省去装载常量和乘法。
            const auto magnitude = *factor < 0 ? -*factor : *factor;
            const auto above = powerOfTwoShift(magnitude + 1);
            const auto below = powerOfTwoShift(magnitude - 1);
            if ((above && *above < 32) || (*factor > 0 && below)) {
                const bool subtract = above && *above < 32;
                const auto shifted = newRegister();
                define("sll", shifted, {left, subtract ? *above : *below});
                if (subtract && *factor < 0) define("subu", destination, {left, Value(shifted)});
                else define(subtract ? "subu" : "addu", destination, {Value(shifted), left});
                return;
            }
        }
        define("mul", destination, {left, right});
    }

    static bool onlyComparedWithZero(const ir::Instruction& value) {
        for (const auto* use : value.getUses()) {
            const auto* cmp = dynamic_cast<const ir::ICmpInst*>(use->getUser());
            if (!cmp || (cmp->getPredicate() != "eq" && cmp->getPredicate() != "ne")) return false;
            const auto* other = dynamic_cast<const ir::ConstantInt*>(cmp->getOperand(1 - use->getOperandIndex()));
            if (!other || other->getBits() != 0) return false;
        }
        return true;
    }

    // 优化：除数为 2 的幂时，无符号除法用逻辑右移，取余用掩码或一对移位。
    // 有符号除法先给负数加上 2^k - 1，再算术右移，以保持向零取整。
    bool lowerPowerOfTwoDivision(const ir::Instruction& instruction, Value dividend) {
        using ir::Opcode;
        const auto* constant = dynamic_cast<const ir::ConstantInt*>(instruction.getOperand(1));
        if (!constant) return false;
        const auto opcode = instruction.getOpcode();
        const bool isSigned = opcode == Opcode::SDiv || opcode == Opcode::SRem;
        const bool remainder = opcode == Opcode::SRem || opcode == Opcode::URem;
        const std::int64_t divisor = isSigned ? constant->getSignedValue() : std::int64_t(constant->getBits());
        const auto shift = powerOfTwoShift(divisor < 0 ? -divisor : divisor);
        // ±1 交给标量化简及原有除法路径，避免 32 位移位或改变 MIN / -1 的处理。
        if (!shift || *shift == 0) return false;
        const auto destination = result(instruction);
        // 有符号余数只用于判零时，负数也可直接检查低 k 位。
        if (isSigned && remainder && *shift <= 16 && onlyComparedWithZero(instruction)) {
            define("andi", destination, {dividend, (std::int64_t{1} << *shift) - 1});
            return true;
        }
        if (!isSigned) {
            if (!remainder) define("srl", destination, {dividend, *shift});
            else if (divisor - 1 <= 65535) define("andi", destination, {dividend, divisor - 1});
            else {
                define("sll", destination, {dividend, 32 - *shift});
                define("srl", destination, {Value(destination), 32 - *shift});
            }
            return true;
        }
        dividend = signExtend(dividend, instruction.getType());
        const auto quotient = remainder ? newRegister() : destination;
        if (*shift == 1) define("srl", quotient, {dividend, std::int64_t{31}});
        else {
            define("sra", quotient, {dividend, std::int64_t{31}});
            define("srl", quotient, {Value(quotient), 32 - *shift});
        }
        define("addu", quotient, {dividend, Value(quotient)});
        define("sra", quotient, {Value(quotient), *shift});
        if (remainder) {
            define("sll", quotient, {Value(quotient), *shift});
            define("subu", destination, {dividend, Value(quotient)});
        } else if (divisor < 0) {
            define("subu", destination, {Value(zeroRegister), Value(quotient)});
        }
        return true;
    }

    // 优化：有符号常数除法使用《Hacker's Delight》第 10 章的倒数乘数判定。
    // d 为正且至少为 3。直接用 64 位计算 2^p 和误差界，避免宿主机有符号溢出。
    static std::pair<std::int64_t, std::int64_t> signedReciprocal(std::uint64_t d) {
        constexpr auto halfRange = std::uint64_t{1} << 31;
        const auto lastBeforeMultiple = halfRange - 1 - halfRange % d;
        for (std::int64_t p = 32; p <= 62; ++p) {
            const auto scale = std::uint64_t{1} << p;
            if (scale <= lastBeforeMultiple * (d - scale % d)) continue;
            const auto multiplier = static_cast<std::int64_t>(scale / d + 1);
            return {multiplier < std::int64_t(halfRange) ? multiplier : multiplier - 0x100000000LL, p - 32};
        }
        throw std::logic_error("Cannot compute signed division multiplier");
    }

    bool lowerReciprocalDivision(const ir::Instruction& instruction, Value dividend) {
        using ir::Opcode;
        const auto opcode = instruction.getOpcode();
        const bool signedWord = instruction.getType()->isInteger(32)
            && (opcode == Opcode::SDiv || opcode == Opcode::SRem);
        const bool unsignedByte = instruction.getType()->isInteger(8)
            && (opcode == Opcode::UDiv || opcode == Opcode::URem);
        if (!signedWord && !unsignedByte) return false;
        const auto* constant = dynamic_cast<const ir::ConstantInt*>(instruction.getOperand(1));
        if (!constant) return false;
        const auto divisor = signedWord ? constant->getSignedValue() : std::int64_t(constant->getBits());
        const auto magnitude = divisor < 0 ? -divisor : divisor;
        if (magnitude < 3) return false;

        const auto dest = result(instruction);
        const bool remainder = opcode == Opcode::SRem || opcode == Opcode::URem;
        const bool direct = !remainder && divisor > 0;
        auto& quotients = blockQuotients[instruction.getOperand(0)];
        auto known = quotients.find(magnitude);
        const auto quotient = known == quotients.end() ? (direct ? dest : newRegister()) : known->second;
        // 优化：同一基本块内的 x / C、x % C 共用商。负除数仅改变商的符号。
        if (known == quotients.end()) {
            quotients.emplace(magnitude, quotient);
            if (signedWord) {
                const auto [multiplier, shift] = signedReciprocal(magnitude);
                emit("mult", {dividend, Value(multiplier)});
                define("mfhi", quotient, {});
                if (multiplier < 0) define("addu", quotient, {Value(quotient), dividend});
                if (shift != 0) define("sra", quotient, {Value(quotient), shift});
                const auto sign = newRegister();
                define("srl", sign, {Value(quotient), std::int64_t{31}});
                define("addu", quotient, {Value(quotient), Value(sign)});
            } else {
                // i8 乘 ceil(2^16 / d) 的误差小于 1/255，右移 16 位得到精确商。
                const auto multiplier = (65536 + magnitude - 1) / magnitude;
                multiply(quotient, dividend, Value(multiplier));
                define("srl", quotient, {Value(quotient), std::int64_t{16}});
            }
        }
        if (remainder) {
            const auto product = newRegister();
            multiply(product, Value(quotient), Value(magnitude));
            define("subu", dest, {dividend, Value(product)});
        } else if (divisor < 0) {
            define("subu", dest, {Value(zeroRegister), Value(quotient)});
        } else if (dest.id != quotient.id) {
            define("move", dest, {Value(quotient)});
        }
        return true;
    }

    void lowerBinary(const ir::Instruction& instruction) {
        using ir::Opcode;
        const Opcode opcode = instruction.getOpcode();
        const auto* type = instruction.getType();
        const auto destination = result(instruction);
        auto left = read(instruction.getOperand(0));
        auto right = read(instruction.getOperand(1));

        switch (opcode) {
            case Opcode::Add: addValues(destination, left, right); break;
            case Opcode::Sub: {
                const auto* constant = std::get_if<std::int64_t>(&right);
                if (constant && fitsSignedImmediate(-*constant)) {
                    define("addiu", destination, {left, -*constant});
                } else define("subu", destination, {left, right});
                break;
            }
            case Opcode::Mul: multiply(destination, left, right); break;
            case Opcode::SDiv: case Opcode::SRem: case Opcode::UDiv: case Opcode::URem: {
                if (lowerPowerOfTwoDivision(instruction, left)) break;
                if (lowerReciprocalDivision(instruction, left)) break;
                const bool isSigned = opcode == Opcode::SDiv || opcode == Opcode::SRem;
                if (isSigned) {
                    left = signExtend(left, type);
                    right = signExtend(right, type);
                }
                emit(isSigned ? "div" : "divu", {left, right});
                define(opcode == Opcode::SDiv || opcode == Opcode::UDiv ? "mflo" : "mfhi", destination, {});
                break;
            }
            default: throw std::logic_error("Expected a binary IR instruction");
        }
        // Registers always hold i1/i8 in zero-extended form.
        if (!type->isInteger(32)) define("andi", destination, {Value(destination), mask(type)});
    }

    void lowerCompare(const ir::ICmpInst& instruction) {
        const auto& predicate = instruction.getPredicate();
        const auto destination = result(instruction);
        auto left = read(instruction.getOperand(0));
        auto right = read(instruction.getOperand(1));
        if (predicate == "eq" || predicate == "ne") {
            // 优化：与零比较直接产生规范的 0/1，省去 seq/sne 伪指令的展开。
            if (std::holds_alternative<std::int64_t>(left)) std::swap(left, right);
            const auto* constant = std::get_if<std::int64_t>(&right);
            if (constant && *constant == 0) {
                if (predicate == "eq") define("sltiu", destination, {left, std::int64_t{1}});
                else define("sltu", destination, {Value(zeroRegister), left});
                return;
            }
            define(predicate == "eq" ? "seq" : "sne", destination, {left, right});
            return;
        }
        if (predicate.size() != 3 || (predicate[0] != 's' && predicate[0] != 'u')) {
            throw std::logic_error("Unsupported MIPS comparison: " + predicate);
        }
        const bool isSigned = predicate.front() == 's';
        const auto relation = predicate.substr(1);
        if (relation != "lt" && relation != "le" && relation != "gt" && relation != "ge") {
            throw std::logic_error("Unsupported MIPS comparison: " + predicate);
        }
        if (isSigned) {
            const auto* type = instruction.getOperand(0)->getType();
            left = signExtend(left, type);
            right = signExtend(right, type);
        }
        if (relation == "gt" || relation == "le") std::swap(left, right);
        // c < x 等价于 !(x < c + 1)，例如 x <= 1 只需一条 slti。
        const bool invert = relation == "le" || relation == "ge";
        const auto* lower = std::get_if<std::int64_t>(&left);
        if (isSigned && lower && fitsSignedImmediate(*lower + 1)) {
            define("slti", destination, {right, *lower + 1});
            if (!invert) define("xori", destination, {Value(destination), std::int64_t{1}});
            return;
        }
        // 优化：slti/sltiu 均将 16 位立即数符号扩展，超出范围的常量沿用寄存器比较。
        const auto* threshold = std::get_if<std::int64_t>(&right);
        if (threshold && fitsSignedImmediate(*threshold)) {
            define(isSigned ? "slti" : "sltiu", destination, {left, *threshold});
        } else define(isSigned ? "slt" : "sltu", destination, {left, right});
        if (invert) {
            define("xori", destination, {Value(destination), std::int64_t{1}});
        }
    }

    void lowerGep(const ir::Instruction& instruction) {
        const auto base = read(instruction.getOperand(0));
        auto index = read(instruction.getOperand(1));
        const auto stride = sizeOf(instruction.getType()->getElementType());
        const auto destination = result(instruction);
        // 优化：常量下标在编译期合成字节偏移，动态下标复用乘 2^k 的移位选择。
        if (const auto* fixed = std::get_if<std::int64_t>(&index)) {
            const auto bits = static_cast<std::uint32_t>(*fixed * stride);
            const auto offset = bits < 0x80000000u ? std::int64_t(bits) : std::int64_t(bits) - 0x100000000LL;
            if (offset == 0) define("move", destination, {base});
            else addValues(destination, base, Value(offset));
            return;
        }
        if (stride != 1) {
            const auto scaled = newRegister();
            multiply(scaled, index, Value(stride));
            index = scaled;
        }
        addValues(destination, base, index);
    }

    void lowerCall(const ir::CallInst& instruction) {
        const auto* callee = instruction.getCallee();
        const auto count = callee->getArguments().size();
        const auto registers = std::min(count, argumentRegisters.size());
        for (std::size_t i = 0; i < registers; ++i) {
            define("move", argumentRegisters[i], {read(instruction.getOperand(i + 1))});
        }
        function.outgoingWords = std::max(function.outgoingWords, count - registers);
        for (std::size_t i = registers; i < count; ++i) {
            emit("sw", {read(instruction.getOperand(i + 1)), Memory{StackAddress{StackArea::Outgoing, i - registers}}});
        }

        if (!callee->isDeclaration()) {
            function.savesReturnAddress = true;
            emit("jal", {functionLabels.at(callee)});
        } else {
            const auto& name = callee->getName();
            std::int64_t syscall;
            if (name == "put_int") syscall = 1;
            else if (name == "put_string") syscall = 4;
            else if (name == "get_int") syscall = 5;
            else if (name == "get_string") syscall = 8;
            else if (name == "put_char") syscall = 11;
            else if (name == "get_char") syscall = 12;
            else throw std::logic_error("Unknown MIPS runtime function: " + name);

            const auto done = syscall == 8 ? std::optional<Label>(localLabel()) : std::nullopt;
            if (done) emit("blez", {Value(argumentRegisters[1]), *done});
            define("move", returnRegister, {Value(syscall)});
            emit("syscall");
            if (done) mark(*done);
        }
        if (!needsResult(instruction)) return;
        if (instruction.getType()->isInteger(8)) {
            define("andi", result(instruction), {Value(returnRegister), mask(instruction.getType())});
        } else {
            define("move", result(instruction), {Value(returnRegister)});
        }
    }

    void emitPhiCopies(const ir::BasicBlock* from, const ir::BasicBlock* to) {
        std::vector<std::pair<VirtualRegister, Value>> copies;
        std::unordered_set<std::size_t> destinations;
        for (const auto& phi : to->getInstructions()) {
            if (phi->getOpcode() != ir::Opcode::Phi) break;
            for (std::size_t i = 0; i < phi->getOperandCount(); i += 2) {
                if (phi->getOperand(i + 1) == from) {
                    const auto destination = result(*phi);
                    const auto source = read(phi->getOperand(i));
                    const auto* reg = std::get_if<VirtualRegister>(&source);
                    if (reg && reg->id == destination.id) break;
                    copies.emplace_back(destination, source);
                    destinations.insert(destination.id);
                    break;
                }
            }
        }
        // 优化：普通 phi 直接在边上复制，只有并行复制可能覆盖的源寄存器需要预先备份。
        for (auto& copy : copies) {
            const auto* source = std::get_if<VirtualRegister>(&copy.second);
            if (source && destinations.count(source->id)) {
                const auto temporary = newRegister();
                define("move", temporary, {copy.second});
                copy.second = temporary;
            }
        }
        for (const auto& [destination, source] : copies) define("move", destination, {source});
    }

    void emitEdge(const ir::BasicBlock* from, const ir::BasicBlock* to) {
        emitPhiCopies(from, to);
        emit("j", {blockLabels.at(to)});
    }

    void emitConditional(const ir::Value* condition, bool onTrue, const Label& target) {
        // 优化：比较结果只供本块分支使用时，直接比较寄存器并跳转，省去布尔值的生成。
        if (const auto* compare = dynamic_cast<const ir::ICmpInst*>(condition);
            compare && usedByBranchOnly(*compare)) {
            if (auto branch = comparisonBranch(*compare)) {
                const auto opcode = onTrue ? branch->opcode : oppositeBranch(branch->opcode);
                if (branch->right) emit(opcode, {read(branch->left), read(branch->right), target});
                else emit(opcode, {read(branch->left), target});
                return;
            }
        }
        emit(onTrue ? "bne" : "beq", {read(condition), Value(zeroRegister), target});
    }

    void removeDispatchJumps() {
        auto& body = function.body;
        std::unordered_map<std::string, std::size_t> labels;
        for (std::size_t i = 0; i < body.size(); ++i) {
            if (const auto* label = std::get_if<Label>(&body[i])) labels.emplace(label->name, i);
        }
        // 优化：条件跳转原本跨过一条 j 时，可反转条件直接跳至 j 的目标。
        // 保守预算每条机器 IR 展开 16 条指令，仅处理相距不到 1024 条的位置。
        // 实际偏移远小于 MIPS 分支的 16 位字偏移上限，远跳转继续通过 j。
        std::vector<bool> removed(body.size());
        for (std::size_t i = 0; i + 2 < body.size(); ++i) {
            auto* branch = std::get_if<Instruction>(&body[i]);
            if (!branch) continue;
            const auto opposite = oppositeBranch(branch->opcode);
            if (opposite.empty()) continue;
            const auto* jump = std::get_if<Instruction>(&body[i + 1]);
            const auto* fallthrough = std::get_if<Label>(&body[i + 2]);
            if (!jump || jump->opcode != "j" || !fallthrough ||
                std::get<Label>(branch->operands.back()).name != fallthrough->name) continue;
            const auto& target = std::get<Label>(jump->operands.back());
            const auto position = labels.at(target.name);
            const auto distance = position > i ? position - i : i - position;
            if (distance >= 1024) continue;
            branch->opcode = opposite;
            branch->operands.back() = target;
            removed[i + 1] = true;
        }
        std::size_t end = 0;
        for (std::size_t i = 0; i < body.size(); ++i) {
            if (removed[i]) continue;
            if (end != i) body[end] = std::move(body[i]);
            ++end;
        }
        body.resize(end);
    }

    // i < bound 成立后执行一次 i++，新值至多等于 bound，不可能溢出。
    // 仅当本条回边恰好前进一步、上界在本次迭代中不变时，才可改用 bne。
    static const ir::PhiInst* unitCounter(const ir::ICmpInst& test, const ir::BasicBlock* latch) {
        const auto* counter = dynamic_cast<const ir::PhiInst*>(test.getOperand(0));
        if (test.getPredicate() != "slt" || !counter || counter->getParent() != test.getParent() ||
            !counter->getType()->isInteger(32)) return nullptr;
        const auto* bound = dynamic_cast<const ir::Instruction*>(test.getOperand(1));
        if (bound && bound->getParent() == test.getParent()) return nullptr;
        for (std::size_t i = 0; i < counter->getOperandCount(); i += 2) {
            if (counter->getOperand(i + 1) != latch) continue;
            const auto* add = dynamic_cast<const ir::BinaryInst*>(counter->getOperand(i));
            if (!add || add->getOpcode() != ir::Opcode::Add) return nullptr;
            const auto index = add->getOperand(0) == counter ? 0 : 1;
            const auto* step = dynamic_cast<const ir::ConstantInt*>(add->getOperand(1 - index));
            if (add->getOperand(index) == counter && step && step->getBits() == 1) return counter;
        }
        return nullptr;
    }

    // 固定次数的短直线循环按 4 或 2 展开。包含 phi 回写，下一份从更新后的值开始。
    void unrollBody(const ir::PhiInst& counter, const ir::ConstantInt& bound,
                    const ir::BasicBlock* latch, std::size_t begin) {
        auto& body = function.body;
        if (counter.getOperandCount() != 4 || body.size() - begin > 16) return;
        const auto* start = dynamic_cast<const ir::ConstantInt*>(
            counter.getOperand(counter.getOperand(1) == latch ? 2 : 0));
        if (!start) return;
        const auto count = bound.getSignedValue() - start->getSignedValue();
        if (count <= 0 || count % 2 != 0) return;
        for (std::size_t i = begin; i < body.size(); ++i) {
            const auto* inst = std::get_if<Instruction>(&body[i]);
            if (!inst || inst->opcode == "jal" || inst->opcode == "syscall" ||
                inst->opcode == "j" || !oppositeBranch(inst->opcode).empty()) return;
        }
        const std::vector<Statement> iteration(body.begin() + begin, body.end());
        const int factor = count % 4 == 0 ? 4 : 2;
        for (int i = 1; i < factor; ++i) body.insert(body.end(), iteration.begin(), iteration.end());
    }

    bool lowerLoopBackedge(const ir::BasicBlock* latch, const ir::BasicBlock* header,
                           const ir::CFG& cfg, std::size_t begin) {
        const auto* branch = dynamic_cast<const ir::BranchInst*>(header->getTerminator());
        if (!branch || !branch->isConditional() || !cfg.dominates(header, latch)) return false;
        const auto* test = dynamic_cast<const ir::ICmpInst*>(branch->getOperand(0));
        if (!test || test->getParent() != header || !usedByBranchOnly(*test)) return false;
        // 跳过循环头不能漏掉访存、调用或其他计算，也不能跳过后继的边复制。
        for (const auto& inst : header->getInstructions()) {
            if (inst->getOpcode() != ir::Opcode::Phi && inst.get() != test && inst.get() != branch) return false;
        }
        const auto* body = static_cast<const ir::BasicBlock*>(branch->getOperand(1));
        const auto* exit = static_cast<const ir::BasicBlock*>(branch->getOperand(2));
        if (body == header || body == exit || cfg.predecessors.at(body).size() != 1 ||
            !cfg.dominates(body, latch) || body->getInstructions().front()->getOpcode() == ir::Opcode::Phi ||
            exit->getInstructions().front()->getOpcode() == ir::Opcode::Phi) return false;

        // 保留入口的原始条件，零次循环仍直接退出。回边先更新所有 phi，再在尾部判断。
        emitPhiCopies(latch, header);
        const auto nearbyExit = localLabel();
        const auto* counter = unitCounter(*test, latch);
        const auto* limit = dynamic_cast<const ir::ConstantInt*>(test->getOperand(1));
        if (counter && limit && body == latch) unrollBody(*counter, *limit, latch, begin);
        if (counter && !limit) {
            emit("beq", {read(counter), read(test->getOperand(1)), nearbyExit});
        } else {
            if (needsResult(*test)) lowerCompare(*test);
            emitConditional(test, false, nearbyExit);
        }
        // 与普通分支共用近跳转折叠，超出位移范围时仍保留长跳转。
        emit("j", {blockLabels.at(body)});
        mark(nearbyExit);
        emit("j", {blockLabels.at(exit)});
        return true;
    }

    void lowerBranch(const ir::BranchInst& branch, const ir::BasicBlock* nextBlock,
                     const ir::CFG& cfg, std::size_t begin) {
        if (!branch.isConditional()) {
            const auto* target = static_cast<const ir::BasicBlock*>(branch.getOperand(0));
            if (!lowerLoopBackedge(branch.getParent(), target, cfg, begin)) emitEdge(branch.getParent(), target);
            return;
        }
        const auto* onTrue = static_cast<const ir::BasicBlock*>(branch.getOperand(1));
        const auto* onFalse = static_cast<const ir::BasicBlock*>(branch.getOperand(2));
        const bool trueHasPhi = !onTrue->getInstructions().empty()
            && onTrue->getInstructions().front()->getOpcode() == ir::Opcode::Phi;
        // 优化：真后继紧随本块且假边无 phi 时，真路径越过一条 j 后即可顺序执行。
        // 条件跳转始终只跨到相邻分派标签，大函数也满足 16 位分支位移限制。
        if (onTrue == nextBlock &&
            (onFalse->getInstructions().empty() || onFalse->getInstructions().front()->getOpcode() != ir::Opcode::Phi)) {
            const auto nearbyTrue = localLabel();
            emitConditional(branch.getOperand(0), true, nearbyTrue);
            emit("j", {blockLabels.at(onFalse)});
            mark(nearbyTrue);
            emitEdge(branch.getParent(), onTrue);
            return;
        }
        const auto trueEdge = trueHasPhi ? localLabel() : blockLabels.at(onTrue);
        const auto falseEdge = localLabel();
        // Only the nearby dispatch label needs to fit a conditional branch offset.
        emitConditional(branch.getOperand(0), false, falseEdge);
        emit("j", {trueEdge});
        mark(falseEdge);
        emitEdge(branch.getParent(), onFalse);
        if (trueHasPhi) {
            mark(trueEdge);
            emitEdge(branch.getParent(), onTrue);
        }
    }

    void lowerInstruction(const ir::Instruction& instruction, const ir::BasicBlock* nextBlock,
                          const ir::CFG& cfg, std::size_t begin) {
        using ir::Opcode;
        const auto* type = instruction.getType();
        switch (instruction.getOpcode()) {
            case Opcode::Alloca: case Opcode::Phi: break;
            case Opcode::Load: {
                define(isByteAccess(type) ? "lbu" : "lw", result(instruction),
                    {Memory{read(instruction.getOperand(0))}});
                break;
            }
            case Opcode::Store: {
                auto* source = instruction.getOperand(0);
                emit(isByteAccess(source->getType()) ? "sb" : "sw",
                    {read(source), Memory{read(instruction.getOperand(1))}});
                break;
            }
            case Opcode::Add: case Opcode::Sub: case Opcode::Mul:
            case Opcode::SDiv: case Opcode::UDiv: case Opcode::SRem: case Opcode::URem:
                lowerBinary(instruction);
                break;
            case Opcode::ICmp:
                if (needsResult(instruction)) lowerCompare(static_cast<const ir::ICmpInst&>(instruction));
                break;
            case Opcode::Trunc:
                define("andi", result(instruction), {read(instruction.getOperand(0)), mask(type)});
                break;
            case Opcode::ZExt:
                // i1 和 i8 的高位已清零，复制源值即可完成零扩展。
                define("move", result(instruction), {read(instruction.getOperand(0))});
                break;
            case Opcode::GetElementPtr: lowerGep(instruction); break;
            case Opcode::Call: lowerCall(static_cast<const ir::CallInst&>(instruction)); break;
            case Opcode::Branch: lowerBranch(static_cast<const ir::BranchInst&>(instruction), nextBlock, cfg, begin); break;
            case Opcode::Return:
                if (instruction.getOperandCount() != 0 && function.label.name != "main") {
                    define("move", returnRegister, {read(instruction.getOperand(0))});
                }
                emit("j", {function.exit});
                break;
        }
    }

    Function lowerFunction(const ir::Function& source) {
        function = Function{};
        function.label = functionLabels.at(&source);
        function.exit = {function.label.name + "_return"};
        nextLabel = 0;//函数内部额外标签编号
        blockLabels.clear();
        values.clear();
        for (std::size_t i = 0; i < source.getBlocks().size(); ++i) {
            const auto* block = source.getBlocks()[i].get();
            blockLabels.emplace(block, Label{function.label.name + "_bb_" + std::to_string(i)});
        }
        for (std::size_t i = 0; i < source.getArguments().size(); ++i) {
            // 优化：未读取的形参省去寄存器复制或栈加载，后续形参仍按原始序号取值。
            const auto* argument = source.getArguments()[i].get();
            if (argument->useEmpty()) continue;
            const auto destination = newRegister();
            values.emplace(argument, destination);
            if (i < argumentRegisters.size()) {//前4个参数用move从$a0-$a3上取
                define("move", destination, {Value(argumentRegisters[i])});
            }
            else {//之后的参数用lw在栈上取
                define("lw", destination, {Memory{StackAddress{StackArea::Incoming, i - argumentRegisters.size()}}});
            }
        }
        for (const auto& block : source.getBlocks()) {
            for (const auto& instruction : block->getInstructions()) {
                if (const auto* alloca = dynamic_cast<const ir::AllocaInst*>(instruction.get())) {
                    const auto* type = alloca->getAllocatedType();
                    values.emplace(alloca, StackAddress{StackArea::Local, function.locals.size()});
                    function.locals.push_back({sizeOf(type), alignment(type)});
                } else if (needsResult(*instruction)) {
                    values.emplace(instruction.get(), newRegister());
                }
            }
        }
        const ir::CFG cfg(source);
        const auto& blocks = source.getBlocks();
        for (std::size_t i = 0; i < blocks.size(); ++i) {
            const auto& block = blocks[i];
            blockQuotients.clear();
            const auto* nextBlock = i + 1 < blocks.size() ? blocks[i + 1].get() : nullptr;
            mark(blockLabels.at(block.get()));
            const auto begin = function.body.size();
            for (const auto& instruction : block->getInstructions()) {
                lowerInstruction(*instruction, nextBlock, cfg, begin);
            }
        }
        mark(function.exit);
        removeDispatchJumps();
        return std::move(function);
    }

public:
    explicit MipsLowering(const ir::Module& module) : module(module) {}

    Program lower() {
        Program program;
        for (const auto& global : module.getGlobals()) {
            Label label{"data_" + std::to_string(program.globals.size())};
            globalLabels.emplace(global.get(), label);
            program.globals.push_back({label, alignment(global->getStoredType()) == 4, global->getInitialValues()});
        }


        const auto* main = module.getFunction("main");
        functionLabels.emplace(main, Label{"main"});
        for (const auto& source : module.getFunctions()) {
            if (source.get() == main || source->isDeclaration()) {
                continue;
            }
            functionLabels.emplace(source.get(), Label{"fn_" + std::to_string(functionLabels.size())});
        }
        program.functions.push_back(lowerFunction(*main));
        for (const auto& source : module.getFunctions()) {
            if (source.get() != main && !source->isDeclaration()) {
                program.functions.push_back(lowerFunction(*source));
            }
        }
        return program;
    }
};

} // namespace mips
