import argparse
import asyncio
import math
import struct
from string import hexdigits

from bleak import BleakClient, BleakScanner


COMMAND_UUID = "be235a81-9a8d-4af3-b38a-6458817f0002"
POINT_MAP_UUID = "be235a81-9a8d-4af3-b38a-6458817f0003"
MICROPHONE_UUID = "be235a81-9a8d-4af3-b38a-6458817f0004"


async def send(payload: bytes | None, description: str) -> None:
    device = await BleakScanner.find_device_by_name("Cocademon-BLE", timeout=10)
    if device is None:
        raise SystemExit("Cocademon-BLE не найден")

    async with BleakClient(device, timeout=15) as client:
        if description == "mic":
            data = await client.read_gatt_char(MICROPHONE_UUID)
            rms, background, threshold, calibrating, count = struct.unpack("<HHHBB", data)

            def dbfs(level):
                return f"{20 * math.log10(max(1, level) / 65535):.1f} dBFS"

            print(f"INMP441: {dbfs(rms)}, оценка фона {dbfs(background)}, порог {dbfs(threshold)}")
            print(f"Замер фона: {'идёт' if calibrating else 'завершён'}. Импульсы: {count} (по модулю 256).")
            return
        if payload is None:
            points = await client.read_gatt_char(POINT_MAP_UUID)
            if len(points) != 75:
                raise SystemExit(f"Получена карта неверной длины: {len(points)} байт")
            for ring in range(3):
                active = []
                for led in range(200):
                    byte, bit = divmod(ring * 200 + led, 8)
                    if points[byte] & (1 << bit):
                        active.append(str(led))
                print(f"Лента {ring + 1}: {', '.join(active) or '—'}")
            return
        await client.write_gatt_char(COMMAND_UUID, payload, response=True)
    print(f"Команда {description!r} доставлена по BLE")


def rgb(value: str) -> bytes:
    value = value.removeprefix("#")
    if len(value) != 6 or any(digit not in hexdigits for digit in value):
        raise argparse.ArgumentTypeError("Цвет должен быть в формате RRGGBB")
    return bytes.fromhex(value)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Отправить команду на Cocademon по BLE")
    commands = parser.add_subparsers(dest="command", required=True)
    for command in ("c", "w", "v", "h", "m", "f", "o", "p", "x", "?"):
        commands.add_parser(command)
    commands.add_parser("b", help="Показать 10 белых импульсов по 200 мс с нарастающей яркостью до 15%%")
    commands.add_parser("a", help="Запустить эффект «Аврора»")
    commands.add_parser("r", help="Запустить эффект «Наклонный обруч»")
    commands.add_parser("e", help="Запустить эффект «Эхо по стыкам»")
    commands.add_parser("g", help="Запустить эффект «Гранёная сфера»")
    commands.add_parser("d", help="Запустить эффект «Два магнитных полюса»")
    commands.add_parser("u", help="Запустить эффект «Выдох сферы»")
    commands.add_parser("s", help="Запустить эффект «Падающие искры»")
    commands.add_parser("k", help="Перезапустить оценку фонового шума")
    commands.add_parser("mic", help="Прочитать уровень INMP441 и порог хлопка")
    commands.add_parser("points", help="Считать адреса всех точек ручного режима")
    led = commands.add_parser("led", help="Задать цвет одного светодиода")
    led.add_argument("ring", type=int, choices=(1, 2, 3))
    led.add_argument("pixel", type=int, metavar="LED")
    led.add_argument("color", type=rgb, metavar="RRGGBB")
    args = parser.parse_args()
    if args.command in ("points", "mic"):
        payload = None
        description = args.command
    elif args.command == "led":
        if not 0 <= args.pixel < 200:
            led.error("Номер светодиода должен быть от 0 до 199")
        payload = b"l" + bytes((args.ring, args.pixel)) + args.color
        description = f"led {args.ring} {args.pixel} {args.color.hex()}"
    else:
        payload = args.command.encode("ascii")
        description = args.command
    asyncio.run(send(payload, description))
