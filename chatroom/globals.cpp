#include "globals.h"
#include <fstream>
#include <iostream>
using json = nlohmann::json;

std::unordered_map<int,Client> clients;//uid -> Client
std::unordered_map<int, std::string> pending_buffers;//处理待认证的客户端，只分配fd和字符串，不给他们分配客户端，因为没必要
std::unordered_map<std::string,int> name_to_uid;//用户名->uid
std::set<std::string> usernames;//用户名
std::map<int, Room> rooms;
std::map<std::string, int> roomNameToId;
std::unordered_map<int, int> uid_to_fd;//uid -> fd
std::unordered_map<int,int> fd_to_uid;//fd -> uid
int nextRoomId = 1;
const int defaultRoomId = 0;
int client_uid = 0;
int client_count = 0;
int next_uid=1;
pthread_mutex_t global_mutex = PTHREAD_MUTEX_INITIALIZER;

void save_users() {
    printf("save_users\n");
    json j;
    j["next_uid"] = next_uid;

    // 遍历所有在线用户（client_map 存的是当前在线的，但如果你要存全部用户，需要另一个全局表）
    // 这里我们暂时只存当前在线用户，因为目前没有离线用户系统。
    // 但如果你未来要支持“注册用户永久保存”，你需要一个单独的 users 表。
    // 现在先存在线用户。
    for (const auto& pair : clients) {
        const Client& c = pair.second;
        json user_json;
        user_json["uid"] = c.uid;
        user_json["name"] = c.name;
        user_json["password"] = c.password;  // 明文，可后续加密
        user_json["current_room_id"] = c.current_room_id;
        j["users"].push_back(user_json);
    }
    std::ofstream file("users.json");
    if (file.is_open()) {
        file << j.dump(4);  // 缩进4空格，方便阅读
        std::cout << "[系统] 用户数据已保存到 users.json" << std::endl;
    } else {
        std::cerr << "[错误] 无法写入 users.json" << std::endl;
    }
}
void load_users() {
    std::ifstream file("users.json");
    if (!file.is_open()) {
        std::cout << "[系统] 未找到用户数据文件，使用全新初始化" << std::endl;
        return;
    }

    try {
        json j;
        file >> j;

        next_uid = j.value("next_uid", 1);

        // 清空现有数据
        clients.clear();
        name_to_uid.clear();
        usernames.clear();   // 新增：清空用户名集合

        for (const auto& user_json : j["users"]) {
            Client c;
            c.uid = user_json["uid"];
            c.name = user_json["name"];
            c.password = user_json.value("password", "");
            c.current_room_id = user_json.value("current_room_id", 0);
            c.state = WAITING_FOR_USERNAME;
            c.recv_buffer.clear();

            clients[c.uid] = c;
            name_to_uid[c.name] = c.uid;
            usernames.insert(c.name);   // 新增：加入用户名集合
        }

        std::cout << "[系统] 成功加载 " << clients.size() << " 个用户" << std::endl;

    } catch (const std::exception& e) {
        std::cerr << "[错误] 加载用户数据失败: " << e.what() << std::endl;
        clients.clear();
        name_to_uid.clear();
        usernames.clear();   // 新增：异常时也清空
        next_uid = 1;
    }
}
