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

// 数据库接口只负责 SQL 和持久化；登录密码的哈希计算与校验由业务层另行调用。
// 共享的是连接配置；业务查询使用每个线程各自的 MySQL 连接，不共用一个会话。
class DatabaseHandler {
public:
    DatabaseHandler()=default;
    // 返回初始化连接的借用指针；锁只保护取指针，不保护调用方随后执行的 SQL。
    sql::Connection* getConnection();
    // 函数内静态对象提供共享实例；共享管理器不等于共享业务查询连接。
    static DatabaseHandler& getInstance();
    // 启动阶段保存配置并试连；当前端口由 host 中的连接地址指定，port 参数未使用。
    bool init(const std::string& host, const std::string& user, const std::string& password, const std::string& database,int port);
    // 从 CHATROOM_DB_* 读取配置；数据库账号密码必填，它不是聊天用户的登录密码。
    bool initFromEnv();
    // 不复制持有原始连接指针和互斥锁的管理器，避免重复释放与状态分叉。
    DatabaseHandler(const DatabaseHandler&) = delete;
    DatabaseHandler& operator=(const DatabaseHandler&) = delete;
    // 取出存储串，不校验明文；查询成功但用户不存在时，返回 true 且输出空串。
    bool getUserPassword(const std::string& username, std::string& passwordWaited);
    // password 按接口约定已是哈希串；本函数原样写入，不在数据库层重复哈希。
    bool registerUser(const std::string& username, const std::string& password,int currentRoomId);
    // 返回用户记录；password 是存储值，可能是哈希或尚未迁移的旧明文。
    Client findUserByName(const std::string &username); 
    // 查不到用户或查询失败返回 -1，不分配新 UID。
    int getUidByName(const std::string&username);
    // 释放初始化连接；业务线程自己的连接由 thread_local 智能指针另行管理。
    ~DatabaseHandler();
    // 只更新 users.current_room_id，不同步成员表或内存房间状态。
    bool updateUserRoom(int uid,int roomId);
    // 输出基本资料和管理员 UID；当前实现没有查询 topic，outTopic 保持原值。
    bool loadRoomForInit(int roomId, 
                         std::string& outName,
                         std::string& outTopic,
                         int& outOwnerUid, 
                         bool& outLocked, 
                         std::string& outPassword,
                         std::set<int>& outAdmins);
    // 只改 rooms.owner_uid；权限判断和内存房主更新不在此函数中完成。
    bool updateRoomOwner(int roomId, int newOwnerUid);

    // 持久化管理员关系；重复关系由 INSERT IGNORE 避免重复插入。
    bool addAdmin(int roomId, int uid);

    // 删除管理员关系，不改变固定成员资格。
    bool removeAdmin(int roomId, int uid);

    // 固定成员表示持久化的房间归属，不等同于当前在线连接集合。
    bool addFixedMember(int roomId, int uid);

    // 只删固定成员关系，不自动更新用户当前位置或管理员关系。
    bool removeFixedMember(int roomId, int uid);

    // 将 bool 转成数据库的 0/1；本函数不检查调用者的管理权限。
    bool updateRoomLocked(int roomId, bool locked);

    // 房间进入密码目前原样存储，不走用户登录密码的哈希模块。
    bool updateRoomPassword(int roomId, const std::string& password);

    // 更新数据库主题；当前实现把影响行数为零视为失败。
    bool updateRoomTopic(int roomId, const std::string& topic);
    // 用事务创建房间、房主成员关系和管理员关系；成功返回新 ID，失败返回 -1。
    int createRoom(const std::string& roomName, int creatorUid);
    
    // 仅查询已有房间；查不到或 SQL 失败返回 -1。
    int getRoomIdByName(const std::string& roomName);
    // 启动时取全部房间 ID（按 id 升序）；只返回 id，属性由 loadRoomForInit 读取。
    std::vector<int> loadAllRoomIds();
    // 用数据库事务同步旧成员、旧管理员、新成员和用户当前位置，不修改内存房间。
    bool moveUserToRoom(int uid, int fromRoomId, int toRoomId);
    // 查询固定成员 UID，结果可以包含离线用户；空结果也属于查询成功。
    bool loadRoomFixedMembers(int roomId, std::set<int>& outFixedMembers);
    // 同步房间属性和管理员；调用方保证内存视图稳定，函数内部不拿房间锁。
    bool syncAllRoomsToDB(std::unordered_map<int, RoomSession>& rooms);
    // COUNT(*) 统计固定成员，不是在线人数；查询失败返回 -1。
    int countRoomMembers(int roomId);
    // 事务内删除房间关系，并把仍指向该房间的用户归到大厅；大厅不能解散。
    bool dissolveRoom(int roomId);
    // newPassword 按约定是已生成的登录密码哈希；SQL 层只保存它。
    bool updateUserPassword(int uid, const std::string& newPassword);
    // 用 JOIN 从持久化成员关系取用户名，包含离线成员。
    bool getRoomAllMemberNames(int roomId, std::vector<std::string>& outNames);
    // 直接查 users 表得到管理员名字，避免只查内存名字表时漏掉离线用户。
    bool getRoomAdminNames(int roomId, std::vector<std::string>& outNames);
    // 连接房间记录与用户记录取得房主名字；无匹配记录时返回 false。
    bool getRoomOwnerName(int roomId, std::string& outName);
    // 返回库里的当前位置；不是实时读取 Connection，查不到或失败返回 -1。
    int getUserCurrentRoom(int uid);

private:
    // init 建立的连接由管理器拥有；业务方法不通过它执行并发查询。
    sql::Connection*conn_{nullptr};
    // 保护初始化和 getConnection 取指针，不是一把包住所有 SQL 的全局查询锁。
    std::mutex mtx_;
    // 启动阶段写入，创建 worker 后只读；pass_ 是数据库账号密码，不应输出到日志。
    std::string host_, user_, pass_, database_;
    // 每线程首次使用时建连接，后续复用；返回借用指针，调用方不能 delete。
    sql::Connection* getThreadLocalConnection();
};