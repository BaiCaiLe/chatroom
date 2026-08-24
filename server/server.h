#include "common.h"
#include "globals.h"
#include "client_manager.h"
#include "room_manager.h"
#include "command_handler.h"
#include "net_send.h"
#include <sys/epoll.h>
#include <arpa/inet.h>
#include "json.hpp"
#include <iostream>
#include <signal.h>
#include <fcntl.h>
#include <vector>
#include <ctime>
#include <unistd.h>
#include <errno.h>
#include "database_manager.h"
#include "threadpool.h"
#include "serialized_executor.h"
void handle_error(int val, const char *msg) ;

void signal_handler(int sig);

void set_nonblocking(int fd) ;

void cleanup_connection(int fd) ;

void save_users();

void push_to_close_queue(int fd);
