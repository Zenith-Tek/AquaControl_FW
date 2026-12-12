alter table device_control add column if not exists sender_ota_request boolean default false;
alter table device_control add column if not exists sender_ota_bin_url text;
