#pragma once
#include <mutex>
#include "common.h"
#include <mysql_driver.h>
#include <mysql_connection.h>
#include <cppconn/statement.h>
#include <cppconn/prepared_statement.h>
#include <cppconn/resultset.h>
#include <cppconn/exception.h>
class DatabaseHandler {
public:
    DatabaseHandler()=default;
    sql::Connection* getConnection();
    static DatabaseHandler& getInstance();
    bool init(const std::string& host, const std::string& user, const std::string& password, const std::string& database,int port);
    DatabaseHandler(const DatabaseHandler&) = delete;
    DatabaseHandler& operator=(const DatabaseHandler&) = delete;
    bool getUserPassword(const std::string& username, std::string& passwordWaited);
    bool registerUser(const std::string& username, const std::string& password,int currentRoomId);
    Client findUserByName(const std::string &username); 
    int getUidByName(const std::string);
    ~DatabaseHandler();
    bool updateUserRoom(int uid,int roomId);
private:
    sql::Connection*conn_{nullptr};
    std::mutex mtx_;
};