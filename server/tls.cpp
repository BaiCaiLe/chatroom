#include "tls.h"

#include <openssl/err.h>
#include <cerrno>
#include <cstdio>
#include <cstring>

// SSL_CTX 是全服共用的证书和协议配置模板；每条连接另有自己的 SSL 对象。
static SSL_CTX *g_ctx = nullptr;

// OpenSSL 错误队列属于当前线程；这里只取走最早一条，不会清空整个队列。
static std::string queue_error() {
    unsigned long e = ERR_get_error();
    if (e == 0) return "";
    char buf[256];
    ERR_error_string_n(e, buf, sizeof(buf));
    return buf;   // 返回 std::string 副本，不会留下指向局部数组的悬空指针。
}

// SSL 错误类别与错误队列的详细文本不同，优先保留库给出的具体原因。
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

// 启动时加载共享配置；建立模板不等于创建 socket，也没有开始任何连接的握手。
bool tls_init(const std::string& cert_path, const std::string& key_path, std::string& err) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) {
        err = "SSL_CTX_new 失败: " + queue_error();
        return false;
    }
    // 最低允许 TLS 1.2，仍可协商 TLS 1.3；不是把所有连接固定成同一版本。
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    // 禁用 TLS 层压缩，避免压缩长度泄露秘密；与 JSON 的编码方式无关。
    SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION);
    // 禁止重协商不等于禁止所有控制消息，TLS 读写仍可能需要等待相反方向。
    SSL_CTX_set_options(ctx, SSL_OP_NO_RENEGOTIATION);

    // 证书链用于让客户端校验服务器身份，不是聊天用户的账号登录认证。
    if (SSL_CTX_use_certificate_chain_file(ctx, cert_path.c_str()) != 1) {
        err = "加载证书失败(" + cert_path + "): " + queue_error();
        SSL_CTX_free(ctx);   // 配置失败时只释放这次新建的模板，不发布给后续连接。
        return false;
    }
    // PEM 私钥只供服务端本地握手使用，不能像公钥证书那样公开分发。
    if (SSL_CTX_use_PrivateKey_file(ctx, key_path.c_str(), SSL_FILETYPE_PEM) != 1) {
        err = "加载私钥失败(" + key_path + "): " + queue_error();
        SSL_CTX_free(ctx);
        return false;
    }
    // 两个文件能读出来还不够，私钥必须与证书中的公钥配对。
    if (SSL_CTX_check_private_key(ctx) != 1) {
        err = "证书与私钥不匹配: " + queue_error();
        SSL_CTX_free(ctx);
        return false;
    }

    g_ctx = ctx;   // 所有加载检查通过后，才把模板交给后续新连接使用。
    return true;
}

// 每个 fd 独立创建 SSL，握手进度和加密状态不能在不同连接之间共用。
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
    // 这里只绑定 socket，不设置非阻塞，也不接管 fd 的关闭职责。
    if (SSL_set_fd(ssl, fd) != 1) {
        err = "SSL_set_fd 失败: " + queue_error();
        SSL_free(ssl);
        return nullptr;
    }
    SSL_set_accept_state(ssl);   // 标记为服务端角色，真正推进握手还要调用 SSL_accept。
    // 允许部分写和重试时换地址；换地址不允许改变本次重试的数据内容与长度。
    SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    return ssl;
}

// 主线程每次只推进一次握手，走不动就返回等什么，不在这里阻塞等完整握手。
TlsResult tls_handshake_step(SSL* ssl, bool& want_write, std::string& err) {
    ERR_clear_error();   // 清的是线程错误队列，不是 socket 或 OpenSSL 的数据缓冲区。
    int ret = SSL_accept(ssl);
    if (ret == 1) {
        want_write = false;
        return TlsResult::ESTABLISHED;   // 加密通道建立了，用户账号仍需另外登录。
    }

    // 必须根据刚才的返回值在同一线程取错误类别，不能拿别次调用的状态来判断。
    int code = SSL_get_error(ssl, ret);
    switch (code) {
        case SSL_ERROR_WANT_READ:
            want_write = false;   // 握手需要继续接收数据，调用方等待 EPOLLIN。
            return TlsResult::WANT;
        case SSL_ERROR_WANT_WRITE:
            want_write = true;   // 握手也会发送数据，调用方需要关注 EPOLLOUT。
            return TlsResult::WANT;
        default:
            err = describe_ssl_error(ssl, code);
            return TlsResult::FATAL;   // 这里只报告握手失败，SSL 和 fd 由调用方清理。
    }
}

// SSL_read 提供解密后的应用字节，可能来自内部缓冲区，不一定刚从 socket 读到。
TlsIoResult tls_read(SSL* ssl, void* buf, size_t len, ssize_t& n, bool& want_write, std::string& err) {
    ERR_clear_error();
    n = 0;   // 本次没有成功返回应用数据时，不能沿用上一次的字节数。
    int ret = SSL_read(ssl, buf, static_cast<int>(len));
    if (ret > 0) {
        n = ret;   // 这些字节不保证是一条完整 JSON，调用方仍需按协议拼包。
        return TlsIoResult::OK;
    }

    int code = SSL_get_error(ssl, ret);
    switch (code) {
        case SSL_ERROR_WANT_READ:
            want_write = false;   // 暂时没有足够数据，等待可读后重试，不算连接坏了。
            return TlsIoResult::RETRY;
        case SSL_ERROR_WANT_WRITE:
            want_write = true;   // TLS 读可能先要发送控制数据；这是等待方向，不是权限。
            return TlsIoResult::RETRY;
        case SSL_ERROR_ZERO_RETURN:
            return TlsIoResult::CLOSED;   // 收到 TLS 的 close_notify，而不是“暂时没数据”。
        case SSL_ERROR_SSL: {
            // OpenSSL 3 可能把未收到 close_notify 的 TCP 断开记为 unexpected EOF。
            unsigned long e = ERR_peek_error();   // 只查看，不取走，其他错误还要保留详细文本。
            if (e != 0 && ERR_GET_LIB(e) == ERR_LIB_SSL &&
                ERR_GET_REASON(e) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
                ERR_clear_error();
                return TlsIoResult::CLOSED;   // 项目统一按断开清理，不等于对方完成了 TLS 关闭。
            }
            err = describe_ssl_error(ssl, code);
            return TlsIoResult::ERROR;
        }
        case SSL_ERROR_SYSCALL:
            // 当前实现把暂时阻塞和信号中断都归为等待可读，留给主循环重试。
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                want_write = false;
                return TlsIoResult::RETRY;
            }
            // 当前实现把 errno 为零的 SYSCALL 分支归为断开；其他 errno 作为错误报告。
            if (errno == 0) return TlsIoResult::CLOSED;
            err = describe_ssl_error(ssl, code);
            return TlsIoResult::ERROR;
        default:
            err = describe_ssl_error(ssl, code);
            return TlsIoResult::ERROR;
    }
}

// SSL_write 接收应用明文；加密由 OpenSSL 做，成功返回也不保证客户端已经收到。
TlsIoResult tls_write(SSL* ssl, const void* buf, size_t len, ssize_t& n, bool& want_write, std::string& err) {
    ERR_clear_error();
    n = 0;
    int ret = SSL_write(ssl, buf, static_cast<int>(len));
    if (ret > 0) {
        n = ret;   // 开启了部分写模式，可能只接受 len 中的一部分，调用方按 n 推进偏移。
        return TlsIoResult::OK;
    }

    int code = SSL_get_error(ssl, ret);
    switch (code) {
        case SSL_ERROR_WANT_WRITE:
            want_write = true;   // 暂时写不进，保留原数据，等待可写后再试。
            return TlsIoResult::RETRY;
        case SSL_ERROR_WANT_READ:
            want_write = false;   // 写可能先要读 TLS 控制数据，只盯着可写会造成空转。
            return TlsIoResult::RETRY;
        case SSL_ERROR_ZERO_RETURN:
            err = "对端已关闭 TLS 连接";
            return TlsIoResult::ERROR;   // 写侧统一报告 ERROR，CLOSED 只由读侧返回。
        case SSL_ERROR_SYSCALL:
            // 当前写侧把这些暂时性情况归为等待可写，不在封装内自行循环。
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                want_write = true;
                return TlsIoResult::RETRY;
            }
            err = describe_ssl_error(ssl, code);
            return TlsIoResult::ERROR;
        default:
            err = describe_ssl_error(ssl, code);
            return TlsIoResult::ERROR;
    }
}

// 连接已经准备清理，只尽力发一次 TLS 关闭通知，不等待完整的双向关闭过程。
void tls_shutdown(SSL* ssl) {
    if (!ssl) return;
    ERR_clear_error();
    // 返回 0 表示还未完成双向关闭，WANT 表示还需 I/O；这里都不重试，通知未必已发出。
    SSL_shutdown(ssl);
    ERR_clear_error();
}

// 获取已经协商的协议和算法说明，不是重新发起握手或验证证书。
std::string tls_desc(SSL* ssl) {
    if (!ssl) return "";
    const char *ver = SSL_get_version(ssl);
    const char *cipher = SSL_get_cipher_name(ssl);   // cipher 是密码套件名，不是用户登录密码。
    return std::string(ver ? ver : "?") + " " + (cipher ? cipher : "?");
}

// SSL_free 释放这条连接的 TLS 状态；底层 fd 仍由 cleanup_connection 显式关闭。
void tls_free(SSL* ssl) {
    if (ssl) SSL_free(ssl);
}
