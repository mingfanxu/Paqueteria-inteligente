-- 适配 SQLite 的语法
DROP TABLE IF EXISTS records;

CREATE TABLE records (
  id INTEGER PRIMARY KEY AUTOINCREMENT,  
  event_type TEXT NOT NULL,              
  timestamp DATETIME NOT NULL,
  image_path TEXT NOT NULL               
);