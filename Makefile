# 编译器
CXX = g++
# 编译选项：C++11标准，支持pthread，头文件搜索路径（当前目录）
CXXFLAGS = -std=c++11 -pthread -I.

# 目标可执行文件名
TARGET = client
# 源文件（只有 client.cpp）
SRCS = client.cpp

# 默认目标：编译生成 client
$(TARGET): $(SRCS)
	$(CXX) $(CXXFLAGS) -o $@ $^

# 清理编译产物
clean:
	rm -f $(TARGET)

# 声明伪目标（防止与同名文件冲突）
.PHONY: all clean
all: $(TARGET)