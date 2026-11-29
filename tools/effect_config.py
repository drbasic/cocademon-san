import argparse
import asyncio
import json
from pathlib import Path

from bleak import BleakClient, BleakScanner
from bleak.exc import BleakError


CONFIG_UUID = "be235a81-9a8d-4af3-b38a-6458817f0007"
DEFAULT_FILE = Path(__file__).resolve().parent.parent / "effects.json"
VERSION = 1
EFFECTS = "arofegdustznjiy"
PARAMETERS = {
    "idle_brightness": (0, 200),
    "sound_brightness": (0, 200),
    "idle_speed": (25, 200),
    "sound_speed": (25, 200),
    "accent": (0, 200),
    "red": (0, 200),
    "green": (0, 200),
    "blue": (0, 200),
}
RECORD_SIZE = 1 + len(PARAMETERS)


def validate_value(name, value):
    if name not in PARAMETERS:
        raise ValueError(f"Неизвестный параметр {name!r}")
    minimum, maximum = PARAMETERS[name]
    if type(value) is not int or not minimum <= value <= maximum:
        raise ValueError(f"{name}: ожидается целое число от {minimum} до {maximum}")


def encode(config):
    if not isinstance(config, dict) or set(config) != {"version", "effects"}:
        raise ValueError("В файле требуются поля version и effects")
    if type(config["version"]) is not int or config["version"] != VERSION:
        raise ValueError(f"Ожидается версия настроек {VERSION}")
    effects = config["effects"]
    if not isinstance(effects, dict) or set(effects) != set(EFFECTS):
        raise ValueError(f"В файле должны быть все эффекты: {', '.join(EFFECTS)}")

    data = bytearray([VERSION])
    for effect in EFFECTS:
        values = effects[effect]
        if not isinstance(values, dict) or set(values) != PARAMETERS.keys():
            raise ValueError(f"Эффект {effect}: требуются поля {', '.join(PARAMETERS)}")
        data.append(ord(effect))
        for name in PARAMETERS:
            validate_value(name, values[name])
            data.append(values[name])
    return bytes(data)


def decode(data):
    if len(data) != 1 + len(EFFECTS) * RECORD_SIZE or data[0] != VERSION:
        raise ValueError("Плата вернула настройки неизвестного формата")
    effects = {}
    for index, effect in enumerate(EFFECTS):
        offset = 1 + index * RECORD_SIZE
        if data[offset] != ord(effect):
            raise ValueError("Плата вернула неизвестный порядок эффектов")
        values = dict(zip(PARAMETERS, data[offset + 1:offset + RECORD_SIZE]))
        for name, value in values.items():
            validate_value(name, value)
        effects[effect] = values
    return {"version": VERSION, "effects": effects}


def parse_assignments(assignments):
    changes = {}
    for assignment in assignments:
        name, separator, value = assignment.partition("=")
        if not separator or name not in PARAMETERS or name in changes:
            raise ValueError(f"Укажите параметр один раз в формате имя=значение: {assignment!r}")
        try:
            value = int(value)
        except ValueError:
            raise ValueError(f"{name}: ожидается целое число") from None
        validate_value(name, value)
        changes[name] = value
    return changes


def encode_patch(effect, changes):
    mask = sum(1 << index for index, name in enumerate(PARAMETERS) if name in changes)
    return bytes([VERSION, ord(effect), mask, *(changes.get(name, 0) for name in PARAMETERS)])


async def transfer(address, payload=None):
    if address:
        device = await BleakScanner.find_device_by_address(address, timeout=10)
    else:
        device = await BleakScanner.find_device_by_name("Cocademon-BLE", timeout=10)
    if device is None:
        raise ValueError("Cocademon-BLE не найден")
    async with BleakClient(device, timeout=15) as client:
        if client.services.get_characteristic(CONFIG_UUID) is None:
            raise ValueError("Не удалось обнаружить сервис настроек эффектов")
        if payload is not None:
            await client.write_gatt_char(CONFIG_UUID, payload, response=True)
        return bytes(await client.read_gatt_char(CONFIG_UUID))


def main():
    parser = argparse.ArgumentParser(description="Прочитать или изменить настройки эффектов Cocademon по BLE")
    parser.add_argument("--address", help="Адрес платы, если рядом несколько Cocademon")
    commands = parser.add_subparsers(dest="command", required=True)
    apply = commands.add_parser("apply", help="Применить настройки из JSON")
    apply.add_argument("file", type=Path, nargs="?", default=DEFAULT_FILE)
    read = commands.add_parser("read", help="Считать текущие настройки в JSON")
    read.add_argument("file", type=Path, nargs="?", help="Путь для записи JSON, по умолчанию вывод на экран")
    set_parameters = commands.add_parser("set", help="Применить отдельные параметры одного эффекта")
    set_parameters.add_argument("effect", choices=EFFECTS)
    set_parameters.add_argument("assignments", nargs="+", metavar="ПАРАМЕТР=ЗНАЧЕНИЕ")
    args = parser.parse_args()

    try:
        if args.command == "apply":
            payload = encode(json.loads(args.file.read_text(encoding="utf-8")))
            if asyncio.run(transfer(args.address, payload)) != payload:
                raise ValueError("Плата вернула настройки, отличные от отправленных")
            print(f"Настройки применены и сохранены на плате ({args.file})")
        elif args.command == "set":
            changes = parse_assignments(args.assignments)
            payload = encode_patch(args.effect, changes)
            config = decode(asyncio.run(transfer(args.address, payload)))
            current = config["effects"][args.effect]
            if any(current[name] != value for name, value in changes.items()):
                raise ValueError("Плата вернула параметры, отличные от отправленных")
            print(f"Эффект {args.effect} обновлён: " + ", ".join(f"{name}={current[name]}" for name in changes))
        else:
            config = decode(asyncio.run(transfer(args.address)))
            output = json.dumps(config, indent=2, ensure_ascii=False) + "\n"
            if args.file is None:
                print(output, end="")
            else:
                args.file.write_text(output, encoding="utf-8")
    except (BleakError, OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
