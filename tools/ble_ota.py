import argparse
import asyncio
import hashlib
import hmac
import os
import re
import secrets
from pathlib import Path

from bleak import BleakClient, BleakScanner
from bleak.exc import BleakError
from cryptography.hazmat.primitives.ciphers.aead import AESGCM


DEVICE_NAME = "Cocademon-BLE"
FIRMWARE_UUID = "be235a81-9a8d-4af3-b38a-6458817f0102"
KEY_PATH = Path(__file__).resolve().parents[1] / "src" / "ble_ota_key.local.h"
AUTH_LABEL = b"Cocademon BLE OTA begin 1"
IMAGE_LABEL = b"Cocademon BLE OTA image 1"
CHUNK_SIZE = 480


def create_key() -> None:
    try:
        descriptor = os.open(KEY_PATH, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
    except FileExistsError:
        print("Ключ BLE OTA уже существует")
        return
    with os.fdopen(descriptor, "w", encoding="ascii") as handle:
        handle.write(f'#pragma once\n\n#define BLE_OTA_KEY_HEX "{secrets.token_hex(32)}"\n')
    print(f"Ключ BLE OTA создан в {KEY_PATH}")


def load_key() -> bytes:
    if not KEY_PATH.exists():
        raise SystemExit("Создайте ключ командой python tools/ble_ota.py --init-key")
    match = re.search(r'^#define BLE_OTA_KEY_HEX "([0-9a-f]{64})"$', KEY_PATH.read_text(), re.MULTILINE)
    if match is None:
        raise SystemExit("Неверный формат локального ключа BLE OTA")
    return bytes.fromhex(match[1])


async def status(client: BleakClient) -> tuple[int, bool, bytes]:
    reply = bytes(await client.read_gatt_char(FIRMWARE_UUID))
    if len(reply) != 18 or reply[0] != 1:
        raise ValueError("Плата использует несовместимый протокол BLE OTA")
    return int.from_bytes(reply[1:5], "little"), bool(reply[5]), reply[6:]


async def write(client: BleakClient, packet: bytes) -> None:
    await asyncio.wait_for(client.write_gatt_char(FIRMWARE_UUID, packet, response=True), timeout=20)


async def verify_reboot(address: str, previous_slot: int) -> int:
    loop = asyncio.get_running_loop()
    deadline = loop.time() + 45
    while loop.time() < deadline:
        try:
            device = await BleakScanner.find_device_by_address(address, timeout=5)
            if device is not None:
                async with BleakClient(device, timeout=8) as client:
                    slot, confirmed, _ = await status(client)
                    if slot != previous_slot and confirmed:
                        return slot
        except (BleakError, TimeoutError):
            pass
        await asyncio.sleep(1)
    raise RuntimeError("Плата не подтвердила запуск нового OTA-раздела")


async def upload(image: bytes, key: bytes, address: str | None) -> None:
    if address:
        device = await BleakScanner.find_device_by_address(address, timeout=10)
    else:
        device = await BleakScanner.find_device_by_name(DEVICE_NAME, timeout=10)
    if device is None:
        raise RuntimeError(f"{address or DEVICE_NAME} не найден")

    async with BleakClient(device, timeout=15) as client:
        if client.services.get_characteristic(FIRMWARE_UUID) is None:
            raise RuntimeError("Нужна начальная прошивка с поддержкой BLE OTA через USB")
        old_slot, _, challenge = await status(client)
        nonce = secrets.token_bytes(12)
        begin = b"\x01" + len(image).to_bytes(3, "little") + nonce
        aad = challenge + begin
        begin_tag = hmac.digest(key, AUTH_LABEL + aad, hashlib.sha256)[:16]
        image_key = hmac.digest(key, IMAGE_LABEL + aad, hashlib.sha256)
        sealed = AESGCM(image_key).encrypt(nonce, image, aad)

        await write(client, begin + begin_tag)
        print(f"Передача {len(image):,} байт. Текущий раздел 0x{old_slot:x}", flush=True)
        reported = 0
        try:
            for offset in range(0, len(image), CHUNK_SIZE):
                end = min(offset + CHUNK_SIZE, len(image))
                packet = b"\x02" + offset.to_bytes(3, "little") + sealed[offset:end]
                await write(client, packet)
                percent = 100 * end // len(image)
                if percent // 10 > reported:
                    print(f"Передано {percent}%", flush=True)
                    reported = percent // 10
            await write(client, b"\x03" + sealed[-16:])
        except (BleakError, TimeoutError):
            if client.is_connected:
                try:
                    await write(client, b"\x04")
                except (BleakError, TimeoutError):
                    pass
            raise

    print("Образ проверен, жду перезапуска", flush=True)
    slot = await verify_reboot(device.address, old_slot)
    print(f"Плата запустилась с нового раздела 0x{slot:x} и подтвердила его", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(description="Загрузить firmware.bin по Bluetooth LE")
    parser.add_argument("image", type=Path, nargs="?")
    parser.add_argument("--address", help="Адрес платы, если рядом несколько устройств Cocademon")
    parser.add_argument("--init-key", action="store_true", help="Создать локальный ключ для начальной сборки")
    args = parser.parse_args()
    if args.init_key:
        if args.image or args.address:
            parser.error("--init-key используется без файла и адреса")
        create_key()
        return
    if args.image is None:
        parser.error("укажите путь к firmware.bin")
    try:
        image = args.image.read_bytes()
        if not image or image[0] != 0xE9 or len(image) >= 1 << 24:
            raise ValueError("Ожидается бинарный образ приложения ESP32 из PlatformIO")
        asyncio.run(upload(image, load_key(), args.address))
    except (BleakError, OSError, RuntimeError, TimeoutError, ValueError) as error:
        raise SystemExit(str(error)) from error


if __name__ == "__main__":
    main()
