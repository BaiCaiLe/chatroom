-- 补建缺失的房间相关表（库中此前只有 users 表）
-- 注意：id 一律 AUTO_INCREMENT，避免重蹈 users.uid 无自增的坑

CREATE TABLE IF NOT EXISTS rooms (
    id INT NOT NULL AUTO_INCREMENT,
    name VARCHAR(64) NOT NULL,
    owner_uid INT NOT NULL,
    locked TINYINT NOT NULL DEFAULT 0,
    password VARCHAR(64) DEFAULT NULL,
    topic VARCHAR(255) NOT NULL DEFAULT '',
    PRIMARY KEY (id),
    UNIQUE KEY uk_room_name (name)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS room_members (
    room_id INT NOT NULL,
    user_id INT NOT NULL,
    PRIMARY KEY (room_id, user_id),
    KEY idx_member_uid (user_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS room_admins (
    room_id INT NOT NULL,
    user_id INT NOT NULL,
    PRIMARY KEY (room_id, user_id),
    KEY idx_admin_uid (user_id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
