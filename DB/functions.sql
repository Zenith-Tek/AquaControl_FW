-- RPC function for reporting device crashes
CREATE OR REPLACE FUNCTION public.report_crash(
  p_device_id text,
  p_firmware_version text,
  p_reboot_reason text,
  p_crashed_task text DEFAULT NULL,
  p_fault_pc text DEFAULT NULL,
  p_backtrace text DEFAULT NULL,
  p_uptime_before_crash bigint DEFAULT NULL
)
RETURNS void
LANGUAGE plpgsql
SECURITY DEFINER
AS $$
BEGIN
  INSERT INTO public.crash_logs (
    device_id,
    firmware_version,
    reboot_reason,
    crashed_task,
    fault_pc,
    backtrace,
    uptime_before_crash
  ) VALUES (
    p_device_id,
    p_firmware_version,
    p_reboot_reason,
    p_crashed_task,
    p_fault_pc,
    p_backtrace,
    p_uptime_before_crash
  );
END;
$$;

-- RPC function to auto-create device_control's single row (id=1) if it was
-- ever deleted. Runs as SECURITY DEFINER so it can look up the right
-- user_id from user_devices (by matching this receiver's own MAC against
-- user_devices.mac_id) despite user_devices' RLS policies restricting reads
-- to the authenticated owner -- the firmware only ever holds the anon key.
-- on conflict do nothing makes this a no-op if the row already exists.
CREATE OR REPLACE FUNCTION public.ensure_device_control_row(
  p_device_mac text
)
RETURNS void
LANGUAGE plpgsql
SECURITY DEFINER
AS $$
BEGIN
  INSERT INTO public.device_control (id, user_id, device_id)
  SELECT 1, ud.user_id, p_device_mac
  FROM public.user_devices ud
  WHERE ud.mac_id = p_device_mac
  LIMIT 1
  ON CONFLICT (id) DO NOTHING;
END;
$$;

-- RPC function for reporting OTA progress/failures
CREATE OR REPLACE FUNCTION public.report_ota_status(
  p_device_id text,
  p_from_version text DEFAULT NULL,
  p_to_version text DEFAULT NULL,
  p_phase text DEFAULT NULL,
  p_error text DEFAULT NULL,
  p_attempt integer DEFAULT NULL
)
RETURNS void
LANGUAGE plpgsql
SECURITY DEFINER
AS $$
BEGIN
  INSERT INTO public.ota_status (
    device_id,
    from_version,
    to_version,
    phase,
    error,
    attempt
  ) VALUES (
    p_device_id,
    p_from_version,
    p_to_version,
    p_phase,
    p_error,
    p_attempt
  );
END;
$$;
