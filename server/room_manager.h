#ifndef ROOM_MANAGER_H
#define ROOM_MANAGER_H

#include "common.h"
#include "json.hpp"
#include <string>

// 初始化默认大厅
void init_default_room();

// 创建房间（返回房间ID，-1表示失败）
int create_room(const std::string& name, int owner_uid);

// 幂等复活：把休眠房间从数据库加载回内存（已在内存则直接返回 true，库里也没有返回 false）
bool revive_room_from_db(int room_id);

// 加入房间（通过房间名），返回 true 成功
JoinRoomResult join_room(int client_idx, const std::string& room_name,const std::string&password="");

//主动离开房间
void leave_room_initiative(int client_idx);
//被动离开房间（踢出）
void leave_room_passive(int client_idx);

// 转让房主：新房主接管，老房主降为普通成员（权限校验由 cmd_transfer 负责）
bool transfer_owner(int room_id, int new_owner_uid);
// 解散房间：在线成员全部回大厅，房间从内存与数据库移除（权限校验由 cmd_dissolve 负责）
bool dissolve_room(int room_id);

// 广播消息到房间（可排除某个fd）
void broadcast_to_room(int room_id, const std::string& msg, int exclude_uid);

// 获取房间成员列表（JSON：scope/online/all/owner，供 response 直接作为 data）
nlohmann::json get_room_member_list(int room_id);

// 获取所有房间列表（JSON：scope/rooms[{name,locked,online}]）
nlohmann::json get_all_rooms_list();
//判断是不是房主
bool is_room_owner(int roomId,int client_uid);
//判断是不是管理员
bool is_room_admin(int roomId,int client_uid);

//判断用户在不在房间里
bool is_room_member(int roomId,int client_uid);
// 房间持久化
//保存房间
void save_rooms();
//加载房间
void load_rooms();
#endif