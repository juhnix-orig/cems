-- Execute as a database administrator, not as the logging account.
-- Change the database/table names here if you changed the config.
CREATE DATABASE IF NOT EXISTS `ems`;
USE `ems`;

-- Daily slot = local calendar date, sampled_utc = actual capture time (UTC).
CREATE TABLE IF NOT EXISTS `ems_daily` (
    `slot` DATE NOT NULL,
    `sampled_utc` DATETIME NOT NULL,
    `opTime` BIGINT NOT NULL COMMENT 'Total burner operating minutes',
    `starts` BIGINT NOT NULL COMMENT 'Total burner starts',
    PRIMARY KEY (`slot`)
) ENGINE=InnoDB;

-- Optional table for the example interval job:
CREATE TABLE IF NOT EXISTS `ems_temperatures` (
    `slot` DATETIME NOT NULL COMMENT 'Start of UTC interval',
    `sampled_utc` DATETIME NOT NULL,
    `outside` DECIMAL(9,1) NOT NULL,
    `boiler` DECIMAL(9,1) NOT NULL,
    `water` DECIMAL(9,1) NOT NULL,
    `power` INT NOT NULL,
    PRIMARY KEY (`slot`)
) ENGINE=InnoDB;

-- Example only: replace PI_IP and STRONG_PASSWORD before running manually.
-- CREATE USER 'emslogger'@'PI_IP' IDENTIFIED BY 'STRONG_PASSWORD';
-- GRANT SELECT, INSERT ON ems.ems_daily TO 'emslogger'@'PI_IP';
-- GRANT SELECT, INSERT ON ems.ems_temperatures TO 'emslogger'@'PI_IP';
-- When TLS is configured, consider REQUIRE SSL on the server account.

-- Optional new column for field=opTime,opHours,hours:2:
-- ALTER TABLE `ems_daily` ADD COLUMN `opHours` DECIMAL(15,2) NULL;
