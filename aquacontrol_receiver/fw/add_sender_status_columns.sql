alter table device_control add column if not exists sender_battery_percent smallint;
alter table device_control add column if not exists sender_battery_voltage real;
alter table device_control add column if not exists sender_solar_voltage real;
alter table device_control add column if not exists sender_last_seen bigint;
alter table device_control add column if not exists sender_next_wake_sec integer;
alter table device_control add column if not exists sender_wake_reason text;
