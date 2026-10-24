#pragma once
#include <mutex>
#include "common.h"
#include <mysql_driver.h>
#include <mysql_connection.h>
#include <cppconn/statement.h>
#include <cppconn/prepared_statement.h>
#include <cppconn/resultset.h>
#include <cppconn/exception.h>
#include <memory>

class DatabaseHandler {
public:
    DatabaseHandler()=default;
    sql::Connection* getConnection();
    static DatabaseHandler& getInstance();
    bool init(const std::string& host, const std::string& user, const std::string& password, const std::string& database,int port);
    // 从 CHATROOM_DB_* 环境变量读连接参数；密码必填，缺了直接失败
    bool initFromEnv();
    DatabaseHandler(const DatabaseHandler&) = delete;
    DatabaseHandler& operator=(const DatabaseHandler&) = delete;
    bool getUserPassword(const std::string& username, std::string& passwordWaited);
    bool registerUser(const std::string& username, const std::string& password,int currentRoomId);
    Client findUserByName(const std::string &username); 
    int getUidByName(const std::string&username);
    ~DatabaseHandler();
    bool updateUserRoom(int uid,int roomId);
    bool loadRoomForInit(int roomId, 
                         std::string& outName,
                         std::string& outTopic,
                         int& outOwnerUid, 
                         bool& outLocked, 
                         std::string& outPassword,
                         std::set<int>& outAdmins);
    // 更新房主
    bool updateRoomOwner(int roomId, int newOwnerUid);

    //添加管理员
    bool addAdmin(int roomId, int uid);

    // 移除管理员
    bool removeAdmin(int roomId, int uid);

    // 添加固定成员（用户加入房间）
    bool addFixedMember(int roomId, int uid);

    // 移除固定成员（用户退房或被踢）
    bool removeFixedMember(int roomId, int uid);

    // 更新锁定状态
    bool updateRoomLocked(int roomId, bool locked);

    // 更新房间密码
    bool updateRoomPassword(int roomId, const std::string& password);

    //修改房间主题（不过我觉得未来变成公告的功能更好）
    bool updateRoomTopic(int roomId, const std::string& topic);
    // 创建房间
    int createRoom(const std::string& roomName, int creatorUid);
    
    // 根据房间名查房间 ID（找不到返回 -1）
    int getRoomIdByName(const std::string& roomName);
    //原子操作，用户移动房间
    bool moveUserToRoom(int uid, int fromRoomId, int toRoomId);
    //加载固定成员
    bool loadRoomFixedMembers(int roomId, std::set<int>& outFixedMembers);
    //服务器运行结束时候调用
    bool syncAllRoomsToDB(std::unordered_map<int, RoomSession>& rooms);
    //计算房间全体成员数量
    int countRoomMembers(int roomId);
    //解散房间
    bool dissolveRoom(int roomId);
    //修改用户密码
    bool updateUserPassword(int uid, const std::string& newPassword);
    //获取房间的所有用户名
    bool getRoomAllMemberNames(int roomId, std::vector<std::string>& outNames);
    //获取房间所有管理员的用户名（含离线，供 list 应答展示；内存里的 admins_uid 只有 uid）
    bool getRoomAdminNames(int roomId, std::vector<std::string>& outNames);
    //获取房间房主的用户名（含离线，供 list 应答展示；与上者同一个坑——内存名字表只认识本次进程登录过的人）
    bool getRoomOwnerName(int roomId, std::string& outName);
    // 根据 uid 获取用户当前所在的房间 ID（失败返回 -1）
    int getUserCurrentRoom(int uid);

private:
    sql::Connection*conn_{nullptr};
    std::mutex mtx_;
    // init 时写入（启动阶段、工作线程创建之前），之后所有线程只读
    std::string host_, user_, pass_, database_;
    sql::Connection* getThreadLocalConnection();
};