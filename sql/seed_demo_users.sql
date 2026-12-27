-- Demo accounts (idempotent). Password digest = SHA256(salt || password).
-- alice42484/123456  bob42484/123456  ceshi123/ceshi123
USE ccp;

INSERT IGNORE INTO v2_user(user_id,account,nickname,pwd_salt,pwd_digest,status,last_login_ms,created_ms) VALUES(10001,'alice42484','爱丽丝',UNHEX('d70b351216dec1ca8a3ac2b66bcd172d'),UNHEX('c60173b2fe23e220b5551233fd2b36843139a05d51f74fdf958ab6ca15ecfd6f'),0,0,1700000000000);
INSERT IGNORE INTO v2_user(user_id,account,nickname,pwd_salt,pwd_digest,status,last_login_ms,created_ms) VALUES(10002,'bob42484','鲍勃',UNHEX('e7a3bfa0ebb0e69c4186585f74e3cb5e'),UNHEX('631eb89d4088c2dd3993da39076f9cc82f502a544545ee1b82ed7d415592a150'),0,0,1700000000000);
INSERT IGNORE INTO v2_user(user_id,account,nickname,pwd_salt,pwd_digest,status,last_login_ms,created_ms) VALUES(10003,'ceshi123','ceshi',UNHEX('4e83f9668570eef69c37560273f7880e'),UNHEX('f39c0c3e7bb4423cde32f3d25990dac8e20bcc6ad92475133488ca926474bcd9'),0,0,1700000000000);

-- alice <-> bob are friends so a two-window chat works right after login.
INSERT IGNORE INTO v2_friend(user_id,peer_id,alias,created_ms) VALUES(10001,10002,NULL,1700000000000);
INSERT IGNORE INTO v2_friend(user_id,peer_id,alias,created_ms) VALUES(10002,10001,NULL,1700000000000);

-- 入群邀请要求「被邀请人是群主的好友」，所以 ceshi123 也要在 alice 的好友里，
-- 否则 0x0407 只会回 RC_NOT_FRIEND，邀请链路没法验证。
INSERT IGNORE INTO v2_friend(user_id,peer_id,alias,created_ms) VALUES(10001,10003,NULL,1700000000000);
INSERT IGNORE INTO v2_friend(user_id,peer_id,alias,created_ms) VALUES(10003,10001,NULL,1700000000000);
