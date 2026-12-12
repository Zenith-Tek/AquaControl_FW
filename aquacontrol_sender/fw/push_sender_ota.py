import os
import re
import shutil
import subprocess
import requests

# --- CONFIGURATION (same project as release_receiver.py) ---
SUPABASE_URL = "https://nkymflkrwqwjyleburxo.supabase.co"
SERVICE_ROLE_KEY = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6Im5reW1mbGtyd3F3anlsZWJ1cnhvIiwicm9sZSI6InNlcnZpY2Vfcm9sZSIsImlhdCI6MTc1MjY1NzI2NywiZXhwIjoyMDY4MjMzMjY3fQ.MUc0Tl53s_d6mbropIyrbW6LtA3Oy43Ozlh78k1tRZE"
SUPABASE_KEY = os.environ.get("SUPABASE_SERVICE_KEY", SERVICE_ROLE_KEY)

STORAGE_BUCKET = "firmware"
SOURCE_BIN = "build/lora_send.bin"
PROTOCOL_HEADER = os.path.join("main", "inc", "lora_protocol.h")


def push_sender_ota():
    print("--- AquaControl Sender LoRa OTA Push Tool ---")
    print("Pushes the sender's firmware to the receiver, which then relays it")
    print("to the sender over LoRa on its next wake cycle (no BLE needed).")

    major_str = input("New sender FW major version (blank = keep current): ").strip()
    minor_str = input("New sender FW minor version (e.g. 3): ").strip()

    if minor_str:
        with open(PROTOCOL_HEADER, "r") as f:
            content = f.read()
        if major_str:
            content = re.sub(r'#define SENDER_FW_VERSION_MAJOR \d+',
                              f'#define SENDER_FW_VERSION_MAJOR {major_str}', content)
        content = re.sub(r'#define SENDER_FW_VERSION_MINOR \d+',
                          f'#define SENDER_FW_VERSION_MINOR {minor_str}', content)
        with open(PROTOCOL_HEADER, "w") as f:
            f.write(content)
        print(f"Updated {PROTOCOL_HEADER} -> SENDER_FW_VERSION {major_str or '(unchanged)'}.{minor_str}")

    print("Building fresh sender firmware with idf.py build...")
    ret = subprocess.run(["idf.py", "build"], shell=True)
    if ret.returncode != 0:
        print("Error: 'idf.py build' failed! Please fix build errors before pushing.")
        return

    if not os.path.exists(SOURCE_BIN):
        print(f"Error: {SOURCE_BIN} not found after build!")
        return

    if not os.path.exists("releases"):
        os.makedirs("releases")
    import time
    stamp = time.strftime("%Y%m%d_%H%M%S")
    new_filename = f"lora_sender_{stamp}.bin"
    release_path = os.path.join("releases", new_filename)
    shutil.copy(SOURCE_BIN, release_path)
    print(f"Created local copy: {release_path}")

    upload_url = f"{SUPABASE_URL}/storage/v1/object/{STORAGE_BUCKET}/{new_filename}"
    headers = {
        "apikey": SUPABASE_KEY,
        "Authorization": f"Bearer {SUPABASE_KEY}",
        "Content-Type": "application/octet-stream",
        "x-upsert": "true",
    }
    with open(release_path, "rb") as f:
        file_data = f.read()
    print(f"  File size: {len(file_data)} bytes")

    print(f"Uploading {new_filename} to Supabase Storage...")
    response = requests.post(upload_url, headers=headers, data=file_data, timeout=(30, 300))
    if response.status_code != 200:
        print(f"Upload failed ({response.status_code}): {response.text}")
        return
    print("Upload successful!")

    public_url = f"{SUPABASE_URL}/storage/v1/object/public/{STORAGE_BUCKET}/{new_filename}"

    print("Setting sender_ota_bin_url / sender_ota_request in device_control...")
    db_url = f"{SUPABASE_URL}/rest/v1/device_control?id=eq.1"
    db_headers = {
        "apikey": SUPABASE_KEY,
        "Authorization": f"Bearer {SUPABASE_KEY}",
        "Content-Type": "application/json",
        "Prefer": "return=minimal",
    }
    payload = {"sender_ota_bin_url": public_url, "sender_ota_request": True}
    db_response = requests.patch(db_url, headers=db_headers, json=payload)

    if db_response.status_code in (200, 204):
        print("--------------------------------------------------")
        print("SENDER LORA OTA PUSH ARMED!")
        print(f"URL: {public_url}")
        print("The receiver will tell the sender to stay awake on its next")
        print("telemetry cycle and push this binary over LoRa.")
        print("--------------------------------------------------")
    else:
        print(f"Database update failed! {db_response.status_code}: {db_response.text}")


if __name__ == "__main__":
    push_sender_ota()
