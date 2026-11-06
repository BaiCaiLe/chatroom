#ifndef ROOM_MANAGER_H
#define ROOM_MANAGER_H

#include "common.h"
#include "json.hpp"
#include <string>

void init_default_room();

int create_room(const std::string& name, int owner_uid);

bool revive_room_from_db(int room_id);

// client_idx 参数实际为 UID，不是连接索引。
// join_room 返回 JoinRoomResult，不是 bool。
JoinRoomResult join_room(int client_idx, const std::string& room_name,const std::string&password="");

void leave_room_initiative(int client_idx);
void leave_room_passive(int client_idx);

// 转让房主、解散房间的权限校验由调用方完成。
bool transfer_owner(int room_id, int new_owner_uid);
bool dissolve_room(int room_id);

// exclude_uid 排除的是 UID，不是 fd。
void broadcast_to_room(int room_id, const std::string& msg, int exclude_uid);

nlohmann::json get_room_member_list(int room_id);

nlohmann::json get_all_rooms_list();
bool is_room_owner(int roomId,int client_uid);
bool is_room_admin(int roomId,int client_uid);

bool is_room_member(int roomId,int client_uid);
void save_rooms();
void load_rooms();
#endif