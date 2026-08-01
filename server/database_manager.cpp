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
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }
    try {
        sql::PreparedStatement* pstmt = conn_->prepareStatement(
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
    std::lock_guard<std::mutex> lock(mtx_);
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }
    try {
        sql::PreparedStatement* pstmt = conn_->prepareStatement(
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
        sql::Connection* conn = getConnection();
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
int DatabaseHandler::getUidByName(const std::string username){
    int retUid = -1;
     try {
        sql::Connection* conn = getConnection();
        std::unique_ptr<sql::PreparedStatement> pstmt(
            conn->prepareStatement("SELECT uid FROM users WHERE name = ?")
        );
        pstmt->setString(1, username);
        std::unique_ptr<sql::ResultSet> res(pstmt->executeQuery());
        
        if (res->next()) {
            // 查到了！
            retUid = res->getInt("uid");
        }
        // 如果没查到，上面显式设置的 uid = -1 会原样返回
    } catch (const sql::SQLException& e) {
        std::cerr << "查询用户失败: " << e.what() << std::endl;
    }
    
    return retUid;
}
bool DatabaseHandler::updateUserRoom(int uid, int roomId) {
    std::lock_guard<std::mutex> lock(mtx_);   // 确保线程安全
    if (!conn_) {
        std::cerr << "[Database] 未初始化连接" << std::endl;
        return false;
    }
    try {
        sql::PreparedStatement* pstmt = conn_->prepareStatement(
            "UPDATE users SET current_room_id = ? WHERE uid = ?"
        );
        pstmt->setInt(1, roomId);
        pstmt->setInt(2, uid);
        int affected = pstmt->executeUpdate();  // 执行更新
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



