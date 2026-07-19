# 贡献指南 🤝

感谢你愿意为小战士聊天室贡献代码！

这个项目目前规模还比较小，但我认真对待每一份提交。以下是一些指引，帮助你的 PR 顺利被合并。

---

## 🎯 欢迎贡献的内容

- 🐛 Bug 修复
- 📦 新功能（参考 [Roadmap](README.md#-roadmap)）
- 📚 文档改进（README、代码注释）
- ⚡ 性能优化
- ✅ 测试用例
- 🎨 代码风格统一

---

## 🚀 开发环境

```bash
# 克隆
git clone https://github.com/BaiCaiLe/chatroom.git
cd chatroom

# 编译服务端
cd server && make

# 编译客户端
cd .. && make

# 清理编译产物
cd server && make clean
cd .. && make clean
```

**要求：**
- g++ 支持 C++17
- Linux / macOS / Unix（目前不支持 Windows）

---

## 🌿 分支规范

| 分支 | 用途 |
|------|------|
| `main` | 稳定版本，可直接部署 |
| `feature/xxx` | 新功能开发分支 |
| `fix/xxx` | Bug 修复分支 |

命名示例：
```bash
git checkout -b feature/mysql-support
git checkout -b fix/kick-bug
```

---

## ✅ 提交流程

1. **Fork** 这个仓库
2. 从 `main` 创建你的功能分支：
   ```bash
   git checkout -b feature/你的功能名
   ```
3. 在本地完成开发和测试
4. 提交代码（提交信息尽量清晰）：
   ```bash
   git commit -m "feat: 添加了 XXX 功能"
   git commit -m "fix: 修复了踢人时崩溃的问题"
   ```
5. 推送到你的 Fork：
   ```bash
   git push origin feature/你的功能名
   ```
6. 在 GitHub 上发起 **Pull Request**

---

## 📏 代码风格

- 使用 **C++17** 标准
- 变量命名清晰，下划线分隔（如 `client_fd`、`room_id`）
- 函数不超过 80 行逻辑，适当拆分
- 头文件用 `#ifndef XXX_H` 防止重复包含
- 全局变量集中在 `globals.h/cpp`，其他文件不要随意新增全局变量

**建议的提交信息格式：**

```
<type>: <简短描述>

<可选的详细说明>

type 可选：
  feat    新功能
  fix     Bug 修复
  refactor  重构（不改变功能）
  style   代码格式调整
  docs    文档更新
  test    测试相关
  perf    性能优化
```

---

## 🐛 发现 Bug？

欢迎提 **Issue**，请包含以下信息：

- 复现步骤
- 预期行为 vs 实际行为
- 你的操作系统和编译器版本
- 如果有日志，请附上相关日志

---

## 💬 有问题想问？

- **Issue** — 用于 Bug 报告和功能建议
- **GitHub Discussion** — 通用讨论
- **邮箱**：le318639@gmail.com

---

*一个小战士的力量有限，但一群人的力量可以走得更远。感谢你的参与！* 🙏
