#include "database_manager.h"
#include "globals.h"
#include <cstdlib>
#include <chrono>

// sql:: 类型来自 MySQL Connector/C++；本类把它们包装成项目需要的查询和写入接口。
// 这里可能执行阻塞 SQL，业务调用放在 worker；每个线程复用自己的数据库会话。
DatabaseHandler& DatabaseHandler::getInstance() {
    // 函数内 static 首次调用时初始化；C++ 保证初始化过程不会被多个线程重复执行。
    static DatabaseHandler instance;
    return instance;
}
DatabaseHandler::~DatabaseHandler() {
    if (conn_) {
        // 这里只释放管理器的初始化连接，不负责销毁各线程的 thread_local 连接。
        delete conn_;
        conn_ = nullptr;
    }
}
bool DatabaseHandler::init(const std::string& host, const std::string& user,
                           const std::string& password, const std::string& database,
                           int port=3306) {
    std::lock_guard<std::mutex> lock(mtx_); // 仅串行化初始化，不能靠它保护之后的业务 SQL。
    // 配置复制到管理器，供每个线程以后建立独立连接；初始化应在 worker 启动前完成。
    host_ = host;
    user_ = user;
    pass_ = password;
    database_ = database;
    try {
        // 驱动是库管理的入口对象，不由此处 delete；它不是已经连到 MySQL 的会话。
        sql::mysql::MySQL_Driver* driver = sql::mysql::get_mysql_driver_instance();
        // connect 才实际连接并认证数据库账号；端口取自 host，当前没有使用 port 参数。
        conn_ = driver->connect(host, user, password);
        // 一个 MySQL 服务可有多个数据库，setSchema 选择后续 SQL 的默认数据库。
        conn_->setSchema(database);
        // 指定查询结果的字符集，不是为字符串做加密，也不等同于完整连接字符集配置。
        conn_->setClientOption("characterSetResults", "utf8mb4");
        
        std::cout << "[Database] 连接成功！" << std::endl;
        return true;
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] 连接失败: " << e.what() << std::endl;
        return false;
    }
}

bool DatabaseHandler::initFromEnv() {
    // getenv 返回环境中的借用字符串；先检查空指针和空内容，不打印账号密码。
    const char* pass = std::getenv("CHATROOM_DB_PASSWORD");
    if (!pass || !*pass) {
        std::cerr << "[Database] 缺少环境变量 CHATROOM_DB_PASSWORD，拒绝启动" << std::endl;
        return false;
    }
    // 非秘密配置允许默认值；构造 std::string 保存副本，不长期持有 getenv 的指针。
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
        // ? 是数据占位符，用户名不拼进 SQL 文本，避免输入变成 SQL 语法。
        sql::PreparedStatement* pstmt = conn->prepareStatement(
            "SELECT password FROM users WHERE name = ?"
        );
        // 参数序号从 1 开始；绑定的是第一个 ?，不是第一个查询结果列。
        pstmt->setString(1, username);
        // executeQuery 执行 SELECT 并返回结果集；拿到结果集不代表已经停在第一行。
        sql::ResultSet* res = pstmt->executeQuery();
        std::string password;
        if (res->next()) {
            // next 推进到第一行后才能取列；存储值可能是哈希串，也可能是旧明文。
            password = res->getString("password");
        }
        // 此处是手动释放的正常路径；裸指针不会像 unique_ptr 那样在异常时自动清理。
        delete res;
        delete pstmt;
        passwordWaited = password;
        // true 表示 SQL 查询成功；没有匹配用户时输出空串，不代表认证成功。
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
        // password 是调用方生成的哈希串；数据库接口不负责把明文变成哈希。
        pstmt->setString(2, password);
        pstmt->setInt(3, currentRoomId);
        // INSERT 在默认自动提交模式下单独提交；SQL 异常会进入下面的 catch。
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
    // 正常查询没有命中时返回这份未命中记录，业务层用 uid == -1 判断没有用户。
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
        // unique_ptr 接管库返回的对象，离开作用域或遇到异常时自动 delete。
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("SELECT uid, name, password, current_room_id FROM users WHERE name = ?")
        );
        pstmt->setString(1, username);
        // res 后创建、先销毁，结果集先于它所依赖的语句释放。
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());
        
        if (res->next()) {
            // getInt/getString 按列名取当前行，返回值复制进 Client，不借用结果集内存。
            client.uid = res->getInt("uid");
            client.name = res->getString("name");          
            // 取出存储串供业务层校验；读取它不会解密出明文，也不代表已经登录成功。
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
    std::lock_guard<std::mutex> lock(mtx_);  // 只保护读取指针；返回后锁释放，不保护后续 SQL。
    return conn_;
}

// 按用户名读取数据库分配的 UID，不是为连接分配 fd 或连接代次。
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
            // 影响行数为零可能是新旧值相同，不能只凭它断定用户不存在。
            // SELECT 1 只查询是否有匹配行；存在时，这次重复更新仍按成功处理。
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
        // 先查房间主记录，再查管理员关系；这是两次查询，不是同一条 JOIN。
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("SELECT name, topic, owner_uid, locked, password FROM rooms WHERE id = ?")
        );
        pstmt->setInt(1, roomId);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());

        if (!res->next()) {
            std::cerr << "[Database] 房间 ID=" << roomId << " 不存在" << std::endl;
            return false;
        }

        // 引用输出参数让调用者拿到资料；locked 的整数值转换成 C++ bool。
        outName = res->getString("name");
        outTopic = res->getString("topic");
        outOwnerUid = res->getInt("owner_uid");
        outLocked = (res->getInt("locked") == 1);
        // SQL NULL 和空字符串不同，这里统一输出为空串；房间密码当前仍原样存储。
        outPassword = res->isNull("password") ? "" : res->getString("password");

        // 管理员可有多行，逐行放进 set；这里取得的是 UID，不是在线连接 fd。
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
        // INSERT IGNORE 可跳过重复键关系，重复添加不必再插一行；并非忽略所有 SQL 异常。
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
        // 参数类型与数据库列对应：bool 用 0/1 保存，第二个参数绑定房间 ID。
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
        // 这是进入房间的密码，当前原样写库；不要与 users.password 的哈希约定混淆。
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
        // 当前仅按影响行数判失败；为零也可能是主题没变，这里没有另查房间是否存在。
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

        // COUNT(*) 返回匹配数量；这次预查在事务之前，不会锁住房间名阻止别人同时创建。
        std::unique_ptr<sql::PreparedStatement> checkStmt(
            conn->prepareStatement("SELECT COUNT(*) FROM rooms WHERE name = ?")
        );
        checkStmt->setString(1, roomName);
        std::unique_ptr<sql::ResultSet> checkRes(checkStmt->executeQuery());

        if (checkRes->next() && checkRes->getInt(1) > 0) {
            std::cerr << "[Database] 创建房间失败: 房间名 '" << roomName << "' 已存在" << std::endl;
            return -1;
        }

        // 关闭自动提交，让房间、成员、管理员三组写入一起提交，而不是逐条生效。
        // 这是 MySQL 事务，不是 C++ 互斥锁；它也不替调用者更新内存房间状态。
        conn->setAutoCommit(false);

        // 新房间由数据库生成 ID；初始不锁定、密码为 NULL、主题为空串。
        std::unique_ptr<sql::PreparedStatement> insertStmt(
            conn->prepareStatement(
                "INSERT INTO rooms (name, owner_uid, locked, password, topic) VALUES (?, ?, 0, NULL, '')"
            )
        );
        insertStmt->setString(1, roomName);
        insertStmt->setInt(2, creatorUid);
        insertStmt->executeUpdate();

        // LAST_INSERT_ID 属于当前连接，不能换另一条数据库连接去取本次插入的 ID。
        // SQL 是固定文本，没有外部参数，因此这里使用普通 Statement。
        std::unique_ptr<sql::Statement> stmt(conn->createStatement());
        std::unique_ptr<sql::ResultSet> idRes(stmt->executeQuery("SELECT LAST_INSERT_ID()"));
        int newRoomId = -1;
        if (idRes->next()) {
            // 这里的 1 是结果列序号；与 PreparedStatement 的参数序号是两回事。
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

        // commit 提交这组写入；恢复自动提交，避免复用连接的后续操作仍困在事务模式。
        conn->commit();
        conn->setAutoCommit(true);

        std::cout << "[Database] 房间创建成功: ID=" << newRoomId << ", 名称=" << roomName
                  << ", 房主UID=" << creatorUid << std::endl;
        return newRoomId;

    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] createRoom 失败: " << e.what() << std::endl;
        // 撤销尚未提交的写入；连接本身故障时回滚也可能抛异常，这里不让清理异常外逃。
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

// 启动时一次性取回所有房间 ID，供 load_rooms() 逐个复活进内存。
// 只取 id：房间属性仍走 loadRoomForInit，避免这里再抄一份字段映射。
// 查询失败返回空列表，调用方按"没有房间可加载"处理。
std::vector<int> DatabaseHandler::loadAllRoomIds() {
    std::vector<int> ids;
    try {
        sql::Connection* conn = getThreadLocalConnection();
        if (!conn) {
            std::cerr << "[Database] 未初始化连接" << std::endl;
            return ids;
        }
        std::unique_ptr<sql::Statement> stmt(conn->createStatement());
        std::unique_ptr<sql::ResultSet> res(stmt->executeQuery("SELECT id FROM rooms ORDER BY id"));
        while (res->next()) {
            ids.push_back(res->getInt("id"));
        }
    } catch (const sql::SQLException& e) {
        std::cerr << "[Database] loadAllRoomIds 失败: " << e.what() << std::endl;
        ids.clear();
    }
    return ids;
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

        // 迁移涉及两张关系表和用户当前位置，放在一个事务中，避免只迁移了一半。
        conn->setAutoCommit(false);

        // 固定成员关系记录持久化归属；这里不操作在线连接或内存成员集合。
        std::unique_ptr<sql::PreparedStatement> pstmtRemove(
            conn->prepareStatement("DELETE FROM room_members WHERE room_id = ? AND user_id = ?")
        );
        pstmtRemove->setInt(1, fromRoomId);
        pstmtRemove->setInt(2, uid);
        pstmtRemove->executeUpdate();

        // 离开时同时撤销持久化管理员关系，否则房间重新加载会恢复已离开的管理员。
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

        // 当前把零影响行数视为迁移失败并回滚，不额外区分用户不存在与当前位置未变化。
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

// 本函数不拿全局房间锁或单房间锁，调用者必须保证传入的内存状态不会并发改变。
// 同步房间属性和管理员关系，不同步固定成员；返回 false 不等于所有写入都已回滚。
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

        // 外层只建一个事务；不是每个房间各自提交，也没有每房间的保存点。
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

                // 当前把零影响行数当作失败并跳过后续同步；属性没变时也可能落入此分支。
                if (affected == 0) {
                    std::cerr << "[Database] 警告：房间 " << roomId << " 在数据库中不存在，跳过同步" << std::endl;
                    failCount++;
                    continue;
                }

                // 用内存管理员集合替换整份持久化关系：先删旧行，再写入当前 UID 集合。
                std::unique_ptr<sql::PreparedStatement> pstmtDeleteAdmin(
                    conn->prepareStatement("DELETE FROM room_admins WHERE room_id = ?")
                );
                pstmtDeleteAdmin->setInt(1, roomId);
                pstmtDeleteAdmin->executeUpdate();

                if (!session.admins_uid.empty()) {
                    // 这里拼接的只有类型固定的整数 ID，不把用户输入的任意字符串当 SQL。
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
                // 内层只计失败，不回滚这个房间；此前成功的语句仍可能进入最后的提交。
                std::cerr << "[Database] 同步房间 " << roomId << " 失败: " << e.what() << std::endl;
                failCount++;
            }
        }

        // 有房间失败也会走到此处提交；之后用 failCount 报告是否全部成功。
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
        // COUNT(*) 聚合返回数量，不把所有成员行传回 C++ 再数；零成员与查询失败不同。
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
        // 成员、管理员、用户当前位置和房间主记录一起处理，避免只删除部分关系。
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

        // 按数据库中的当前位置统一迁回大厅，因此离线用户也覆盖到，不只处理在线集合。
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
            // DELETE 没有删到房间主记录时，也撤销此前的关系删除和用户迁移。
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
        // 注册、改密和旧数据升级先由业务层生成哈希；此处原样保存同一种编码串。
        pstmt->setString(1, newPassword);
        pstmt->setInt(2, uid);
        int affected = pstmt->executeUpdate();

        // 当前按影响行数判断；为零时不另外检查 UID 是否存在。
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
        // room_members 只存 UID，JOIN users 才取得名字；不要求用户此刻在线。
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

// 持久化管理员可能没有在线名字缓存，直接 JOIN users 避免离线管理员名字缺失。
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

// 房主身份从 rooms.owner_uid 关联到 users，名字不依赖房主是否在线或是否已有缓存。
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
        return false;   // JOIN 没有匹配记录，outName 保持上面清空后的空串。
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
    // thread_local 是线程局部存储，与网络 TLS 无关；每个调用线程有自己的一份变量。
    // 同一 worker 的不同用户任务复用此连接；不是每个聊天用户各建一条 MySQL 连接。
    // unique_ptr 拥有会话，reset 或线程退出时释放；不同 worker 不并发操作同一会话。
    thread_local std::unique_ptr<sql::Connection> conn;
    thread_local std::chrono::steady_clock::time_point last_used{};

    // steady_clock 单调计时，不会因为校准系统日期而让空闲间隔突然倒退。
    const auto now = std::chrono::steady_clock::now();
    // MySQL 可能按 wait_timeout 关闭空闲会话；超过 30 秒未取用时才做一次探活。
    // 30 秒是本地探测门槛，不是修改数据库服务的 wait_timeout 配置。
    if (conn && now - last_used > std::chrono::seconds(30)) {
        try {
            std::unique_ptr<sql::Statement> stmt(conn->createStatement());
            // 常量查询只验证本次 SQL 能执行，不读业务表，也不保证下一次查询永远成功。
            stmt->execute("SELECT 1");
        } catch (const sql::SQLException& e) {
            std::cerr << "[Database] 空闲连接已失效，重连: " << e.what() << std::endl;
            conn.reset();
        }
    }
    // 记录本次取用时间；即使后面的连接创建失败，也会更新这份时间记录。
    last_used = now;

    if (!conn) {
        try {
            // 首次使用或探活失败后才创建；读取启动时保存的配置，不共享 conn_。
            sql::mysql::MySQL_Driver* driver = sql::mysql::get_mysql_driver_instance();
            conn = std::unique_ptr<sql::Connection>(driver->connect(host_, user_, pass_));
            conn->setSchema(database_);
            conn->setClientOption("characterSetResults", "utf8mb4");
        } catch (const sql::SQLException& e) {
            std::cerr << "Thread-local DB connection failed: " << e.what() << std::endl;
            conn = nullptr;
        }
    }
    // get 只借出指针，所有权仍在本线程的 unique_ptr；失败时返回 nullptr。
    return conn.get();
}
