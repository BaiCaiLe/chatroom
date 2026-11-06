#include "password_hasher.h"
// 库头文件只在实现中引入，不进入项目的公开接口。
#include <sodium.h>

namespace PasswordHasher {

// hash 和 verify 只借用明文，不在此安全擦除普通明文对象。
// 函数内 static 首次调用时初始化，后续调用复用结果。
// C++11 起，这种 static 初始化也保证并发时只执行一次。
static void ensureInit() {
    // sodium_init 返回 0 或正数均成功，负数表示失败。
    static const bool ok = (sodium_init() >= 0);
    // 这里只抑制未使用警告；当前代码忽略失败，不阻止后续调用。
    (void)ok;
}

std::string hash(const std::string& plaintext) {
    ensureInit();
    // STRBYTES 是编码串缓冲区大小，已包含结尾 NUL 的空间。
    char out[crypto_pwhash_STRBYTES];
    // 库自动生成随机盐；同一明文多次生成的串通常不同。
    // 当前 libsodium 的默认算法是 Argon2id。
    // OPSLIMIT_INTERACTIVE 设定计算成本，不是精确迭代次数。
    // MEMLIMIT_INTERACTIVE 设定内存成本；两者适合交互式登录。
    if (crypto_pwhash_str(out, plaintext.c_str(), plaintext.size(),
                          crypto_pwhash_OPSLIMIT_INTERACTIVE,
                          crypto_pwhash_MEMLIMIT_INTERACTIVE) != 0) {
        // 非 0 表示失败，可能包括内存不足，并非只有这一种原因。
        return "";
    }
    // 编码串含算法、成本参数、盐和结果，保存它即可供后续验证。
    // 这是密码哈希，不是能解密还原明文的加密。
    // std::string 复制到结尾 NUL 之前，不把 NUL 算入字符串长度。
    return std::string(out);
}

bool verify(const std::string& storedHash, const std::string& plaintext) {
    ensureInit();
    // 库从存储串读取算法、盐和成本参数，再验证本次明文。
    // 不重新调用 hash 后直接比字符串，随机盐会让新串不同。
    // 返回 0 才表示匹配；不匹配或格式非法等情况返回 false。
    // 此操作只验证，不修改存储串，也不自动升级哈希参数。
    return crypto_pwhash_str_verify(storedHash.c_str(),
                                    plaintext.c_str(), plaintext.size()) == 0;
}

bool isHashed(const std::string& stored) {
    // rfind 的位置参数为 0，这里只判断是否以 $argon2 开头。
    // 仅用于业务分流，不检查哈希是否合法，也不验证密码。
    return stored.rfind("$argon2", 0) == 0;
}

}
