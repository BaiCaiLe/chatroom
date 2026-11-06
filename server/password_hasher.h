#pragma once
#include <string>

// 头文件只暴露项目接口，参数和返回值使用标准库类型。
// sodium 依赖放在 .cpp 中，调用方不需要包含 sodium.h。
namespace PasswordHasher {

// 明文生成密码哈希编码串，不是可逆加密。
// 编码串包含算法、成本参数、随机盐和哈希结果。
// 失败返回空串，调用方须按注册或改密失败处理。
std::string hash(const std::string& plaintext);

// storedHash 是保存的编码串，plaintext 是本次输入的明文。
// 按存储串中的盐和参数验证；匹配返回 true，否则 false。
// 不修改 storedHash，也不在这里安全擦除明文对象。
bool verify(const std::string& storedHash, const std::string& plaintext);

// 只检查 $argon2 前缀，供业务区分哈希数据和旧明文数据。
// 前缀匹配不能证明是合法哈希，更不能证明认证成功。
// 旧数据的明文比对和登录时升级由调用方处理。
bool isHashed(const std::string& stored);

}
