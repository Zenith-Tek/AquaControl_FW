#!/usr/bin/env python3
"""
AquaControl Sender BLE OTA Flasher
Scans for AC_SND_XXXX BLE devices and flashes binary firmware over NimBLE GATT.
"""

import sys
import asyncio
import argparse

try:
    from bleak import BleakScanner, BleakClient
except ImportError:
    print("Error: 'bleak' library is not installed. Install it via: pip install bleak")
    sys.exit(1)

SERVICE_UUID  = "ad751a20-2e24-4b7c-9f6f-e62d38b2e050"
CONTROL_UUID  = "ad751a21-2e24-4b7c-9f6f-e62d38b2e050"
DATA_UUID     = "ad751a22-2e24-4b7c-9f6f-e62d38b2e050"

CMD_START  = bytes([0x01])
CMD_COMMIT = bytes([0x02])
CMD_ABORT  = bytes([0x03])

async def main():
    parser = argparse.ArgumentParser(description="AquaControl Sender BLE OTA Flasher")
    parser.add_argument("--bin", required=True, help="Path to firmware binary file (.bin)")
    parser.add_argument("--name", default="AC_SND", help="BLE device name prefix (default: AC_SND)")
    parser.add_argument("--chunk-size", type=int, default=240, help="BLE chunk size in bytes (default: 240)")
    parser.add_argument("--delay", type=float, default=0.015, help="Delay between chunks in seconds (default: 0.015)")
    args = parser.parse_args()

    print(f"Scanning for BLE device starting with '{args.name}'...")
    device = await BleakScanner.find_device_by_filter(
        lambda d, ad: d.name and d.name.startswith(args.name),
        timeout=15.0
    )

    if not device:
        print(f"[-] Could not find device matching name prefix '{args.name}'. Make sure BLE OTA mode is active!")
        sys.exit(1)

    print(f"[+] Found Sender BLE Device: {device.name} ({device.address})")

    with open(args.bin, "rb") as f:
        firmware_data = f.read()

    total_len = len(firmware_data)
    print(f"[+] Read firmware binary: {total_len} bytes")

    async with BleakClient(device) as client:
        print("[+] Connected to Sender over BLE.")

        print("[+] Sending START command...")
        await client.write_gatt_char(CONTROL_UUID, CMD_START, response=True)
        await asyncio.sleep(0.5)

        print("[+] Transferring binary payload...")
        offset = 0
        while offset < total_len:
            chunk = firmware_data[offset:offset + args.chunk_size]
            
            # Send chunk with retry logic for BlueZ D-Bus pacing
            for attempt in range(5):
                try:
                    await client.write_gatt_char(DATA_UUID, chunk, response=False)
                    break
                except Exception as e:
                    if attempt == 4:
                        print(f"\n[-] Failed writing chunk at offset {offset}: {e}")
                        raise e
                    await asyncio.sleep(0.05 * (attempt + 1))
            
            offset += len(chunk)
            if args.delay > 0:
                await asyncio.sleep(args.delay)

            progress = (offset / total_len) * 100
            print(f"\rProgress: {progress:5.1f}% [{offset}/{total_len} bytes]", end="", flush=True)

        print("\n[+] Transfer complete. Sending COMMIT command...")
        await client.write_gatt_char(CONTROL_UUID, CMD_COMMIT, response=True)
        print("[+] Firmware flashed successfully! Sender will now reboot into new firmware.")

if __name__ == "__main__":
    asyncio.run(main())
