DELETE FROM room_admins WHERE room_id IN (SELECT id FROM rooms WHERE name LIKE 'smrm%' OR name='smoketestrm' OR name='ownercheck');
DELETE FROM room_members WHERE room_id IN (SELECT id FROM rooms WHERE name LIKE 'smrm%' OR name='smoketestrm' OR name='ownercheck');
DELETE FROM rooms WHERE name LIKE 'smrm%' OR name='smoketestrm' OR name='ownercheck';
UPDATE users SET current_room_id=0 WHERE name IN ('roomaaaa','roombbbb','roomcccc','smokeaaa','smokebbb','owchecka','owcheckb');
