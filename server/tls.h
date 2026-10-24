#ifndef TLS_H
#define TLS_H

// 服务端 TLS 封装：业务代码不直接碰 OpenSSL。
// 线程约定：SSL* 只允许 reactor（主线程）碰——握手、将来的 SSL_read/SSL_write 都在那里，
// 阶段 1 的 outbox 就是为了保证这一点。

#include <openssl/ssl.h>
#include <sys/types.h>
#include <string>

// 进程启动时调一次：加载证书/私钥，建好 SSL_CTX。失败时 err 里有原因
bool tls_init(const std::string& cert_path, const std::string& key_path, std::string& err);

// 新连接进来时调一次：建 SSL 对象并置成服务端握手态（fd 必须已是非阻塞）。
// 失败返回 nullptr，不持有 fd 所有权（fd 仍归调用方关）
SSL* tls_new_conn(int fd, std::string& err);

enum class TlsResult {
    ESTABLISHED,   // 握手完成
    WANT,          // 还差数据/缓冲，等下一次可读或可写事件再推进
    FATAL,         // 握手失败，调用方应断开
};

// 推进一次握手（调一次 SSL_accept）。
// want_write 输出本次是不是在等 socket 可写，调用方据此加减 EPOLLOUT
TlsResult tls_handshake_step(SSL* ssl, bool& want_write, std::string& err);

// SSL_read / SSL_write 的结果：把 OpenSSL 的一堆错误码收敛成四种调用方真会分支的情况
enum class TlsIoResult {
    OK,      // 成功，n 是本次读/写的字节数（可能是部分写）
    RETRY,   // 没进展，等 socket 可读/可写；want_write 指出等哪个
    CLOSED,  // 读：对端发了 close_notify（或直接断 TCP）；写：连接已不可用
    ERROR,   // 致命错误，err 里有原因，调用方应断开
};

// 读一段（调一次 SSL_read）。OK 时 n>0；len 不要超过 INT_MAX
TlsIoResult tls_read(SSL* ssl, void* buf, size_t len, ssize_t& n, bool& want_write, std::string& err);

// 写一段（调一次 SSL_write）。开了 PARTIAL_WRITE，OK 时 n 可能小于 len
TlsIoResult tls_write(SSL* ssl, const void* buf, size_t len, ssize_t& n, bool& want_write, std::string& err);

// 尽力发 close_notify：非阻塞、只调一次，等不到对端回包就算了
void tls_shutdown(SSL* ssl);

// 协议版本 + 密码套件，握手成功后打日志用
std::string tls_desc(SSL* ssl);

void tls_free(SSL* ssl);

#endif // TLS_H
