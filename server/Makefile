# 编译器设置
CXX = g++
# libsodium 的 dev 包免 sudo 解压在 ~/deps/libsodium（apt-get download + dpkg -x），头文件在这里
SODIUM_DIR = $(HOME)/deps/libsodium/usr
CXXFLAGS = -std=c++17 -O2 -g -pthread -MMD -MP -I. -I$(SODIUM_DIR)/include
# 显式链接静态库：目录里的 .so 是断链软链接（目标在运行时包里，没一起解包），-lsodium 会静默回退吃 .a，
# 与其靠回退机制碰运气，不如直接写死 .a 路径，行为可预期。代价：sodium 安全更新要重编译
LDLIBS = $(SODIUM_DIR)/lib/x86_64-linux-gnu/libsodium.a
# 原生 TLS 用系统 OpenSSL（libssl-dev 已装）；证书/私钥放 deploy/certs，私钥不入库
TLS_LIBS = -lssl -lcrypto

# 目标可执行文件名
TARGET = chat_server

# 服务器端源文件（net_send.cpp：线程安全发送门面；tls.cpp：OpenSSL 封装）
SRCS = server.cpp client_manager.cpp room_manager.cpp command_handler.cpp globals.cpp database_manager.cpp threadpool.cpp net_send.cpp password_hasher.cpp tls.cpp
OBJS = $(SRCS:.cpp=.o)

# 默认目标
all: $(TARGET)

# 链接生成可执行文件
$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^ -lmysqlcppconn $(LDLIBS) $(TLS_LIBS)

# 编译规则：.cpp -> .o
%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

# ============================================================
# ThreadSanitizer 版本（验证数据竞争用）：make tsan
# 对象文件放在 tsan/ 子目录，与普通版互不污染，可共存
# ============================================================
TSAN_TARGET = chat_server_tsan
TSAN_OBJS = $(SRCS:%.cpp=tsan/%.o)

tsan: $(TSAN_TARGET)

tsan/%.o: %.cpp
	@mkdir -p tsan
	$(CXX) $(CXXFLAGS) -fsanitize=thread -c $< -o $@

$(TSAN_TARGET): $(TSAN_OBJS)
	$(CXX) $(CXXFLAGS) -fsanitize=thread -o $@ $^ -lmysqlcppconn $(LDLIBS) $(TLS_LIBS)

# 清理编译产物
clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(TARGET) $(TSAN_TARGET)
	rm -rf tsan

# 头文件依赖（-MMD 自动生成 .d）：改 common.h/globals.h 时所有 include 它的 .o 会自动重编，
# 否则 Connection 这种结构体一改布局，没重编的 .o 还在按旧偏移读写 → 堆破坏、随机段错误
-include $(OBJS:.o=.d) $(TSAN_OBJS:.o=.d)

# 声明伪目标
.PHONY: all clean tsan
