-- 查询每日敲击总数（命中紧凑预聚合表 daily_key）
SELECT day, SUM(count) AS total
FROM daily_key
GROUP BY day
ORDER BY day DESC;

-- 查询每小时热力分布（命中紧凑预聚合表 daily_hour）
SELECT hour, SUM(count) AS total
FROM daily_hour
GROUP BY hour
ORDER BY hour;

-- 查询某日每小时分布（例如 20261212）
SELECT hour, count AS total
FROM daily_hour
WHERE day = 20261212
ORDER BY hour;

-- 查询最常按的虚拟键码（Top 20）
SELECT vk, SUM(count) AS total
FROM daily_key
GROUP BY vk
ORDER BY total DESC
LIMIT 20;

-- 查询高频快捷键组合（mods 位掩码: 1=Ctrl, 2=Shift, 4=Alt, 8=Win）
SELECT mods, vk, SUM(count) AS total
FROM daily_combo
GROUP BY mods, vk
ORDER BY total DESC
LIMIT 20;

-- 查询单日每 5 分钟输入速度曲线
SELECT (minute / 5) * 5 AS bucket_minute, SUM(count) AS total
FROM daily_minute
WHERE day = 20261212
GROUP BY bucket_minute
ORDER BY bucket_minute;

-- 查询最近的原始按键流水（按毫秒时间戳转换本地时间）
SELECT datetime(ts_ms / 1000, 'unixepoch', 'localtime') AS local_time,
       day,
       vk
FROM events
ORDER BY id DESC
LIMIT 50;
