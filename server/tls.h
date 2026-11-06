#ifndef TLS_H
#define TLS_H

// 每条连接的 SSL 对象只由主线程操作；worker 通过 outbox 提交消息，不直接调用 TLS。
#include <openssl/ssl.h>
#include <sys/types.h>
#include <string>

// 启动时调用一次，加载共享证书和私钥配置；失败返回 false，并填写 err。
bool tls_init(const std::string& cert_path, const std::string& key_path, std::string& err);

// 主线程为已非阻塞的 fd 创建 SSL；失败返回 nullptr，fd 始终由调用方负责关闭。
SSL* tls_new_conn(int fd, std::string& err);

enum class TlsResult {
    ESTABLISHED,   // TLS 握手完成，加密通道可用；不表示用户已登录。
    WANT,          // 暂停而不是失败；want_write 为 true 等可写，为 false 等可读。
    FATAL,         // 无法继续握手，err 有原因，调用方清理 SSL 和 fd。
};

// 主线程推进一次握手；只有 WANT 时才需要用 want_write 决定下一步等待方向。
TlsResult tls_handshake_step(SSL* ssl, bool& want_write, std::string& err);

// 这些状态只报告本次调用结果，不会自行注册 epoll 事件或关闭连接。
enum class TlsIoResult {
    OK,      // 本次返回了应用数据或接受了待发数据，n 是成功的字节数。
    RETRY,   // 没有确认应用字节进度；want_write 为 true 等可写，为 false 等可读。
    CLOSED,  // 仅读侧返回，涵盖 TLS 关闭通知和本项目识别的直接 TCP 断开。
    ERROR,   // 无法继续本次操作，err 有原因；写侧断开也归为这个状态。
};

// 主线程读取解密后的字节；OK 时 n>0，buf 容量至少为 len，len 不超过 INT_MAX。
TlsIoResult tls_read(SSL* ssl, void* buf, size_t len, ssize_t& n, bool& want_write, std::string& err);

// 主线程写明文，len 不超过 INT_MAX；RETRY 时保持内容和长度，OK 时按 n 推进。
TlsIoResult tls_write(SSL* ssl, const void* buf, size_t len, ssize_t& n, bool& want_write, std::string& err);

// 主线程尽力发送一次 close_notify，不保证通知送达，也不关闭底层 fd。
void tls_shutdown(SSL* ssl);

// 主线程在握手成功后取协议版本和密码套件名称，用于描述连接。
std::string tls_desc(SSL* ssl);

// 主线程释放 SSL 对象；不代替 tls_shutdown，也不代替 close(fd)。
void tls_free(SSL* ssl);

#endif
