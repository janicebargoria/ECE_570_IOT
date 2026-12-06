-- SMART PET FEEDING AND HEALTH MONITORING
-- ECE 570 Internet of Things
-- Database schema (MySQL/MariaDB)
--
-- This schema is for reproducing the project in a NEW database.
-- For an existing Hostinger FeedingEvents table, do NOT drop or replace it.
-- Select the target database in phpMyAdmin before running the CREATE command.
--
-- The website's PHP API writes the timestamp using
-- America/Los_Angeles (PST/PDT). DATETIME stores that literal value.
-- The ESP8266 sends only duration_s, ATE_g, and code in its JSON body.
-- A unique event_key is sent in a separate request header to prevent
-- duplicate rows on a retry.

CREATE TABLE IF NOT EXISTS `FeedingEvents` (
    `event_id` BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
    `timestamp` DATETIME NOT NULL,
    `duration_s` INT NOT NULL,
    `ATE_g` DECIMAL(10,2) NOT NULL,
    `code` TINYINT NOT NULL,
    `event_key` VARCHAR(64) DEFAULT NULL,
    PRIMARY KEY (`event_id`),
    UNIQUE KEY `unique_event_key` (`event_key`),
    INDEX `idx_feeding_time` (`timestamp`, `code`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- Verify the table schema after creation:
-- DESCRIBE FeedingEvents;

-- View recent feeding events:
-- SELECT event_id, `timestamp`, duration_s, ATE_g, code, event_key
-- FROM FeedingEvents ORDER BY event_id DESC LIMIT 20;

-- View only ATE records (not REFILL):
-- SELECT event_id, `timestamp`, duration_s, ATE_g,
--        ROUND(ATE_g / NULLIF(duration_s, 0), 4) AS speed_g_per_second
-- FROM FeedingEvents
-- WHERE code = 1 AND duration_s > 0 AND ATE_g > 0
-- ORDER BY `timestamp` DESC;
