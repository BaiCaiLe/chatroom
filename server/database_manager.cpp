#include "database_manager.h"
#include "globals.h"
#include <cstdlib>
#include <chrono>

DatabaseHandler& DatabaseHandler::getInstance() {
    static DatabaseHandler instance;
    return instance;
}
DatabaseHandler::~DatabaseHandler() {
    if (conn_) {
        delete conn_;
        conn_ = nullptr;
    }
}
bool DatabaseHandler::init(const std::string& host, const std::string& user,
                           const std::string& password, const std::string& database,
                           int port=3306) {
    std::lock_guard<std::mutex> lock(mtx_); // 防止多线程同时初始化
    host_ = host;
    user_ = user;
    pass_ = password;
    database_ = database;
    try {
        // 1. 获取 MySQL 驱动实例
        sql::mysql::MySQL_Driver* driver = sql::mysql::get_mysql_driver_instance();
        // 2. 建立 TCP 连接
        conn_ = driver->connect(host, user, password);
        // 3. 选中具体的数据库
        conn_->setSchema(database);
        // 4. 设置字符集（防止中文乱码）
        conn_->setClientOption("characterSetResults", "utf8mb4");
        
        std::cout << "[Database] 连接成功！" << std::endl;
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] 连接失败: " << e.what() << std::endl;
        return false;
    }
}

bool DatabaseHandler::initFromEnv() {
    const char* pass = std::getenv("CHATROOM_DB_PASSWORD");
    if (!pass || !*pass) {
        std::cerr << "[Database] 缺少环境变量 CHATROOM_DB_PASSWORD，拒绝启动" << std::endl;
        return false;
    }
    auto env_or = [](const char* name, const char* fallback) {
        const char* v = std::getenv(name);
        return (v && *v) ? std::string(v) : std::string(fallback);
    };
    return init(env_or("CHATROOM_DB_HOST", "tcp://127.0.0.1:3306"),
                env_or("CHATROOM_DB_USER", "chatuser"),
                pass,
                env_or("CHATROOM_DB_NAME", "chatroom"),
                3306);
}

bool DatabaseHandler::getUserPassword(const std::string& username,std::string& passwordWaited) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if(!conn){
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return false;
        }
        sql::PreparedStatement* pstmt = conn->prepareStatement(
            "SELECT password FROM users WHERE name = ?"
        );
        pstmt->setString(1, username);
        sql::ResultSet* res = pstmt->executeQuery();
        std::string password;
        if (res->next()) {
            password = res->getString("password");
        }
        delete res;
        delete pstmt;
        passwordWaited = password;
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] 查询失败: " << e.what() << std::endl;
        return false;
    }
}
bool DatabaseHandler::registerUser(const std::string& username, const std::string& password,
    int currentRoomId){
        try {
            sql::Connection* conn = getThreadLocalConnection();
            if (!conn) {
                std::cerr << "[Database] 未初始化连接" << std::endl;
                return false;
            }
            sql::PreparedStatement* pstmt = conn->prepareStatement(
            "INSERT INTO users (name, password, current_room_id) VALUES (?, ?, ?)"
        );
        pstmt->setString(1, username);
        pstmt->setString(2, password);
        pstmt->setInt(3, currentRoomId);
        pstmt->execute();
        delete pstmt;
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] 注册失败: " << e.what() << std::endl;
        return false;
    }
}
Client DatabaseHandler::findUserByName(const std::string& username) {
    Client client;
    // 极其重要：显式设置默认值为 -1，防止返回未初始化的垃圾值
    client.uid = -1;
    client.current_room_id = -1;
    client.name = "";
    client.password = "";
    
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
        std::cerr << "Database connection is null!" << std::endl;
        return Client{};
        }
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("SELECT uid, name, password, current_room_id FROM users WHERE name = ?")
        );
        pstmt->setString(1, username);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());
        
        if (res->next()) {
            // 查到了！把数据库里的值全部填进 Client
            client.uid = res->getInt("uid");
            client.name = res->getString("name");          
            client.password = res->getString("password");
            client.current_room_id = res->getInt("current_room_id");
        }
        // 如果没查到，上面显式设置的 uid = -1 会原样返回
    } catch (const sql::SQLException& e) {
        std::cerr << "查询用户失败: " << e.what() << std::endl;
    }
    
    return client;
}
sql::Connection* DatabaseHandler::getConnection() {
    std::lock_guard<std::mutex> lock(mtx_);  // 确保线程安全
    return conn_;
}

//   根据用户名查询 UID  
int DatabaseHandler::getUidByName(const std::string& username) {

    
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return -1;
        }
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("SELECT uid FROM users WHERE name = ?")
        );
        pstmt->setString(1, username);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());
        
        if (res->next()) {
            return res->getInt("uid");
        }
        // 用户名不存在，返回 -1
        return -1;

    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] getUidByName 失败: " << e.what() << std::endl;
        return -1;
    }
}

bool DatabaseHandler::updateUserRoom(int uid, int roomId) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return false;
        }
        sql::PreparedStatement* pstmt = conn->prepareStatement(
            "UPDATE users SET current_room_id = ? WHERE uid = ?"
        );
        pstmt->setInt(1, roomId);
        pstmt->setInt(2, uid);
        int affected = pstmt->executeUpdate();
        delete pstmt;
        if (affected == 0) {
            // executeUpdate 返回的是"实际改变的行数"，新值和旧值相同也返回 0
            // （比如 uid 本来就不在任何房间，退出/断线时又写一次 -1），
            // 不能据此判定用户不存在。再查一次：真的查不到才算失败
            std::unique_ptr<sql::PreparedStatement> check(
                conn->prepareStatement("SELECT 1 FROM users WHERE uid = ?")
            );
            check->setInt(1, uid);
            std::unique_ptr<sql::ResultSet> res(check->executeQuery());
            if (!res->next()) {
                std::cerr << "[Database] 未找到 uid=" << uid << " 的用户" << std::endl;
                return false;
            }
        }
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] 更新房间ID失败: " << e.what() << std::endl;
        return false;
    }
}

bool DatabaseHandler::loadRoomForInit(int roomId, 
                                      std::string& outName,
                                      std::string& outTopic,
                                      int& outOwnerUid, 
                                      bool& outLocked, 
                                      std::string& outPassword,
                                      std::set<int>& outAdmins) {
                                          
        try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return false;
        }
        // 1. 查询房间主表 
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("SELECT name, owner_uid, locked, password FROM rooms WHERE id = ?")
        );
        pstmt->setInt(1, roomId);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());

        if (!res->next()) {
            std::cerr << "[Database] 房间 ID=" << roomId << " 不存在" << std::endl;
            return false;
        }

        // 填充基本信息
        outName = res->getString("name");
        outOwnerUid = res->getInt("owner_uid");
        outLocked = (res->getInt("locked") == 1);
        outPassword = res->isNull("password") ? "" : res->getString("password");

        // 2. 查询管理员列表 
        outAdmins.clear();
        pstmt.reset(conn->prepareStatement("SELECT user_id FROM room_admins WHERE room_id = ?"));
        pstmt->setInt(1, roomId);
        res.reset(pstmt->executeQuery());
        while (res->next()) {
            outAdmins.insert(res->getInt("user_id"));
        }

        return true;

    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] loadRoomForInit 失败: " << e.what() << std::endl;
        return false;
    }
}

// 更新房主 
bool DatabaseHandler::updateRoomOwner(int roomId, int newOwnerUid) {
    
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return false;
        }
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("UPDATE rooms SET owner_uid = ? WHERE id = ?")
        );
        pstmt->setInt(1, newOwnerUid);
        pstmt->setInt(2, roomId);
        pstmt->executeUpdate();
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] updateRoomOwner 失败: " << e.what() << std::endl;
        return false;
    }
}

// 添加管理员 
bool DatabaseHandler::addAdmin(int roomId, int uid) {
    
    try {
        sql::Connection* conn = getThreadLocalConnection();

        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return false;
        }
        // 使用 INSERT IGNORE：如果已存在则忽略，不报错
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("INSERT IGNORE INTO room_admins (room_id, user_id) VALUES (?, ?)")
        );
        pstmt->setInt(1, roomId);
        pstmt->setInt(2, uid);
        pstmt->executeUpdate();
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] addAdmin 失败: " << e.what() << std::endl;
        return false;
    }
}

// 移除管理员
bool DatabaseHandler::removeAdmin(int roomId, int uid) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return false;
        }
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("DELETE FROM room_admins WHERE room_id = ? AND user_id = ?")
        );
        pstmt->setInt(1, roomId);
        pstmt->setInt(2, uid);
        pstmt->executeUpdate();
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] removeAdmin 失败: " << e.what() << std::endl;
        return false;
    }
}

// 5. 添加固定成员
bool DatabaseHandler::addFixedMember(int roomId, int uid) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return false;
        }
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("INSERT IGNORE INTO room_members (room_id, user_id) VALUES (?, ?)")
        );
        pstmt->setInt(1, roomId);
        pstmt->setInt(2, uid);
        pstmt->executeUpdate();
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] addFixedMember 失败: " << e.what() << std::endl;
        return false;
    }
}

// 6. 移除固定成员 
bool DatabaseHandler::removeFixedMember(int roomId, int uid) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return false;
        }
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("DELETE FROM room_members WHERE room_id = ? AND user_id = ?")
        );
        pstmt->setInt(1, roomId);
        pstmt->setInt(2, uid);
        pstmt->executeUpdate();
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] removeFixedMember 失败: " << e.what() << std::endl;
        return false;
    }
}

// 更新锁定状态 
bool DatabaseHandler::updateRoomLocked(int roomId, bool locked) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return false;
        }
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("UPDATE rooms SET locked = ? WHERE id = ?")
        );
        pstmt->setInt(1, locked ? 1 : 0);
        pstmt->setInt(2, roomId);
        pstmt->executeUpdate();
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] updateRoomLocked 失败: " << e.what() << std::endl;
        return false;
    }
}

// 更新房间密码 
bool DatabaseHandler::updateRoomPassword(int roomId, const std::string& password) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return false;
        }
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("UPDATE rooms SET password = ? WHERE id = ?")
        );
        pstmt->setString(1, password);
        pstmt->setInt(2, roomId);
        pstmt->executeUpdate();
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] updateRoomPassword 失败: " << e.what() << std::endl;
        return false;
    }
}

//   修改房间主题  
bool DatabaseHandler::updateRoomTopic(int roomId, const std::string& newTopic) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return false;
        }
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("UPDATE rooms SET topic = ? WHERE id = ?")
        );
        pstmt->setString(1, newTopic);
        pstmt->setInt(2, roomId);
        int affectedRows = pstmt->executeUpdate();
        if (affectedRows == 0) {
            std::cerr << "[Database] 房间 ID=" << roomId << " 不存在，更新主题失败" << std::endl;
            return false;
        }
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] updateRoomTopic 失败: " << e.what() << std::endl;
        return false;
    }
}

// 创建房间 
int DatabaseHandler::createRoom(const std::string& roomName, int creatorUid) {
    sql::Connection* conn = getThreadLocalConnection();
    if (!conn) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return -1;
    }
    try {

        //  检查房间名是否已存在
        std::unique_ptr<sql::PreparedStatement> checkStmt(
            conn->prepareStatement("SELECT COUNT(*) FROM rooms WHERE name = ?")
        );
        checkStmt->setString(1, roomName);
        std::unique_ptr<sql::ResultSet> checkRes(checkStmt->executeQuery());

        if (checkRes->next() && checkRes->getInt(1) > 0) {
            std::cerr << "[Database] 创建房间失败: 房间名 '" << roomName << "' 已存在" << std::endl;
            return -1;
        }

        // 开启事务
        conn->setAutoCommit(false);

        //  插入新房间
        std::unique_ptr<sql::PreparedStatement> insertStmt(
            conn->prepareStatement(
                "INSERT INTO rooms (name, owner_uid, locked, password, topic) VALUES (?, ?, 0, NULL, '')"
            )
        );
        insertStmt->setString(1, roomName);
        insertStmt->setInt(2, creatorUid);
        insertStmt->executeUpdate();

        // 获取自增ID
        std::unique_ptr<sql::Statement> stmt(conn->createStatement());
        std::unique_ptr<sql::ResultSet> idRes(stmt->executeQuery("SELECT LAST_INSERT_ID()"));
        int newRoomId = -1;
        if (idRes->next()) {
            newRoomId = idRes->getInt(1);
        } else {
            std::cerr << "[Database] 获取新房间ID失败" << std::endl;
            conn->rollback();
            conn->setAutoCommit(true);
            return -1;
        }

        //  把房主加入 room_members（固定成员）
        std::unique_ptr<sql::PreparedStatement> memberStmt(
            conn->prepareStatement("INSERT INTO room_members (room_id, user_id) VALUES (?, ?)")
        );
        memberStmt->setInt(1, newRoomId);
        memberStmt->setInt(2, creatorUid);
        memberStmt->executeUpdate();

        //  把房主设为管理员
        std::unique_ptr<sql::PreparedStatement> adminStmt(
            conn->prepareStatement("INSERT INTO room_admins (room_id, user_id) VALUES (?, ?)")
        );
        adminStmt->setInt(1, newRoomId);
        adminStmt->setInt(2, creatorUid);
        adminStmt->executeUpdate();

        //  提交事务
        conn->commit();
        conn->setAutoCommit(true);

        std::cout << "[Database] 房间创建成功: ID=" << newRoomId << ", 名称=" << roomName
                  << ", 房主UID=" << creatorUid << std::endl;
        return newRoomId;

    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] createRoom 失败: " << e.what() << std::endl;
        try { if (conn) { conn->rollback(); conn->setAutoCommit(true); } } catch (...) {}
        return -1;
    }
}

// 根据房间名查房间 ID（找不到返回 -1）
int DatabaseHandler::getRoomIdByName(const std::string& roomName) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return -1;
        }
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("SELECT id FROM rooms WHERE name = ?")
        );
        pstmt->setString(1, roomName);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());
        if (res->next()) {
            return res->getInt("id");
        }
        return -1;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] getRoomIdByName 失败: " << e.what() << std::endl;
        return -1;
    }
}

bool DatabaseHandler::moveUserToRoom(int uid, int fromRoomId, int toRoomId) {
    sql::Connection* conn = getThreadLocalConnection();
    if (!conn) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }
    try {

        // 如果原房间和新房间相同，直接返回成功（无需操作）
        if (fromRoomId == toRoomId) {
            return true;
        }

        // 1. 开启事务
        conn->setAutoCommit(false);

        // 2. 从原房间移除固定成员
        std::unique_ptr<sql::PreparedStatement> pstmtRemove(
            conn->prepareStatement("DELETE FROM room_members WHERE room_id = ? AND user_id = ?")
        );
        pstmtRemove->setInt(1, fromRoomId);
        pstmtRemove->setInt(2, uid);
        pstmtRemove->executeUpdate();

        // 2.1 一并撤销原房间的管理员身份。
        // 内存里离开房间时就 erase 了 admins_uid，库里的行不删就会残留：
        // 房间休眠后复活会从 room_admins 把这个早已不在房里的人恢复成管理员，
        // 同一个人"离开后再进来"是否还是管理员，取决于房间中间有没有休眠过
        std::unique_ptr<sql::PreparedStatement> pstmtUnadmin(
            conn->prepareStatement("DELETE FROM room_admins WHERE room_id = ? AND user_id = ?")
        );
        pstmtUnadmin->setInt(1, fromRoomId);
        pstmtUnadmin->setInt(2, uid);
        pstmtUnadmin->executeUpdate();

        // 3. 加入新房间（固定成员）
        std::unique_ptr<sql::PreparedStatement> pstmtAdd(
            conn->prepareStatement("INSERT IGNORE INTO room_members (room_id, user_id) VALUES (?, ?)")
        );
        pstmtAdd->setInt(1, toRoomId);
        pstmtAdd->setInt(2, uid);
        pstmtAdd->executeUpdate();

        // 4. 更新用户自己的 current_room_id
        std::unique_ptr<sql::PreparedStatement> pstmtUser(
            conn->prepareStatement("UPDATE users SET current_room_id = ? WHERE uid = ?")
        );
        pstmtUser->setInt(1, toRoomId);
        pstmtUser->setInt(2, uid);
        int affected = pstmtUser->executeUpdate();

        if (affected == 0) {
            std::cerr << "[Database] 用户 " << uid << " 不存在，迁移失败" << std::endl;
            conn->rollback();
            conn->setAutoCommit(true);
            return false;
        }

        // 5. 提交事务
        conn->commit();
        conn->setAutoCommit(true);

        std::cout << "[Database] 用户 " << uid << " 从房间 " << fromRoomId
                  << " 迁移到房间 " << toRoomId << " 成功" << std::endl;
        return true;

    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] moveUserToRoom 失败: " << e.what() << std::endl;
        try { if (conn) { conn->rollback(); conn->setAutoCommit(true); } } catch (...) {}
        return false;
    }
}

// 加载房间固定成员列表（全体成员） 
bool DatabaseHandler::loadRoomFixedMembers(int roomId, std::set<int>& outFixedMembers) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return false;
        }
        outFixedMembers.clear();
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("SELECT user_id FROM room_members WHERE room_id = ?")
        );
        pstmt->setInt(1, roomId);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());

        while (res->next()) {
            outFixedMembers.insert(res->getInt("user_id"));
        }
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] loadRoomFixedMembers 失败: " << e.what() << std::endl;
        return false;
    }
}

//   同步所有内存房间到数据库  
bool DatabaseHandler::syncAllRoomsToDB(std::unordered_map<int, RoomSession>& rooms) {
    sql::Connection* conn = getThreadLocalConnection();
    if (!conn) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }
    try {

        if (rooms.empty()) {
            std::cout << "[Database] 没有房间需要同步" << std::endl;
            return true;
        }

        std::cout << "[Database] 开始同步 " << rooms.size() << " 个房间到数据库..." << std::endl;

        int successCount = 0;
        int failCount = 0;

        conn->setAutoCommit(false);

        for (const auto& pair : rooms) {
            int roomId = pair.first;
            const RoomSession& session = pair.second;

            try {
                std::unique_ptr<sql::PreparedStatement> pstmtRoom(
                    conn->prepareStatement(
                        "UPDATE rooms SET topic = ?, owner_uid = ?, locked = ?, password = ? WHERE id = ?"
                    )
                );
                pstmtRoom->setString(1, session.topic);
                pstmtRoom->setInt(2, session.owner_uid);
                pstmtRoom->setInt(3, session.locked ? 1 : 0);
                pstmtRoom->setString(4, session.password);
                pstmtRoom->setInt(5, roomId);
                int affected = pstmtRoom->executeUpdate();

                if (affected == 0) {
                    std::cerr << "[Database] 警告：房间 " << roomId << " 在数据库中不存在，跳过同步" << std::endl;
                    failCount++;
                    continue;
                }

                std::unique_ptr<sql::PreparedStatement> pstmtDeleteAdmin(
                    conn->prepareStatement("DELETE FROM room_admins WHERE room_id = ?")
                );
                pstmtDeleteAdmin->setInt(1, roomId);
                pstmtDeleteAdmin->executeUpdate();

                if (!session.admins_uid.empty()) {
                    std::string sql = "INSERT INTO room_admins (room_id, user_id) VALUES ";
                    int count = 0;
                    for (int uid : session.admins_uid) {
                        if (count++ > 0) sql += ", ";
                        sql += "(" + std::to_string(roomId) + ", " + std::to_string(uid) + ")";
                    }
                    sql += ";";
                    std::unique_ptr<sql::Statement> stmt(conn->createStatement());
                    stmt->executeUpdate(sql);
                }

                successCount++;

            } catch (const sql::SQLException& e) {
                std::cerr << "[Database] 同步房间 " << roomId << " 失败: " << e.what() << std::endl;
                failCount++;
            }
        }

        conn->commit();
        conn->setAutoCommit(true);

        std::cout << "[Database] 同步完成！成功: " << successCount
                  << " 个房间，失败: " << failCount << " 个房间" << std::endl;

        return (failCount == 0);

    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] 同步过程中发生严重错误，回滚所有操作: " << e.what() << std::endl;
        try { if (conn) { conn->rollback(); conn->setAutoCommit(true); } } catch (...) {}
        return false;
    }
}

//   查询房间固定成员数量  
int DatabaseHandler::countRoomMembers(int roomId) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return -1;
        }
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("SELECT COUNT(*) FROM room_members WHERE room_id = ?")
        );
        pstmt->setInt(1, roomId);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());

        if (res->next()) {
            return res->getInt(1);
        }
        return 0;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] countRoomMembers 失败: " << e.what() << std::endl;
        return -1;
    }
}
// 解散房间：删除房间及其成员/管理员关系，并把还指向它的用户（含离线）挪回大厅
bool DatabaseHandler::dissolveRoom(int roomId) {
    if (roomId == defaultRoomId) {
        std::cerr << "[Database] 大厅不可解散" << std::endl;
        return false;
    }

    sql::Connection* conn = getThreadLocalConnection();
    if (!conn) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }
    try {
        conn->setAutoCommit(false);

        std::unique_ptr<sql::PreparedStatement> pstmtMembers(
            conn->prepareStatement("DELETE FROM room_members WHERE room_id = ?")
        );
        pstmtMembers->setInt(1, roomId);
        pstmtMembers->executeUpdate();

        std::unique_ptr<sql::PreparedStatement> pstmtAdmins(
            conn->prepareStatement("DELETE FROM room_admins WHERE room_id = ?")
        );
        pstmtAdmins->setInt(1, roomId);
        pstmtAdmins->executeUpdate();

        // 离线成员没走 moveUserToRoom，这里统一把残留的当前位置归到大厅
        std::unique_ptr<sql::PreparedStatement> pstmtUsers(
            conn->prepareStatement("UPDATE users SET current_room_id = ? WHERE current_room_id = ?")
        );
        pstmtUsers->setInt(1, defaultRoomId);
        pstmtUsers->setInt(2, roomId);
        pstmtUsers->executeUpdate();

        std::unique_ptr<sql::PreparedStatement> pstmtRoom(
            conn->prepareStatement("DELETE FROM rooms WHERE id = ?")
        );
        pstmtRoom->setInt(1, roomId);
        int affected = pstmtRoom->executeUpdate();

        if (affected == 0) {
            std::cerr << "[Database] 房间 " << roomId << " 不存在，解散失败" << std::endl;
            conn->rollback();
            conn->setAutoCommit(true);
            return false;
        }

        conn->commit();
        conn->setAutoCommit(true);
        std::cout << "[Database] 房间 " << roomId << " 已从数据库删除" << std::endl;
        return true;

    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] dissolveRoom 失败: " << e.what() << std::endl;
        try { if (conn) { conn->rollback(); conn->setAutoCommit(true); } } catch (...) {}
        return false;
    }
}

// 修改用户登录密码
bool DatabaseHandler::updateUserPassword(int uid, const std::string& newPassword) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return false;
        }
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("UPDATE users SET password = ? WHERE uid = ?")
        );
        pstmt->setString(1, newPassword);
        pstmt->setInt(2, uid);
        int affected = pstmt->executeUpdate();

        if (affected == 0) {
            std::cerr << "[Database] 用户 uid=" << uid << " 不存在，修改密码失败" << std::endl;
            return false;
        }
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] updateUserPassword 失败: " << e.what() << std::endl;
        return false;
    }
}
// 获取房间所有成员（含用户名） 
bool DatabaseHandler::getRoomAllMemberNames(int roomId, std::vector<std::string>& outNames) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) return false;

        outNames.clear();
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement(
                "SELECT u.name FROM room_members rm JOIN users u ON rm.user_id = u.uid WHERE rm.room_id = ?"
            )
        );
        pstmt->setInt(1, roomId);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());

        while (res->next()) {
            outNames.push_back(res->getString("name"));
        }
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] getRoomAllMemberNames 失败: " << e.what() << std::endl;
        return false;
    }
}

//  获取房间所有管理员的用户名（含离线）
//  不能用 get_name_of(uid)：那是内存名字表，本次进程没登录过的用户查不到，
//  离线管理员会显示成空串。这里和 all 成员列表一样直接查库。
bool DatabaseHandler::getRoomAdminNames(int roomId, std::vector<std::string>& outNames) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) return false;

        outNames.clear();
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement(
                "SELECT u.name FROM room_admins ra JOIN users u ON ra.user_id = u.uid WHERE ra.room_id = ?"
            )
        );
        pstmt->setInt(1, roomId);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());

        while (res->next()) {
            outNames.push_back(res->getString("name"));
        }
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] getRoomAdminNames 失败: " << e.what() << std::endl;
        return false;
    }
}

//  获取房间房主的用户名（含离线）
//  与 getRoomAdminNames 同一个坑：get_name_of 是内存名字表，
//  服务器重启后房主还没登录过会查成空串，list 应答的 owner 字段就没了
bool DatabaseHandler::getRoomOwnerName(int roomId, std::string& outName) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) return false;

        outName.clear();
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement(
                "SELECT u.name FROM rooms r JOIN users u ON r.owner_uid = u.uid WHERE r.id = ?"
            )
        );
        pstmt->setInt(1, roomId);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());

        if (res->next()) {
            outName = res->getString("name");
            return true;
        }
        return false;   // 房间不在库里（大厅 id=0 不在 rooms 表）→ 名字留空，同 getRoomAdminNames 的失败语义
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] getRoomOwnerName 失败: " << e.what() << std::endl;
        return false;
    }
}

//  获取用户当前房间 ID 
int DatabaseHandler::getUserCurrentRoom(int uid) {
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return -1;
        }
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("SELECT current_room_id FROM users WHERE uid = ?")
        );
        pstmt->setInt(1, uid);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());

        if (res->next()) {
            return res->getInt("current_room_id");
        }
        return -1;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] getUserCurrentRoom 失败: " << e.what() << std::endl;
        return -1;
    }
}
sql::Connection* DatabaseHandler::getThreadLocalConnection() {
    thread_local std::unique_ptr<sql::Connection> conn;
    thread_local std::chrono::steady_clock::time_point last_used{};

    const auto now = std::chrono::steady_clock::now();
    // MySQL 按 wait_timeout 掐掉空闲连接；闲置后用 SELECT 1 探活，死了就重建
    if (conn && now - last_used > std::chrono::seconds(30)) {
        try {
            std::unique_ptr<sql::Statement> stmt(conn->createStatement());
            stmt->execute("SELECT 1");
        } catch (const sql::SQLException& e) {
            std::cerr << "[Database] 空闲连接已失效，重连: " << e.what() << std::endl;
            conn.reset();
        }
    }
    last_used = now;

    if (!conn) {
        try {
            sql::mysql::MySQL_Driver* driver = sql::mysql::get_mysql_driver_instance();
            conn = std::unique_ptr<sql::Connection>(driver->connect(host_, user_, pass_));
            conn->setSchema(database_);
            conn->setClientOption("characterSetResults", "utf8mb4");
        } catch (const sql::SQLException& e) {
            std::cerr << "Thread-local DB connection failed: " << e.what() << std::endl;
            conn = nullptr;
        }
    }
    return conn.get();
}
