#include "globals.h"
#include <fstream>
#include <iostream>
using json = nlohmann::json;

//std::unordered_map<int,Client> clients;//uid -> Client
std::unordered_map<std::string,int> name_to_uid;//用户名->uid
std::unordered_map<int,std::string> uid_to_name;// uid -> 用户名
std::set<std::string> usernames;//用户名
std::map<int, Room> rooms;
std::map<std::string, int> roomNameToId;
std::unordered_map<int, int> uid_to_fd;//uid -> fd
std::unordered_map<int,int> fd_to_uid;//fd -> uid
std::unordered_map<int, Connection> fd_to_connections; // fd -> Connection
std::unordered_map<int, Connection> uid_to_connections;// uid -> Connection
int nextRoomId = 1;
const int defaultRoomId = 0;
int client_uid = 0;
int client_count = 0;
int next_uid=1;
pthread_mutex_t global_mutex = PTHREAD_MUTEX_INITIALIZER;