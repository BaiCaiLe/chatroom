DELETE FROM room_admins WHERE room_id IN (SELECT id FROM rooms WHERE name LIKE 'smrm%' OR name='smoketestrm');
DELETE FROM room_members WHERE room_id IN (SELECT id FROM rooms WHERE name LIKE 'smrm%' OR name='smoketestrm');
DELETE FROM rooms WHERE name LIKE 'smrm%' OR name='smoketestrm';
UPDATE users SET current_room_id=0 WHERE name IN ('roomaaaa','roombbbb','roomcccc','smokeaaa','smokebbb');
