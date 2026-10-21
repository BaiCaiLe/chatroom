DELETE FROM room_admins WHERE room_id IN (SELECT id FROM rooms WHERE name LIKE 'smrm%' OR name='smoketestrm' OR name='ownercheck' OR name='crashroom');
DELETE FROM room_members WHERE room_id IN (SELECT id FROM rooms WHERE name LIKE 'smrm%' OR name='smoketestrm' OR name='ownercheck' OR name='crashroom');
DELETE FROM rooms WHERE name LIKE 'smrm%' OR name='smoketestrm' OR name='ownercheck' OR name='crashroom';
UPDATE users SET current_room_id=1 WHERE name IN ('roomaaaa','roombbbb','roomcccc','smokeaaa','smokebbb','owchecka','owcheckb','crashuser');
