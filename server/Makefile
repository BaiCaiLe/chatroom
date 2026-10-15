# 编译器设置
CXX = g++
# libsodium 的 dev 包免 sudo 解压在 ~/deps/libsodium（apt-get download + dpkg -x），头文件在这里
SODIUM_DIR = $(HOME)/deps/libsodium/usr
CXXFLAGS = -std=c++17 -O2 -g -pthread -I. -I$(SODIUM_DIR)/include
# 链接用 dev 包里的 .so 符号链接，运行期解析到系统已装的 libsodium.so.18（libsodium23）
LDLIBS = -L$(SODIUM_DIR)/lib/x86_64-linux-gnu -lsodium

# 目标可执行文件名
TARGET = chat_server

# 服务器端源文件（P0 新增 net_send.cpp：线程安全发送门面）
SRCS = server.cpp client_manager.cpp room_manager.cpp command_handler.cpp globals.cpp database_manager.cpp threadpool.cpp net_send.cpp password_hasher.cpp
OBJS = $(SRCS:.cpp=.o)

# 默认目标
all: $(TARGET)

# 链接生成可执行文件
$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^ -lmysqlcppconn $(LDLIBS)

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
	$(CXX) $(CXXFLAGS) -fsanitize=thread -o $@ $^ -lmysqlcppconn $(LDLIBS)

# 清理编译产物
clean:
	rm -f $(OBJS) $(TARGET) $(TSAN_TARGET)
	rm -rf tsan

# 声明伪目标
.PHONY: all clean tsan
