#include "database_manager.h"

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
            std::cerr << "[Database] 未找到 uid=" << uid << " 的用户" << std::endl;
            return false;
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
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }

    try {
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn_->prepareStatement("DELETE FROM room_admins WHERE room_id = ? AND user_id = ?")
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
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }

    try {
        // INSERT IGNORE：重复加入不报错
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn_->prepareStatement("INSERT IGNORE INTO room_members (room_id, user_id) VALUES (?, ?)")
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
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }

    try {
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn_->prepareStatement("DELETE FROM room_members WHERE room_id = ? AND user_id = ?")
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
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }

    try {
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn_->prepareStatement("UPDATE rooms SET locked = ? WHERE id = ?")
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
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }

    try {
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn_->prepareStatement("UPDATE rooms SET password = ? WHERE id = ?")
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
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }

    try {
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn_->prepareStatement("UPDATE rooms SET topic = ? WHERE id = ?")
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
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return -1;
    }

    try {
        //  检查房间名是否已存在
        std::unique_ptr<sql::PreparedStatement> checkStmt(
            conn_->prepareStatement("SELECT COUNT(*) FROM rooms WHERE name = ?")
        );
        checkStmt->setString(1, roomName);
        std::unique_ptr<sql::ResultSet> checkRes(checkStmt->executeQuery());
        
        if (checkRes->next() && checkRes->getInt(1) > 0) {
            std::cerr << "[Database] 创建房间失败: 房间名 '" << roomName << "' 已存在" << std::endl;
            return -1;
        }

        // 开启事务 
        conn_->setAutoCommit(false);

        //  插入新房间 
        std::unique_ptr<sql::PreparedStatement> insertStmt(
            conn_->prepareStatement(
                "INSERT INTO rooms (name, owner_uid, locked, password, topic) VALUES (?, ?, 0, NULL, '')"
            )
        );
        insertStmt->setString(1, roomName);
        insertStmt->setInt(2, creatorUid);
        insertStmt->executeUpdate();

        // 获取自增ID
        std::unique_ptr<sql::Statement> stmt(conn_->createStatement());
        std::unique_ptr<sql::ResultSet> idRes(stmt->executeQuery("SELECT LAST_INSERT_ID()"));
        int newRoomId = -1;
        if (idRes->next()) {
            newRoomId = idRes->getInt(1);
        } else {
            std::cerr << "[Database] 获取新房间ID失败" << std::endl;
            conn_->rollback();
            conn_->setAutoCommit(true);
            return -1;
        }

        //  把房主加入 room_members（固定成员） 
        std::unique_ptr<sql::PreparedStatement> memberStmt(
            conn_->prepareStatement("INSERT INTO room_members (room_id, user_id) VALUES (?, ?)")
        );
        memberStmt->setInt(1, newRoomId);
        memberStmt->setInt(2, creatorUid);
        memberStmt->executeUpdate();

        //  把房主设为管理员 
        std::unique_ptr<sql::PreparedStatement> adminStmt(
            conn_->prepareStatement("INSERT INTO room_admins (room_id, user_id) VALUES (?, ?)")
        );
        adminStmt->setInt(1, newRoomId);
        adminStmt->setInt(2, creatorUid);
        adminStmt->executeUpdate();

        //  提交事务 
        conn_->commit();
        conn_->setAutoCommit(true);

        std::cout << "[Database] 房间创建成功: ID=" << newRoomId << ", 名称=" << roomName 
                  << ", 房主UID=" << creatorUid << std::endl;
        return newRoomId;

    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] createRoom 失败: " << e.what() << std::endl;
        try {
            conn_->rollback();
            conn_->setAutoCommit(true);
        } catch (...) {
            // 回滚失败忽略
        }
        return -1;
    }
}
// 用户迁移房间（原子操作）
bool DatabaseHandler::moveUserToRoom(int uid, int fromRoomId, int toRoomId) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }

    // 如果原房间和新房间相同，直接返回成功（无需操作）
    if (fromRoomId == toRoomId) {
        return true;
    }

    try {
        // 1. 开启事务 
        conn_->setAutoCommit(false);

        // 2. 从原房间移除固定成员  
        std::unique_ptr<sql::PreparedStatement> pstmtRemove(
            conn_->prepareStatement("DELETE FROM room_members WHERE room_id = ? AND user_id = ?")
        );
        pstmtRemove->setInt(1, fromRoomId);
        pstmtRemove->setInt(2, uid);
        pstmtRemove->executeUpdate();
        // 注意：如果该用户本来就不在原房间，删除0行也不报错，继续执行

        // 3. 加入新房间（固定成员）  
        std::unique_ptr<sql::PreparedStatement> pstmtAdd(
            conn_->prepareStatement("INSERT IGNORE INTO room_members (room_id, user_id) VALUES (?, ?)")
        );
        pstmtAdd->setInt(1, toRoomId);
        pstmtAdd->setInt(2, uid);
        pstmtAdd->executeUpdate();

        // 4. 更新用户自己的 current_room_id  
        std::unique_ptr<sql::PreparedStatement> pstmtUser(
            conn_->prepareStatement("UPDATE users SET current_room_id = ? WHERE uid = ?")
        );
        pstmtUser->setInt(1, toRoomId);
        pstmtUser->setInt(2, uid);
        int affected = pstmtUser->executeUpdate();

        if (affected == 0) {
            // 用户不存在？回滚！
            std::cerr << "[Database] 用户 " << uid << " 不存在，迁移失败" << std::endl;
            conn_->rollback();
            conn_->setAutoCommit(true);
            return false;
        }

        // 5. 提交事务  
        conn_->commit();
        conn_->setAutoCommit(true);

        std::cout << "[Database] 用户 " << uid << " 从房间 " << fromRoomId 
                  << " 迁移到房间 " << toRoomId << " 成功" << std::endl;
        return true;

    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] moveUserToRoom 失败: " << e.what() << std::endl;
        try {
            conn_->rollback();
            conn_->setAutoCommit(true);
        } catch (...) {
            // 回滚失败忽略
        }
        return false;
    }
}

// 加载房间固定成员列表（全体成员） 
bool DatabaseHandler::loadRoomFixedMembers(int roomId, std::set<int>& outFixedMembers) {
    std::lock_guard<std::mutex> lock(mtx_);   // 线程安全
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }

    try {
        outFixedMembers.clear();  // 清空输出容器

        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn_->prepareStatement("SELECT user_id FROM room_members WHERE room_id = ?")
        );
        pstmt->setInt(1, roomId);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());

        while (res->next()) {
            outFixedMembers.insert(res->getInt("user_id"));
        }

        return true;  // 即使查不到任何成员，也算成功（outFixedMembers 为空）
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] loadRoomFixedMembers 失败: " << e.what() << std::endl;
        return false;
    }
}

//   同步所有内存房间到数据库  
bool DatabaseHandler::syncAllRoomsToDB(std::unordered_map<int, RoomSession>& rooms) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }

    // 如果哈希表为空，直接返回成功（无事可做）
    if (rooms.empty()) {
        std::cout << "[Database] 没有房间需要同步" << std::endl;
        return true;
    }

    std::cout << "[Database] 开始同步 " << rooms.size() << " 个房间到数据库..." << std::endl;

    int successCount = 0;
    int failCount = 0;

    try {
        //   开启一个大的事务（全部房间一起提交）  
        conn_->setAutoCommit(false);

        for (const auto& pair : rooms) {
            int roomId = pair.first;
            const RoomSession& session = pair.second;

            try {
                //   1. 更新房间主表（topic, owner_uid, locked, password） 
                std::unique_ptr<sql::PreparedStatement> pstmtRoom(
                    conn_->prepareStatement(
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

                //   2. 全量同步管理员（先删后插） 
                std::unique_ptr<sql::PreparedStatement> pstmtDeleteAdmin(
                    conn_->prepareStatement("DELETE FROM room_admins WHERE room_id = ?")
                );
                pstmtDeleteAdmin->setInt(1, roomId);
                pstmtDeleteAdmin->executeUpdate();

                // 批量插入管理员（如果集合不为空）
                if (!session.admins_uid.empty()) {
                    // 构造批量插入 SQL（一条语句插多个值，性能更好）
                    std::string sql = "INSERT INTO room_admins (room_id, user_id) VALUES ";
                    int count = 0;
                    for (int uid : session.admins_uid) {
                        if (count++ > 0) sql += ", ";
                        sql += "(" + std::to_string(roomId) + ", " + std::to_string(uid) + ")";
                    }
                    sql += ";";

                    std::unique_ptr<sql::Statement> stmt(conn_->createStatement());
                    stmt->executeUpdate(sql);
                }

                //  注意：不同步 online_members_uid  
                // 在线状态是临时的，服务器重启后自然丢失，不需要持久化

                successCount++;

            } catch (const sql::SQLException& e) {
                std::cerr << "[Database] 同步房间 " << roomId << " 失败: " << e.what() << std::endl;
                failCount++;
                // 继续同步下一个房间（不中断整个流程）
            }
        }

        //   提交事务（全部房间一起提交）  
        conn_->commit();
        conn_->setAutoCommit(true);

        std::cout << "[Database] 同步完成！成功: " << successCount 
                  << " 个房间，失败: " << failCount << " 个房间" << std::endl;

        return (failCount == 0);  // 全部成功才返回 true

    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] 同步过程中发生严重错误，回滚所有操作: " << e.what() << std::endl;
        try {
            conn_->rollback();
            conn_->setAutoCommit(true);
        } catch (...) {
            // 回滚失败忽略
        }
        return false;
    }
}

//   查询房间固定成员数量  
int DatabaseHandler::countRoomMembers(int roomId) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return -1;
    }

    try {
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn_->prepareStatement("SELECT COUNT(*) FROM room_members WHERE room_id = ?")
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
// 修改用户登录密码
bool DatabaseHandler::updateUserPassword(int uid, const std::string& newPassword) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }

    try {
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn_->prepareStatement("UPDATE users SET password = ? WHERE uid = ?")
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
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) return false;

    try {
        outNames.clear();
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn_->prepareStatement(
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

//  获取用户当前房间 ID 
int DatabaseHandler::getUserCurrentRoom(int uid) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return -1;
    }

    try {
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn_->prepareStatement("SELECT current_room_id FROM users WHERE uid = ?")
        );
        pstmt->setInt(1, uid);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());
        
        if (res->next()) {
            return res->getInt("current_room_id");
        }
        // 用户不存在
        return -1;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] getUserCurrentRoom 失败: " << e.what() << std::endl;
        return -1;
    }
}
sql::Connection* DatabaseHandler::getThreadLocalConnection() {
    thread_local std::unique_ptr<sql::Connection> conn;
    if (!conn) {
        try {
            sql::mysql::MySQL_Driver* driver = sql::mysql::get_mysql_driver_instance();
            conn = std::unique_ptr<sql::Connection>(driver->connect("tcp://127.0.0.1:3306", "chatuser", "123456"));
            conn->setSchema("chatroom");
            conn->setClientOption("characterSetResults", "utf8mb4");
        } catch (const sql::SQLException& e) {
            std::cerr << "Thread-local DB connection failed: " << e.what() << std::endl;
            conn = nullptr;
        }
    }
    return conn.get();
}
