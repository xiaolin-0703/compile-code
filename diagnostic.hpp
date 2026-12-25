#pragma once

#include <string>

// C++17 下在调用点捕获位置，保留原异常类型和报错内容。
namespace diagnostic {
inline std::string format(const char* file, int line, const char* function, const std::string& message) {
    return std::string(file) + ":" + std::to_string(line) + ": " + message + "\n  in " + function;
}
}

#if defined(__clang__) || defined(__GNUC__)
#define COMPILER_FUNCTION_NAME __PRETTY_FUNCTION__
#elif defined(_MSC_VER)
#define COMPILER_FUNCTION_NAME __FUNCSIG__
#else
#define COMPILER_FUNCTION_NAME __func__
#endif

#define COMPILER_DIAG(message) ::diagnostic::format(__FILE__, __LINE__, COMPILER_FUNCTION_NAME, (message))
