-- 一键重建整个 chatroom 库（测试环境用：会清掉所有用户和房间数据）
-- 用法：mysql --default-character-set=utf8mb4 -u chatuser -p < init_db.sql   （密码交互输入，不写进仓库）
-- （--default-character-set 必须带：seed 行的"大厅"要与内存 lobby 名逐字节一致）
--
-- 大厅占掉 rooms 自增的第一格：服务端 defaultRoomId=1，
-- 若不 seed，首个建房会从自增拿到 id=1，在内存 map 里顶掉大厅。
-- seed 后自增计数器自然跳到 2，重建库不需要任何手工设置。

DROP DATABASE IF EXISTS chatroom;
CREATE DATABASE chatroom DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_ai_ci;
USE chatroom;

CREATE TABLE users (
    uid INT NOT NULL AUTO_INCREMENT,
    name VARCHAR(64) NOT NULL,
    password VARCHAR(255) NOT NULL,
    current_room_id INT DEFAULT -1,
    PRIMARY KEY (uid),
    UNIQUE KEY name (name)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;

CREATE TABLE rooms (
    id INT NOT NULL AUTO_INCREMENT,
    name VARCHAR(64) NOT NULL,
    owner_uid INT NOT NULL,
    locked TINYINT NOT NULL DEFAULT 0,
    password VARCHAR(64) DEFAULT NULL,
    topic VARCHAR(255) NOT NULL DEFAULT '',
    PRIMARY KEY (id),
    UNIQUE KEY uk_room_name (name)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;

CREATE TABLE room_members (
    room_id INT NOT NULL,
    user_id INT NOT NULL,
    PRIMARY KEY (room_id, user_id),
    KEY idx_member_uid (user_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;

CREATE TABLE room_admins (
    room_id INT NOT NULL,
    user_id INT NOT NULL,
    PRIMARY KEY (room_id, user_id),
    KEY idx_admin_uid (user_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;

-- 大厅 seed 行：owner_uid=-1 与内存 init_default_room 一致
INSERT INTO rooms (id, name, owner_uid, locked, password, topic)
VALUES (1, '大厅', -1, 0, NULL, '欢迎来到聊天室大厅！');
