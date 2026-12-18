#include "middle-end/ir/Constant.hpp"
#include "middle-end/ir/IRContext.hpp"
#include "middle-end/ir/User.hpp"
#include "middle-end/builder/IRBuilder.hpp"
#include "middle-end/optimize/CodeMotion.hpp"
#include "middle-end/optimize/LoopOptimizer.hpp"
#include "middle-end/optimize/ScalarOptimizer.hpp"
#include "middle-end/output/IRPrinter.hpp"
#include "middle-end/output/IRVerifier.hpp"

#include <initializer_list>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <sstream>

namespace {

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename Exception, typename Action>
void expectException(Action action, const char* message) {
    try {
        action();
    } catch (const Exception&) {
        return;
    }
    throw std::runtime_error(message);
}

// 只用于验证 IR 核心关系，不是已实现的 AddInst，也不执行运算。
class TestUser final : public ir::User {
public:
    TestUser(const ir::Type* type, std::initializer_list<ir::Value*> operands)
        : User(type) {
        for (ir::Value* operand : operands) addOperand(operand);
    }

    using User::addOperand;
    using User::eraseOperand;
};

void testTypeIdentityAndValidation() {
    ir::IRContext context;
    ir::IRContext other;
    const ir::Type* i32 = context.getInt32Type();
    const ir::Type* pointer = context.getPointerType(i32);
    const ir::Type* array = context.getArrayType(i32, 10);
    const ir::Type* function = context.getFunctionType(i32, {i32, pointer});
    check(pointer == context.getPointerType(i32), "Pointer types must be interned");
    check(array == context.getArrayType(i32, 10), "Array types must be interned");
    check(function == context.getFunctionType(i32, {i32, pointer}),
          "Function types must be interned");
    check(array != context.getArrayType(i32, 11), "Array length is part of type");
    check(function->toString() == "i32 (i32, i32*)", "Function type spelling");
    check(context.getPointerType(array)->toString() == "[10 x i32]*",
          "Array address must preserve the array type");
    expectException<std::invalid_argument>([&] {
        context.getArrayType(other.getInt32Type(), 10);
    }, "Cross-context types must be rejected");
    expectException<std::invalid_argument>([&] {
        context.getFunctionType(i32, {array});
    }, "Array parameters must be lowered to pointers");
    expectException<std::invalid_argument>([&] {
        context.getPointerType(context.getVoidType());
    }, "Typed void pointers must be rejected");
    expectException<std::logic_error>([&] { array->getBitWidth(); },
                                     "Invalid type query must fail");
}

void testConstantBitPatterns() {
    ir::IRContext context;
    auto* minusOne = context.getInt(context.getInt32Type(), -1);
    check(minusOne == context.getInt(context.getInt32Type(), 4294967295LL),
          "Equivalent i32 bit patterns must share a constant");
    check(minusOne->getSignedValue() == -1, "i32 sign extension");
    auto* byte = context.getInt(context.getInt8Type(), 511);
    check(byte->getBits() == 255 && byte->getSignedValue() == -1,
          "i8 constants must retain only eight bits");
    check(context.getInt(context.getInt1Type(), 3)->getBits() == 1,
          "i1 truncation");
    check(byte != minusOne, "Constant identity includes its type");
}

void testReplacingAndRemovingUses() {
    ir::IRContext context;
    auto* three = context.getInt(context.getInt32Type(), 3);
    auto* five = context.getInt(context.getInt32Type(), 5);
    auto sum = std::make_unique<TestUser>(context.getInt32Type(),
                                        std::initializer_list<ir::Value*>{three, three});
    TestUser next(context.getInt32Type(), {sum.get(), three});
    check(three->getUseCount() == 3, "Repeated operands are separate uses");

    for (const ir::Use* use : three->getUses()) {
        check(use->getUser()->getOperand(use->getOperandIndex()) == three,
              "Use must identify its exact operand slot");
    }
    sum->setOperand(0, five);
    check(three->getUseCount() == 2 && five->getUseCount() == 1,
          "setOperand must update both use lists");

    three->replaceAllUsesWith(five);
    check(three->useEmpty() && five->getUseCount() == 3,
          "RAUW must update every use, including repeated operands");
    check(sum->getOperand(0) == five && sum->getOperand(1) == five
              && next.getOperand(1) == five,
          "RAUW must change the actual operands");

    sum->replaceAllUsesWith(five);
    check(sum->useEmpty() && next.getOperand(0) == five,
          "Instruction-like results must also support RAUW");
    sum.reset();
    check(five->getUseCount() == 2, "Deleting a User must unregister operands");

    expectException<std::invalid_argument>([&] {
        five->replaceAllUsesWith(context.getInt(context.getInt8Type(), 5));
    }, "RAUW must reject type mismatches");
    check(five->getUseCount() == 2, "Failed RAUW must not change use lists");
    five->replaceAllUsesWith(five);
    check(five->getUseCount() == 2, "Self replacement must be a no-op");
    next.dropAllReferences();
    check(five->useEmpty(), "Dropping references must unregister every operand");
}

void testStableUseAddressesAndOperandRemoval() {
    ir::IRContext context;
    auto* value = context.getInt(context.getInt32Type(), 1);
    auto* replacement = context.getInt(context.getInt32Type(), 2);
    TestUser user(context.getInt32Type(), {value});
    ir::Use* firstUse = *value->getUses().begin();
    for (int i = 0; i < 100; ++i) user.addOperand(value);
    check(value->getUses().count(firstUse) == 1,
          "Operand growth must preserve Use addresses");
    user.eraseOperand(0);
    check(value->getUseCount() == 100, "Erasing an operand must unregister it");
    for (const ir::Use* use : value->getUses()) {
        check(use->getOperandIndex() < user.getOperandCount()
                  && user.getOperand(use->getOperandIndex()) == value,
              "Operand removal must update remaining indices");
    }
    value->replaceAllUsesWith(replacement);
    check(value->useEmpty() && replacement->getUseCount() == 100,
          "RAUW must work after operand storage grows and shrinks");

    ir::IRContext other;
    expectException<std::invalid_argument>([&] {
        user.setOperand(0, other.getInt(other.getInt32Type(), 1));
    }, "Cross-context operands must be rejected");
    expectException<std::invalid_argument>([&] { user.addOperand(nullptr); },
                                          "Null operands must be rejected");
}

void testCyclicTeardown() {
    ir::IRContext context;
    TestUser first(context.getInt32Type(), {});
    TestUser second(context.getInt32Type(), {&first});
    first.addOperand(&second);
    // 模拟将来的 phi 回边：整个图先断开引用，再按任意顺序销毁节点。
    first.dropAllReferences();
    second.dropAllReferences();
    check(first.useEmpty() && second.useEmpty(), "Cyclic teardown must be safe");
}

void testStructuredIRAndVerifier() {
    ir::IRContext context;
    ir::Module module(context);
    ir::Function* function = module.addFunction("main", context.getInt32Type(), {});
    ir::BasicBlock* entry = function->createBlock();
    ir::IRBuilder builder(context);
    builder.setBlock(entry);
    ir::Value* address = builder.createAlloca(context.getInt32Type());
    builder.createStore(context.getInt(context.getInt32Type(), 3), address);
    ir::Value* value = builder.createLoad(address);
    auto* sum = static_cast<ir::Instruction*>(builder.createBinary(
        ir::Opcode::Add, value, context.getInt(context.getInt32Type(), 2)));
    builder.createReturn(sum);
    ir::IRVerifier().verify(module);
    sum->replaceAllUsesWith(context.getInt(context.getInt32Type(), 5));
    entry->erase(sum);
    ir::IRVerifier().verify(module);
    std::ostringstream text;
    ir::IRPrinter().print(module, text);
    check(text.str().find("ret i32 5") != std::string::npos, "Printer must reflect IR replacement");
    expectException<std::logic_error>([&] { builder.createReturn(); }, "Cannot insert after terminator");

    ir::Module invalid(context);
    ir::Function* other = invalid.addFunction("invalid", context.getInt32Type(), {});
    builder.setBlock(other->createBlock());
    builder.createReturn();
    expectException<std::logic_error>([&] { ir::IRVerifier().verify(invalid); }, "Verifier must reject missing return values");
}

void testPhiAndDominance() {
    ir::IRContext context;
    ir::Module module(context);
    auto* function = module.addFunction("main", context.getInt32Type(), {});
    auto* entry = function->createBlock();
    auto* left = function->createBlock();
    auto* right = function->createBlock();
    auto* end = function->createBlock();
    ir::IRBuilder builder(context);
    builder.setBlock(entry);
    builder.createBranch(context.getInt(context.getInt1Type(), 1), left, right);
    builder.setBlock(left);
    auto* value = builder.createBinary(ir::Opcode::Add, context.getInt(context.getInt32Type(), 1),
                                      context.getInt(context.getInt32Type(), 2));
    builder.createBranch(end);
    builder.setBlock(right);
    builder.createBranch(end);
    builder.setBlock(end);
    auto* phi = builder.createPhi(context.getInt32Type());
    phi->addIncoming(value, left);
    phi->addIncoming(context.getInt(context.getInt32Type(), 0), right);
    builder.createReturn(phi);
    ir::IRVerifier().verify(module);
    phi->setOperand(0, context.getInt(context.getInt8Type(), 1));
    expectException<std::logic_error>([&] { ir::IRVerifier().verify(module); }, "Verifier must check phi types");
    phi->setOperand(0, value);
    // 返回值直接使用只在 left 定义的值，right 路径上没有定义，应当拒绝。
    end->getTerminator()->setOperand(0, value);
    expectException<std::logic_error>([&] { ir::IRVerifier().verify(module); }, "Verifier must check dominance");
}

void testScalarOptimization() {
    ir::IRContext context;
    ir::Module module(context);
    ir::IRBuilder builder(context);
    using ir::Opcode;
    auto* i1 = context.getInt1Type();
    auto* i8 = context.getInt8Type();
    auto* i32 = context.getInt32Type();
    auto integer = [&](std::int64_t value) { return context.getInt(i32, value); };
    auto* sink = module.addFunction("observe", context.getVoidType(), {i8, i32, i1, i32, i32});
    auto* function = module.addFunction("arithmetic", i32, {i32, i32});
    auto* entry = function->createBlock();
    auto* x = function->getArguments()[0].get();
    auto* y = function->getArguments()[1].get();
    builder.setBlock(entry);
    auto* byte = context.getInt(i8, 255);
    auto* half = builder.createBinary(Opcode::UDiv, byte, context.getInt(i8, 2));
    auto* sum = builder.createBinary(Opcode::Add, integer(2147483647), integer(1));
    auto* cmp = builder.createCompare("ult", byte, context.getInt(i8, 1));
    auto* xy = builder.createBinary(Opcode::Add, x, y);
    auto* yx = builder.createBinary(Opcode::Add, y, x);
    auto* call = static_cast<ir::CallInst*>(builder.createCall(sink, {half, sum, cmp, xy, yx}));
    auto* divZero = builder.createBinary(Opcode::SDiv, x, integer(0));
    auto* overflow = builder.createBinary(Opcode::SDiv, integer(-2147483648LL), integer(-1));
    builder.createReturn(builder.createBinary(Opcode::SRem, integer(-7), integer(4)));

    ir::IRVerifier().verify(module);
    check(ir::optimizeScalars(*function), "Scalar pass should simplify arithmetic");
    check(call->getOperand(1) == context.getInt(i8, 127) &&
          call->getOperand(2) == integer(-2147483648LL) &&
          call->getOperand(3) == context.getInt(i1, 0), "Folding must preserve width and signedness");
    check(call->getOperand(4) == xy && call->getOperand(5) == xy, "Commutative CSE must share one result");
    check(entry->getInstructions().size() == 5 && entry->getInstructions()[2].get() == divZero &&
          entry->getInstructions()[3].get() == overflow, "Potentially exceptional divisions must survive DCE");
    check(entry->getTerminator()->getOperand(0) == integer(-3), "Signed remainder must follow the dividend");
    check(!ir::optimizeScalars(*function), "Scalar pass should reach a fixed point on this block");

    // 循环中的 phi 和加法只被彼此引用。DCE 应去掉这条链，并保留控制循环的条件。
    auto* loopFunction = module.addFunction("loop", i1, {i1});
    auto* start = loopFunction->createBlock();
    auto* loop = loopFunction->createBlock();
    auto* exit = loopFunction->createBlock();
    auto* condition = loopFunction->getArguments()[0].get();
    builder.setBlock(start);
    builder.createBranch(loop);
    builder.setBlock(loop);
    auto* phi = builder.createPhi(i32);
    phi->addIncoming(integer(0), start);
    phi->addIncoming(builder.createBinary(Opcode::Add, phi, integer(1)), loop);
    auto* extended = builder.createCast(condition, i32);
    builder.createBranch(builder.createCompare("ne", extended, integer(0)), loop, exit);
    builder.setBlock(exit);
    builder.createReturn(condition);
    ir::IRVerifier().verify(module);
    check(ir::optimizeScalars(*loopFunction), "Unused SSA cycle should be removed");
    check(loop->getInstructions().size() == 1 && loop->getTerminator()->getOperand(0) == condition,
          "Loop must retain its branch on the original i1");
    ir::IRVerifier().verify(module);
}

void testCrossBlockLoadReuse() {
    ir::IRContext context;
    ir::Module module(context);
    ir::IRBuilder builder(context);
    auto* i32 = context.getInt32Type();
    auto* pointer = context.getPointerType(i32);
    auto* function = module.addFunction("loads", i32, {pointer, pointer, context.getInt1Type()});
    auto* mutate = module.addFunction("mutate", context.getVoidType(), {pointer});
    auto* entry = function->createBlock();
    auto* right = function->createBlock();
    auto* left = function->createBlock();
    auto* join = function->createBlock();
    auto* data = function->getArguments()[0].get();
    auto* alias = function->getArguments()[1].get();
    auto* one = context.getInt(i32, 1);
    auto* seven = context.getInt(i32, 7);

    builder.setBlock(entry);
    auto* address = builder.createGep(data, one);
    auto* first = builder.createLoad(address);
    builder.createBranch(function->getArguments()[2].get(), left, right);

    builder.setBlock(left);
    auto* repeatedAddress = builder.createGep(data, one);
    auto* repeated = builder.createLoad(repeatedAddress);
    builder.createStore(seven, alias);
    auto* afterStore = builder.createLoad(repeatedAddress);
    auto* part = static_cast<ir::Instruction*>(builder.createBinary(ir::Opcode::Add, repeated, afterStore));
    builder.createCall(mutate, {repeatedAddress});
    auto* afterCall = builder.createLoad(repeatedAddress);
    auto* sum = static_cast<ir::Instruction*>(builder.createBinary(ir::Opcode::Add, part, afterCall));
    builder.createBranch(join);

    builder.setBlock(right);
    builder.createStore(seven, address);
    auto* forwarded = builder.createLoad(address);
    builder.createBranch(join);

    builder.setBlock(join);
    auto* phi = builder.createPhi(i32);
    phi->addIncoming(sum, left);
    phi->addIncoming(forwarded, right);
    auto* joinedLoad = builder.createLoad(address);
    auto* result = static_cast<ir::Instruction*>(builder.createBinary(ir::Opcode::Add, phi, joinedLoad));
    builder.createReturn(result);
    ir::IRVerifier().verify(module);

    check(ir::optimizeScalars(*function), "Dominating GEP and load should be reused");
    check(part->getOperand(0) == first && left->getInstructions().size() == 7,
          "Single-predecessor block must reuse the address and load from its predecessor");
    check(part->getOperand(1) == afterStore && sum->getOperand(1) == afterCall,
          "A store through a potentially aliasing pointer and a call must invalidate loads");
    check(phi->getOperand(2) == seven, "A load of the last stored address should forward the stored value");
    check(result->getOperand(1) == joinedLoad, "A merged path must reload memory");
    ir::IRVerifier().verify(module);
}

void testGlobalValueNumbering() {
    ir::IRContext context;
    ir::Module module(context);
    ir::IRBuilder builder(context);
    auto* i32 = context.getInt32Type();
    auto* function = module.addFunction("diamond", i32, {i32, i32, context.getInt1Type()});
    auto* entry = function->createBlock();
    auto* left = function->createBlock();
    auto* right = function->createBlock();
    auto* join = function->createBlock();
    auto* x = function->getArguments()[0].get();
    auto* y = function->getArguments()[1].get();
    builder.setBlock(entry);
    auto* common = builder.createBinary(ir::Opcode::Mul, x, y);
    builder.createBranch(function->getArguments()[2].get(), left, right);
    builder.setBlock(left);
    auto* leftOnly = builder.createBinary(ir::Opcode::Sub, x, y);
    builder.createBranch(join);
    builder.setBlock(right);
    auto* rightOnly = builder.createBinary(ir::Opcode::Sub, x, y);
    builder.createBranch(join);
    builder.setBlock(join);
    auto* phi = builder.createPhi(i32);
    phi->addIncoming(leftOnly, left);
    phi->addIncoming(rightOnly, right);
    auto* duplicate = builder.createBinary(ir::Opcode::Mul, y, x);
    auto* result = static_cast<ir::Instruction*>(builder.createBinary(ir::Opcode::Add, phi, duplicate));
    builder.createReturn(result);

    ir::IRVerifier().verify(module);
    check(ir::optimizeScalars(*function), "GVN should reuse definitions dominating a join");
    check(result->getOperand(1) == common, "The multiply from entry must replace the multiply at the join");
    check(phi->getOperand(0) == leftOnly && phi->getOperand(2) == rightOnly,
          "Definitions on mutually exclusive paths cannot substitute for each other");
    ir::IRVerifier().verify(module);
}

void testLoopInvariantMotion() {
    ir::IRContext context;
    ir::Module module(context);
    ir::IRBuilder builder(context);
    auto* i32 = context.getInt32Type();
    auto* invariantGlobal = module.addGlobal("invariant", i32, false, {9});
    auto* updatedGlobal = module.addGlobal("updated", i32, false, {1});
    auto* function = module.addFunction("loop_motion", i32, {i32, context.getPointerType(i32)});
    auto* entry = function->createBlock();
    auto* header = function->createBlock();
    auto* body = function->createBlock();
    auto* after = function->createBlock();
    auto* count = function->getArguments()[0].get();
    auto* pointer = function->getArguments()[1].get();
    auto* zero = context.getInt(i32, 0);
    auto* one = context.getInt(i32, 1);
    builder.setBlock(entry);
    builder.createBranch(header);
    builder.setBlock(header);
    auto* index = builder.createPhi(i32);
    index->addIncoming(zero, entry);
    builder.createBranch(builder.createCompare("slt", index, count), body, after);
    builder.setBlock(body);
    auto* fixed = static_cast<ir::Instruction*>(builder.createLoad(invariantGlobal));
    auto* varying = static_cast<ir::Instruction*>(builder.createLoad(updatedGlobal));
    auto* unknown = static_cast<ir::Instruction*>(builder.createLoad(pointer));
    auto* factor = static_cast<ir::Instruction*>(builder.createBinary(ir::Opcode::Add, count, fixed));
    auto* quotient = static_cast<ir::Instruction*>(builder.createBinary(ir::Opcode::SDiv, factor, count));
    auto* sum = builder.createBinary(ir::Opcode::Add, varying, unknown);
    builder.createStore(builder.createBinary(ir::Opcode::Add, sum, quotient), updatedGlobal);
    index->addIncoming(builder.createBinary(ir::Opcode::Add, index, one), body);
    builder.createBranch(header);
    builder.setBlock(after);
    builder.createReturn(builder.createLoad(updatedGlobal));

    ir::IRVerifier().verify(module);
    ir::CFG cfg(*function);
    check(ir::optimizeLoops(cfg), "LICM should find a natural loop and hoist safe invariants");
    check(fixed->getParent() == entry && factor->getParent() == entry &&
          entry->getInstructions().front().get() == fixed, "Hoisted definitions must keep dependency order");
    check(varying->getParent() == body && unknown->getParent() == body && quotient->getParent() == body,
          "LICM must preserve the loop writes, unproven loads and potentially trapping division");
    check(!ir::optimizeLoops(cfg), "LICM should be stable");
    ir::IRVerifier().verify(module);
}

void testConditionalCodeMotion() {
    ir::IRContext context;
    ir::Module module(context);
    ir::IRBuilder builder(context);
    auto* i32 = context.getInt32Type();
    auto* function = module.addFunction("guarded", i32, {i32, i32, context.getInt1Type()});
    auto* entry = function->createBlock();
    auto* left = function->createBlock();
    auto* right = function->createBlock();
    auto* join = function->createBlock();
    auto* x = function->getArguments()[0].get();
    auto* y = function->getArguments()[1].get();
    builder.setBlock(entry);
    auto* product = static_cast<ir::Instruction*>(builder.createBinary(ir::Opcode::Mul, x, y));
    auto* result = static_cast<ir::Instruction*>(builder.createBinary(ir::Opcode::Add, product, x));
    auto* quotient = static_cast<ir::Instruction*>(builder.createBinary(ir::Opcode::SDiv, x, y));
    builder.createBranch(function->getArguments()[2].get(), left, right);
    builder.setBlock(left);
    builder.createBranch(join);
    builder.setBlock(right);
    builder.createBranch(join);
    builder.setBlock(join);
    auto* phi = builder.createPhi(i32);
    phi->addIncoming(result, left);
    phi->addIncoming(quotient, right);
    builder.createReturn(phi);

    ir::IRVerifier().verify(module);
    ir::CFG cfg(*function);
    check(ir::sinkConditionalExpressions(cfg), "Only the branch using the result needs to compute it");
    check(left->getInstructions().front().get() == product && result->getParent() == left,
          "Phi-edge uses and dependent calculations must sink in definition order");
    check(quotient->getParent() == entry, "A potentially exceptional division must keep its position");
    ir::IRVerifier().verify(module);
}

} // namespace

int main() {
    try {
        testTypeIdentityAndValidation();
        testConstantBitPatterns();
        testReplacingAndRemovingUses();
        testStableUseAddressesAndOperandRemoval();
        testCyclicTeardown();
        testStructuredIRAndVerifier();
        testPhiAndDominance();
        testScalarOptimization();
        testCrossBlockLoadReuse();
        testGlobalValueNumbering();
        testLoopInvariantMotion();
        testConditionalCodeMotion();
        std::cout << "IR core: 12 scenarios passed\n";
    } catch (const std::exception& error) {
        std::cerr << "IR core test failed: " << error.what() << '\n';
        return 1;
    }
}
