#include "password_hasher.h"
#include <sodium.h>

namespace PasswordHasher {

// sodium_init 幂等且线程安全，用函数内静态变量保证进程内只执行一次
static void ensureInit() {
    static const bool ok = (sodium_init() >= 0);
    (void)ok;
}

std::string hash(const std::string& plaintext) {
    ensureInit();
    char out[crypto_pwhash_STRBYTES];
    if (crypto_pwhash_str(out, plaintext.c_str(), plaintext.size(),
                          crypto_pwhash_OPSLIMIT_INTERACTIVE,
                          crypto_pwhash_MEMLIMIT_INTERACTIVE) != 0) {
        return "";
    }
    return std::string(out);
}

bool verify(const std::string& storedHash, const std::string& plaintext) {
    ensureInit();
    return crypto_pwhash_str_verify(storedHash.c_str(),
                                    plaintext.c_str(), plaintext.size()) == 0;
}

bool isHashed(const std::string& stored) {
    return stored.rfind("$argon2", 0) == 0;
}

}
