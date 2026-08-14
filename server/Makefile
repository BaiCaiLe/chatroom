# 编译器设置
CXX = g++
CXXFLAGS = -std=c++17 -g -pthread -I.

# 目标可执行文件名
TARGET = chat_server

# 服务器端源文件（添加了 database_manager.cpp）
SRCS = server.cpp client_manager.cpp room_manager.cpp command_handler.cpp globals.cpp database_manager.cpp threadpool.cpp
OBJS = $(SRCS:.cpp=.o)

# 默认目标
all: $(TARGET)

# 链接生成可执行文件
$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^ -lmysqlcppconn

# 编译规则：.cpp -> .o
%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

# 清理编译产物
clean:
	rm -f $(OBJS) $(TARGET)

# 声明伪目标
.PHONY: all clean