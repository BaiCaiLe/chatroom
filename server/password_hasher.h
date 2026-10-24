#pragma once
#include <string>

// 用户密码哈希（argon2id，libsodium）。libsodium 只允许在本模块出现，别处不感知依赖。
namespace PasswordHasher {

// 明文 → 哈希串（$argon2id$...）。失败（内存不足）返回空串，调用方必须当注册/改密失败处理
std::string hash(const std::string& plaintext);

// 校验：storedHash 是库里取出的串，plaintext 是线上来的明文。格式非法的串一律返回 false
bool verify(const std::string& storedHash, const std::string& plaintext);

// 库里这串是不是已经是哈希形态（argon2 系哈希都以 $argon2 开头）。
// 用它区分"已迁移数据"和"老明文数据"，老数据走明文比对 + 登录时自动升级
bool isHashed(const std::string& stored);

}
