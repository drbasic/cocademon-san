import argparse
import asyncio
import math
import struct
from string import hexdigits

from bleak import BleakClient, BleakScanner


COMMAND_UUID = "be235a81-9a8d-4af3-b38a-6458817f0002"
POINT_MAP_UUID = "be235a81-9a8d-4af3-b38a-6458817f0003"
MICROPHONE_UUID = "be235a81-9a8d-4af3-b38a-6458817f0004"
SENSITIVITY_UUID = "be235a81-9a8d-4af3-b38a-6458817f0005"
VOICE_UUID = "be235a81-9a8d-4af3-b38a-6458817f0006"
FRAME_STATS_UUID = "be235a81-9a8d-4af3-b38a-6458817f0021"
LOG_HISTORY_UUID = "be235a81-9a8d-4af3-b38a-6458817f0041"
SENSITIVITY_STEPS = {"mic-up": b"+", "mic-down": b"-"}


def dbfs(level):
    return f"{20 * math.log10(max(1, level) / 65535):.1f} dBFS"


async def send(payload: bytes | None, description: str) -> None:
    device = await BleakScanner.find_device_by_name("Cocademon-BLE", timeout=10)
    if device is None:
        raise SystemExit("Cocademon-BLE не найден")

    async with BleakClient(device, timeout=15) as client:
        if description == "logs":
            if client.services.get_characteristic(LOG_HISTORY_UUID) is None:
                raise SystemExit("Журнал BLE недоступен в списке характеристик платы")
            data = await client.read_gatt_char(LOG_HISTORY_UUID)
            print(data.decode("utf-8", errors="replace").rstrip(" \n") or "Журнал пуст")
            return
        if description == "fps":
            first = await client.read_gatt_char(FRAME_STATS_UUID)
            await asyncio.sleep(3)
            last = await client.read_gatt_char(FRAME_STATS_UUID)
            if len(first) != len(last) or len(last) not in (20, 32):
                raise SystemExit("Неизвестный формат счётчиков кадров")
            packet = struct.Struct("<" + "I" * (len(last) // 4))
            elapsed_us, frames, overlapped, preparation_us, transmit_us, *render = (
                (end - start) % (1 << 32) for start, end in zip(packet.unpack(first), packet.unpack(last))
            )
            print(f"{frames * 1_000_000 / elapsed_us:.1f} кадр/с, "
                  f"подготовка началась во время вывода предыдущего кадра: {overlapped} из {frames}")
            if frames:
                print(f"Среднее время кадра: подготовка {preparation_us / frames / 1000:.2f} мс, "
                      f"вывод {transmit_us / frames / 1000:.2f} мс")
            if render and render[0]:
                samples, render_us, overlap = render
                print(f"Отрисовка состояния эффекта: {render_us / samples / 1000:.2f} мс, "
                      f"началась во время вывода для {overlap} из {samples} состояний")
            return
        if description == "sensitivity" or description in SENSITIVITY_STEPS:
            if payload is not None:
                await client.write_gatt_char(COMMAND_UUID, payload, response=True)
                await asyncio.sleep(.12)
            level, levels = await client.read_gatt_char(SENSITIVITY_UUID)
            print(f"Чувствительность микрофона: {level}/{levels}")
            return
        if description == "mic":
            data = await client.read_gatt_char(MICROPHONE_UUID)
            rms, background, threshold, calibrating, count = struct.unpack("<HHHBB", data)

            print(f"INMP441: {dbfs(rms)}, оценка фона {dbfs(background)}, порог {dbfs(threshold)}")
            print(f"Замер фона: {'идёт' if calibrating else 'завершён'}. Импульсы: {count} (по модулю 256).")
            return
        if description == "mic-voice":
            data = await client.read_gatt_char(VOICE_UUID)
            if len(data) == 6:
                rms, threshold, level, count = struct.unpack("<HHBB", data)
                print(f"Голосовая полоса: {dbfs(rms)}, порог {dbfs(threshold)}, активность {level}/255")
            else:
                raw, edge, gate, peak, level, count = struct.unpack("<HHHBBB", data)
                print(f"RAW {raw}, EDGE {edge}/{gate}, пик спектра {peak}/255, активность {level}/255")
            print(f"Голосовые акценты: {count} (по модулю 256).")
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
    commands.add_parser("t", help="Запустить эффект «Световой ткацкий станок»")
    commands.add_parser("z", help="Запустить эффект «Прожектор»")
    commands.add_parser("n", help="Запустить эффект «Созвездия»")
    commands.add_parser("j", help="Запустить эффект «Спектральный компас»")
    commands.add_parser("i", help="Запустить эффект «Световой отпечаток»")
    commands.add_parser("y", help="Запустить эффект «Маятник»")
    commands.add_parser("q", help="Запустить эффект «Экватор»")
    commands.add_parser("S", help="Запустить эффект «Спектральные кольца»")
    commands.add_parser("H", help="Запустить эффект «Сечение сферы»")
    commands.add_parser("L", help="Запустить эффект «Молния изнутри»")
    commands.add_parser("B", help="Запустить эффект «Встречные волны»")
    commands.add_parser("P", help="Запустить эффект «Звуковой карандаш»")
    commands.add_parser("W", help="Запустить эффект «Перелив через экватор»")
    commands.add_parser("D", help="Запустить эффект «Тень от вспышки»")
    commands.add_parser("R", help="Запустить эффект «Двойная спираль»")
    commands.add_parser("V", help="Запустить эффект «Цветовой камертон»")
    commands.add_parser("k", help="Перезапустить оценку фонового шума")
    commands.add_parser("mic", help="Прочитать уровень INMP441 и порог хлопка")
    commands.add_parser("mic-voice", help="Прочитать уровень, порог и счётчик голосовой активности")
    commands.add_parser("mic-up", help="Увеличить чувствительность на одну ступень")
    commands.add_parser("mic-down", help="Уменьшить чувствительность на одну ступень")
    commands.add_parser("sensitivity", help="Прочитать текущую ступень чувствительности")
    commands.add_parser("points", help="Считать адреса всех точек ручного режима")
    commands.add_parser("fps", help="Измерить частоту завершённых кадров эффекта за три секунды")
    commands.add_parser("logs", help="Прочитать последние записи журнала платы")
    led = commands.add_parser("led", help="Задать цвет одного светодиода")
    led.add_argument("ring", type=int, choices=(1, 2, 3))
    led.add_argument("pixel", type=int, metavar="LED")
    led.add_argument("color", type=rgb, metavar="RRGGBB")
    args = parser.parse_args()
    if args.command in ("points", "mic", "mic-voice", "sensitivity", "fps", "logs"):
        payload = None
        description = args.command
    elif args.command in SENSITIVITY_STEPS:
        payload = SENSITIVITY_STEPS[args.command]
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
