#include "tls.h"

#include <openssl/err.h>
#include <cerrno>
#include <cstdio>
#include <cstring>

// SSL_CTX 进程内只建一次，之后只读；只在启动阶段写
static SSL_CTX *g_ctx = nullptr;

// 取错误队列里第一条的可读文本（取完即清）
static std::string queue_error() {
    unsigned long e = ERR_get_error();
    if (e == 0) return "";
    char buf[256];
    ERR_error_string_n(e, buf, sizeof(buf));
    return buf;
}

static std::string describe_ssl_error(SSL* ssl, int code) {
    std::string text = queue_error();
    if (!text.empty()) return text;
    switch (code) {
        case SSL_ERROR_SYSCALL:
            return std::string("I/O 错误: ") + strerror(errno);
        case SSL_ERROR_ZERO_RETURN:
            return "对端关闭了 TLS 连接";
        default:
            return "SSL 错误码 " + std::to_string(code);
    }
}

bool tls_init(const std::string& cert_path, const std::string& key_path, std::string& err) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) {
        err = "SSL_CTX_new 失败: " + queue_error();
        return false;
    }
    // 只允许 TLS1.2 及以上：1.0/1.1 已被各大浏览器与合规要求淘汰
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION);

    if (SSL_CTX_use_certificate_chain_file(ctx, cert_path.c_str()) != 1) {
        err = "加载证书失败(" + cert_path + "): " + queue_error();
        SSL_CTX_free(ctx);
        return false;
    }
    if (SSL_CTX_use_PrivateKey_file(ctx, key_path.c_str(), SSL_FILETYPE_PEM) != 1) {
        err = "加载私钥失败(" + key_path + "): " + queue_error();
        SSL_CTX_free(ctx);
        return false;
    }
    if (SSL_CTX_check_private_key(ctx) != 1) {
        err = "证书与私钥不匹配: " + queue_error();
        SSL_CTX_free(ctx);
        return false;
    }

    g_ctx = ctx;
    return true;
}

SSL* tls_new_conn(int fd, std::string& err) {
    if (!g_ctx) {
        err = "SSL_CTX 未初始化（启动时 tls_init 失败？）";
        return nullptr;
    }
    SSL *ssl = SSL_new(g_ctx);
    if (!ssl) {
        err = "SSL_new 失败: " + queue_error();
        return nullptr;
    }
    if (SSL_set_fd(ssl, fd) != 1) {
        err = "SSL_set_fd 失败: " + queue_error();
        SSL_free(ssl);
        return nullptr;
    }
    SSL_set_accept_state(ssl);
    // 阶段 3 的 SSL_write 要按"写一半/换缓冲区重试"来用，先把模式设好
    SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    return ssl;
}

TlsResult tls_handshake_step(SSL* ssl, bool& want_write, std::string& err) {
    ERR_clear_error();
    int ret = SSL_accept(ssl);
    if (ret == 1) {
        want_write = false;
        return TlsResult::ESTABLISHED;
    }

    int code = SSL_get_error(ssl, ret);
    switch (code) {
        case SSL_ERROR_WANT_READ:
            want_write = false;
            return TlsResult::WANT;
        case SSL_ERROR_WANT_WRITE:
            // TLS1.3 的服务端在等 Finished 之后可能要写数据，握手阶段也会等可写
            want_write = true;
            return TlsResult::WANT;
        default:
            err = describe_ssl_error(ssl, code);
            return TlsResult::FATAL;
    }
}

std::string tls_desc(SSL* ssl) {
    if (!ssl) return "";
    const char *ver = SSL_get_version(ssl);
    const char *cipher = SSL_get_cipher_name(ssl);
    return std::string(ver ? ver : "?") + " " + (cipher ? cipher : "?");
}

void tls_free(SSL* ssl) {
    if (ssl) SSL_free(ssl);   // 不关 fd：fd 的生命周期仍归 cleanup_connection
}
