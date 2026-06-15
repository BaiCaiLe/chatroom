#include "globals.h"

Client clients[MAX_CLIENTS];
int client_count = 0;
std::set<std::string> usernames;
std::map<int, Room> rooms;
std::map<std::string, int> roomNameToId;
int nextRoomId = 1;
const int defaultRoomId = 0;