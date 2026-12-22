# LLVM IR 与 MIPS 代码生成及优化

编译器使用 C++17，从工作目录读取 `testfile.txt`，生成提交用的 `mips.txt` 和调试用的 `llvm_ir.txt`。源程序有前端错误时，编译器写入 `error.txt`，清空两个代码文件。运行时输入由 MARS 执行汇编时读取。

直接运行 `Compiler` 即可生成优化后的 LLVM IR 和 MIPS。各项优化的设计和源码入口见[第 6 节](#6-优化流程与实现思路)。

IR 实现全部放在对应的 .hpp 中。类内成员定义隐式 inline；需要在类外定义的函数显式 inline。Value 与 Use 的完整定义集中在 Value.hpp，Use.hpp 保留独立的包含入口，以避免循环包含。

中端与后端都采用头文件实现。新增指令可以在对应的 `.hpp` 中同时写声明和实现，由使用处包含。

成员变量使用普通驼峰命名，不添加末尾下划线；与参数同名时通过 this-> 区分。代码中的 `= delete` 表示禁止调用对应函数：这里禁止 Type、Value、Use 和 IRContext 的复制/移动，以保持类型身份及 IR 引用地址稳定；它不同于释放动态内存的 `delete pointer`。

## 1. 生成中间代码的逻辑

```text
AST + SemanticModel
        ↓ IRGenerator：递归访问 AST，决定要生成什么操作
IRBuilder：创建指令、放进当前 BasicBlock
        ↓
Module → Function → BasicBlock → Instruction
        ↓ IRPrinter：遍历并打印
LLVM IR 文本
```

源代码 `int a = 3; return a + 2;` 在优化前生成以下 IR。

```llvm
%a.addr = alloca i32
store i32 3, i32* %a.addr
%v0 = load i32, i32* %a.addr
%v1 = add i32 %v0, 2
ret i32 %v1
```

生成过程是：

1. 声明 a 时创建 AllocaInst，结果类型为 i32*，把地址绑定到 a 的 SymbolId。
2. 为初始值 3 取得 ConstantInt，类型为 i32；创建 StoreInst 写到 a 的地址。
3. 处理 a + 2 时，递归处理左边 a：查地址并创建 LoadInst，得到 i32 的值。
4. 递归处理右边 2：取得 i32 的 ConstantInt。
5. 创建 BinaryInst(Opcode::Add)，两个操作数引用左值和常量 2，其结果类型为 i32。
6. ReturnInst 引用该加法指令，打印器最终输出上述文本。

这里的 %a.addr、%v0、%v1 是对象的打印名称，指令之间实际保存对象引用。

表达式生成采用递归下降；以下是已实现接口的简化说明，完整分派见 generation/IRGenerator.hpp：

```cpp
Value* IRGenerator::emitExpr(const Expr& expr) {
    if (是整数字面量) {
        return context.getInt(context.getInt32Type(), 字面量数值);
    }
    if (是变量读取) {
        Value* address = emitAddress(变量引用);
        return builder.createLoad(address);
    }
    if (是加法表达式) {
        Value* lhs = emitExpr(左表达式);
        Value* rhs = emitExpr(右表达式);
        // 本课程同型 char 运算保留 i8，不按普通 C 的 int 提升规则处理。
        return builder.createBinary(Opcode::Add, lhs, rhs);
    }
    // 继续处理其他表达式。
}
```

赋值左侧通过 emitAddress 求地址，右侧通过 emitExpr 求值。&&、|| 另用 emitCondition 生成短路分支，不能机械地先求完左右两边。

## 2. Type 描述什么

Type 描述 IR 运算和存储的类型，独立于 AST 中的 BasicType/ExprType。

| 对象 | Type |
| --- | --- |
| 整数常量 3 | i32 |
| 比较结果 | i1 |
| char 的存储值 | i8 |
| int 变量地址 | i32* |
| int a[10] 的数组对象类型 | [10 x i32] |
| 上述数组对象的地址 | [10 x i32]* |
| int 数组形参的元素指针 | i32* |
| 无结果的 store 指令 | void |

当前采用一个 Type 类加 TypeKind 标签，避免第一版为每种类型建立大量小类。所有类型通过 IRContext 工厂获取；类型创建后不可修改，在同一个 Context 内可以通过 Type* 相等判断类型相同。

```cpp
#include "middle-end/ir/IRContext.hpp"
#include "middle-end/ir/Constant.hpp"
#include <iostream>

int main() {
    ir::IRContext context;
    const ir::Type* i32 = context.getInt32Type();
    const ir::Type* addressType = context.getPointerType(i32);
    const ir::Type* arrayType = context.getArrayType(i32, 10);
    const ir::Type* functionType = context.getFunctionType(i32, {i32});
    ir::ConstantInt* three = context.getInt(i32, 3);

    std::cout << addressType->toString() << '\n';   // i32*
    std::cout << arrayType->toString() << '\n';     // [10 x i32]
    std::cout << functionType->toString() << '\n';  // i32 (i32)
    std::cout << three->getType()->toString()       // i32 3
              << ' ' << three->getSignedValue() << '\n';
}
```

当前工厂支持课程所需的 i1/i8/i32、void、label、带类型指针、数组和固定参数函数。函数的数组形参先转成指针；不同 Context 的类型不能混用。类型文本中的带类型指针写法，后续由 IRPrinter 配合课程工具链输出。

## 3. Value 描述什么

Value 是“可被引用的 IR 对象”的基类。常量、函数参数、变量地址和指令结果都可以是 Value；它不是源程序变量的另一份符号表，也不是物理寄存器。

```text
Value
├── ConstantInt               已实现
├── Argument                  已实现
├── GlobalVariable            已实现
├── Function / BasicBlock     已实现
└── User                      已实现
    └── Instruction           已实现
        ├── AllocaInst
        ├── LoadInst
        ├── StoreInst
        ├── BinaryInst        用 Opcode 区分 Add/Sub/Mul/除法/取模
        └── ReturnInst
```

Value 保存类型、可读名字提示和 Use 集合。User 继承 Value，额外持有操作数；每个操作数位置由一个 Use 表示。

例如 `%v1 = add %v0, %v0`：对应的 BinaryInst 是一个 User，也是一个结果类型为 i32 的 Value；它持有两个 Use，两个 Use 都指向 %v0。%v0 的使用集合中必须记录两个位置，不能只记录一个使用者。

常量折叠将某条计算替换成常量时，可调用 `instruction->replaceAllUsesWith(constant)`。这一步会同步修改使用者的操作数和新旧值的使用集合。删除该指令仍需另行判断副作用，并由后续 BasicBlock 的删除接口执行。

当前 Value 没有 setType：需要转换类型时应当建立 CastInst，而不是原地改变已有值的类型。setName 也不改变对象身份；最终打印编号交给 IRPrinter。

## 4. 生命周期与当前验证

IRContext 拥有 Type 和 ConstantInt。Module/Function/BasicBlock 分层拥有其他对象；Use 和操作数指针不拥有被引用的 Value。Context 必须最后销毁。

User 的操作数使用 vector<unique_ptr<Use>>，以保证扩容时 Use 地址稳定。Value 和 Use 禁止复制、移动。批量销毁有回边的 IR 图时，先调用所有 User 的 dropAllReferences，再释放定义；Value 的 Debug 析构断言可发现仍有使用者的错误删除。

ConstantInt 保存整数位模式：getBits 取得无符号位模式，getSignedValue 取得有符号解释。例如 i8 的 255 和 -1 是同一位模式；这并不决定语言层面的 char 符号规则，扩展指令要按语言语义选择。

测试位于 `test-case/ir/ir-core-tests.cpp`，覆盖类型/常量复用、重复使用、整体替换、操作数扩容和删除、跨 Context 误用、循环引用的批量断开。

结构测试还覆盖完整 IR 构造、替换和删除指令、phi 类型、SSA 支配关系和标量优化。`test-case/codegen/run-codegen-tests.py` 检查 LLVM 合法性、课程运行库链接和实际输出。

## 5. 从 LLVM IR 到 MIPS

`MipsLowering` 遍历校验后的 `ir::Module`，为算术、访存、跳转和调用选择 MIPS 指令。中间结果由虚拟寄存器表示，局部对象和调用参数先保留为抽象栈位置。LLVM 文本由独立的 `IRPrinter` 从同一个模块生成。

- **数据和数组。** 全局变量与字符串进入 `.data`。函数的 `alloca` 对象放进当前栈帧。`getelementptr` 按元素大小缩放下标，`char` 使用 `lbu/sb`，`int` 使用 `lw/sw`。
- **控制流。** 基本块对应汇编标签。`phi` 在进入目标块的边上执行并行复制，按需备份可能被覆盖的来源，确保循环回边上的交换正确。
- **函数调用。** 前四个实参使用 `$a0–$a3`，其余放入调用者的栈帧，返回值用 `$v0`。调用其他函数的普通函数保存 `$ra`，因此递归每一层都有独立的局部对象和返回地址。课程 I/O 函数映射到 MARS 系统调用。
- **栈布局。** 寄存器分配器把中间值优先分配到物理寄存器，把溢出值放入栈槽。由 `MipsPrinter` 计算局部对象、溢出值和栈上传参的偏移，并展开超出 16 位立即数范围的地址。

在 `code` 目录下用 PowerShell 编译和运行。

```powershell
g++ -std=c++17 -O2 -I. -Ifront-end Compile.cpp front-end/Lexer.cpp -o Compiler.exe
.\Compiler.exe
java -jar ../mars-2026-BUAA.jar --no-copyright --messages-to-stderr mips.txt
```

MIPS 回归测试在独立的临时目录中生成并执行汇编，将程序的标准输出与预期结果比较。

```powershell
python test-case/mips/run-mips-tests.py --compiler .\Compiler.exe --mars ../mars-2026-BUAA.jar
```

## 6. 优化流程与实现思路

IR 生成后先做结构和支配关系校验。随后运行控制流清理、局部变量提升、标量优化、循环不变量外提和条件代码下沉，循环到 IR 稳定，再校验一次。提升局部变量会暴露常量条件，清理分支又可能简化 `phi` 并暴露更多常量。标量优化和代码移动共用本轮 CFG 与支配树。校验后的模块同时用于打印 LLVM IR 和生成 MIPS。MIPS 指令选择之后单独运行全函数寄存器分配。源码中的 `// 优化` 注释标出了关键变换。[编译入口](Compile.cpp) · [IR 优化流程](middle-end/optimize/Optimizer.hpp)

| 优化 | 实现思路 | 源码 |
| --- | --- | --- |
| 常量折叠和代数化简 | 按 IR 整数位宽计算常量运算和比较，再用已有值替换 `x + 0`、`x * 1` 等结果。保留除零和有符号最小值除以 `-1` 的运算。 | [ScalarOptimizer.hpp](middle-end/optimize/ScalarOptimizer.hpp) |
| 全局值编号（GVN）与访存复用 | 用操作码、类型、谓词和 SSA 操作数识别重复计算。纯表达式沿支配树复用，可跨多个前驱的汇合块。内存记录沿唯一前驱边传递，写内存或函数调用使旧记录失效，可随后转发刚写入同一地址的值。 | [ScalarOptimizer.hpp](middle-end/optimize/ScalarOptimizer.hpp) · [LLVM 优化说明](https://llvm.org/docs/Passes.html#gvn-global-value-numbering) |
| 循环不变量外提（LICM） | 用支配回边识别自然循环。将操作数在循环中恒定的无副作用计算，以及可证明在界内且循环写入不影响的固定全局读取，移到循环前置块。检查零次循环安全性和多条回边。 | [LoopOptimizer.hpp](middle-end/optimize/LoopOptimizer.hpp) · [LLVM 循环术语](https://llvm.org/docs/LoopTerminology.html) |
| 条件代码下沉（GCM） | 将只在某个分支使用的无副作用计算移动到该分支的入口。移动前验证支配关系，按前驱边处理 `phi` 的输入，并保持操作数在使用者之前。 | [CodeMotion.hpp](middle-end/optimize/CodeMotion.hpp) |
| 局部变量提升（mem2reg） | 把仅通过直接读写访问的局部标量提升为 SSA 值，去掉栈槽和对应的 `load/store`，在有活跃值的分支汇合处和循环入口合并来源。数组、地址逃逸和可能先读后写的栈槽保留其内存访问。 | [MemoryOptimizer.hpp](middle-end/optimize/MemoryOptimizer.hpp) |
| 控制流简化和死代码删除 | 折叠常量分支，移除不可达块，按实际前驱修复 `phi`。从调用、写内存、终结指令和可能异常的除法沿使用链追踪依赖，删除无贡献的定义。 | [CFGOptimizer.hpp](middle-end/optimize/CFGOptimizer.hpp) · [ScalarOptimizer.hpp](middle-end/optimize/ScalarOptimizer.hpp) |
| MIPS 指令选择 | 用立即数指令、移位和掩码实现可等价替换的算术和数组寻址。有符号除以 2 的幂时先对负数加偏置，保留向零取整。顺序执行可替代部分跳转，按需复制 `phi` 和调用结果。 | [MipsLowering.hpp](back-end/lowering/MipsLowering.hpp) |
| 常数除法与取余 | 32 位有符号整数用预计算乘数、乘积高位和移位求商。8 位无符号字符用定点乘数求商。同块内相同被除数及除数绝对值的除法和取余共用商。 | [MipsLowering.hpp](back-end/lowering/MipsLowering.hpp) · [LLVM 算法参考](https://llvm.org/doxygen/DivisionByConstantInfo_8cpp_source.html) |
| 常数乘法与条件跳转 | 接近 2 的幂的部分常数乘法用移位加减。仅供分支使用的相等比较和有符号零值比较直接生成跳转。在保守的分支距离范围内，反转条件并省去分派用的 `j`。 | [MipsLowering.hpp](back-end/lowering/MipsLowering.hpp) |
| 活跃分析和全函数寄存器分配 | 沿机器控制流反向计算活跃集合，按同时存活的值构造冲突图，再以引用次数为优先级贪心着色。跨 `jal` 活跃的值使用被调用者保存寄存器或栈槽。 | [RegisterAllocator.hpp](back-end/regalloc/RegisterAllocator.hpp) |

### 优化效果

下表记录首轮优化结果，以引入优化前的编译器为基线。两版使用相同输入在 MARS 下运行，加权周期按课程模拟器的指令分类和权重计算。

| 回归范围 | 动态指令数（优化前 → 优化后） | MARS 加权周期（优化前 → 优化后） |
| --- | ---: | ---: |
| 16 个用例合计 | 365,961 → 72,215 | 654,847.5 → 82,670.5 |
| `optimization-loop` | 547 → 197 | 977 → 219 |
| `register-pressure` | 722 → 259 | 1,281.5 → 382 |

16 个用例的输出均匹配预期。合计动态指令数减少 80.3%，加权周期减少 87.4%。其中循环较长的 `local-registers` 占合计计数的大部分。LLVM 验证和 JIT 执行另覆盖 13 个程序，前端输出另有 3 个回归用例。

加入跨块复用后，以首轮优化版本为基线，本地插入排序样例（128 个整数）的加权周期由 103,738 降至 88,194，本地冒泡排序样例（96 个整数）由 119,284 降至 96,725。两版输出均与参考结果一致。排名评测使用其自身的测试程序和输入。

按竞速权重优化 MIPS 后，以已有跨块复用的版本为基线。所有样例均使用相同输入，并与参考输出逐项比较。

| 本地样例 | DIV 次数 | JUMP 次数 | FinalCycle | 降幅 |
| --- | ---: | ---: | ---: | ---: |
| 常数除法和取余热循环（4096 次迭代） | 12,288 → 0 | 8,868 → 5,445 | 311,653.5 → 179,543 | 42.4% |
| 插入排序（128 个整数） | 128 → 0 | 12,297 → 4,398 | 88,194 → 67,679.5 | 23.3% |
| 冒泡排序（96 个整数） | 96 → 0 | 9,506 → 6,902 | 96,725 → 92,243 | 4.6% |
| 整数边界回归 `weighted-arithmetic` | 12 → 0 | 25 → 15 | 506.5 → 285.5 | 43.6% |

平台的性能赋分按各测试点的周期阈值分段计算。本地样例的周期降幅可用于定位瓶颈，评测得分取决于平台的测试点与阈值。

加入全局值编号、循环不变量外提和条件代码下沉后，以下数据逐用例对比上一版。两版的标准输出均匹配参考结果。

| 本地用例 | FinalCycle（上一版 → 本版） | 降幅 |
| --- | ---: | ---: |
| `global-optimization`（嵌套循环、多条回边与分支汇合） | 277,668.5 → 193,712.5 | 30.2% |
| `branch-motion`（仅在部分迭代计算乘积） | 24,403 → 17,235 | 29.4% |
| 冒泡排序（96 个整数） | 92,243 → 87,587 | 5.0% |

### 循环回边与短函数调用

本轮以已经开启 GVN、LICM 和代码下沉的工作区版本为基线。原有 19 个程序在课程 MARS 下共用 293,699.5 → 214,255 个加权周期，减少 27.0%。其中 16 个更快，3 个持平。新增的两个定向用例单列，不计入这组降幅。

| 用例 | 加权周期（优化前 → 优化后） | 降幅 |
| --- | ---: | ---: |
| `local-registers` | 80,113.5 → 35,106.5 | 56.2% |
| `branch-motion` | 17,235 → 7,636.5 | 55.7% |
| `global-optimization` | 193,712.5 → 169,138 | 12.7% |
| `register-pressure` | 354 → 292 | 17.5% |
| `loop-backedge`（新增） | 193,967 → 85,214 | 56.1% |
| `leaf-calls`（新增） | 32,072.5 → 15,557.5 | 51.5% |

- [MIPS 循环控制](back-end/lowering/MipsLowering.hpp) 保留首次条件检查。循环头只有 `phi`、比较和分支，且能安全绕过循环头时，先在回边执行并行复制，再直接判断是否继续。若 `i < n` 成立，且本次迭代恰好执行 `i + 1`、上界不变，则新值至多为 `n`，动态上界可用 `bne`。固定次数的短直线循环仅在次数整除展开倍数时展开 2 或 4 次。
- [寄存器分配](back-end/regalloc/RegisterAllocator.hpp) 在着色后检查复制两端，只有能减少复制次数且满足冲突和跨调用限制时才换色。打印器会跳过同一寄存器之间的复制。
- [指令选择](back-end/lowering/MipsLowering.hpp) 对仅用于判零的有符号二次幂取余，使用能放入 `andi` 的低位掩码。如果还要输出余数，则保留带符号计算。部分常量比较也可直接用 `slti`。
- [短函数内联](middle-end/optimize/LeafInliner.hpp) 在首轮函数优化后，按原顺序复制最多 8 条非返回指令的单块叶函数，排除栈对象和嵌套调用。实参只求值一次，保留读写顺序。每个调用者的预算为 128 条 IR 指令（含返回），完成后再运行函数内优化。

在 `code` 目录运行以下命令可核对输出并打印每例的加权周期和六类指令计数。使用相同输入分别运行两版编译器即可对比。

```powershell
python test-case/mips/run-mips-tests.py --compiler .\Compiler.exe --mars ../mars-2026-BUAA.jar --stats
```

### 短循环与递归返回的进一步优化

- [计数循环](back-end/lowering/MipsLowering.hpp) 保留首次条件检查，识别步长为 1 的递增和递减循环，也识别交换比较操作数的形式。对短小、无访存与调用的单块循环，先做不足 8 次的部分，再每 8 次判断一次。动态次数用端点之差的低 3 位求余。含等号的比较在组末保留原始判断，避免把极限值加一或减一作为终点。短输入可能因额外的余数处理变慢。
- 对只有计数器和累加器的纯加法循环，`foldSum` 检查循环体、使用关系和步长。若每轮执行 `s += i + c`，起点为 a，终点为 n，且已知 a < n，则 k = n − a，增量为 k × (a + c) + k × (k − 1) / 2。三角数先将偶数因子除以 2，再按 i32 语义取乘积低位。循环退出时计数器也必须等于 n。
- 函数入口仅比较寄存器参数或常量，且一条路径直接返回参数、常量或空值时，[快速返回](back-end/lowering/MipsLowering.hpp) 在建栈之前完成判断，递归终止路径省去保存和恢复寄存器的开销。[寄存器分配前](back-end/regalloc/RegisterAllocator.hpp) 还会折叠相邻指令中仅使用一次的传参和返回值复制。

以提交 `2e397bc` 的后端为基线，原有 21 个 MARS 用例的总加权周期从 315,026.5 降至 196,025.5。下表单列两个新增回归用例。这些数字来自本地回归程序，线上隐藏用例需单独评测。

| 用例 | 原版周期 | 新版周期 | 覆盖范围 |
| --- | ---: | ---: | --- |
| [counted-loops](test-case/codegen/counted-loops.sy) | 1,127 | 861.5 | 正向和反向比较、含等号的边界、零次循环、余数与整组迭代 |
| [recursive-guard](test-case/codegen/recursive-guard.sy) | 2,740.5 | 1,787 | 双递归、两种返回分支方向、第五个参数从栈读取 |

### 含等号的求和循环和倒计数

第二版以已启用八路展开的版本为基线。[求和识别](back-end/lowering/MipsLowering.hpp) 现在支持递增、递减、先更新下标再累加，以及加减混合的表达式。循环头只允许计数器和累加器两个 i32 phi。循环体必须是无副作用的短直线代码，且删除的中间值不能被循环之外的计算读取。

设首项为 f、相邻两项的差为 d、执行次数为 k。累加器的增量为 k × f + d × k × (k − 1) / 2。例如从 i = 1 开始，每次执行 `s += i` 后把 i 加一，判断条件为 `i <= n`，当 n 在 1 至 2,147,483,646 之间时，退出后 s 增加 n × (n + 1) / 2，i 等于 n + 1。首次条件检查仍负责零次循环。当递增循环的包含式上界为 INT_MAX，或递减循环的包含式下界为 INT_MIN 时，更新可能回绕，编译器保留原循环行为。

不能化为求和公式时，若计数器只用于比较和自身更新，且新值只供回边写回，展开后的每组只需执行一次加八或减八。余数部分仍逐次更新。比较后只供分支使用的布尔取反由反转跳转条件替代。

新增的 [loop-reductions](test-case/codegen/loop-reductions.sy) 覆盖带等号的固定和动态边界、先自增再求和、递减混合加减、循环退出后的下标与批量计数。该程序在本地 MARS 中从 2,753.5 降至 328.5 个加权周期。
