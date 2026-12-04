import argparse
import asyncio
import json
import math
import re
import struct
from pathlib import Path

from bleak import BleakClient, BleakScanner
from bleak.exc import BleakError


CONFIG_UUID = "be235a81-9a8d-4af3-b38a-6458817f0007"
DEFAULT_FILE = Path(__file__).resolve().parent.parent / "effects.json"
TUNING_CATALOG = DEFAULT_FILE.parent / "src" / "effect_tuning.def"
VERSION = 1
EFFECTS = "arofegdustznjiyqSHLBPWDRV"
SUPPORTED_EFFECT_ORDERS = tuple(EFFECTS[:count] for count in range(15, len(EFFECTS) + 1))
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
# The frame statistics characteristic occupies 0x21.
TUNING_UUIDS = {effect: f"be235a81-9a8d-4af3-b38a-6458817f{0x10 + index + (index >= 17):04x}"
                for index, effect in enumerate(EFFECTS)}
TUNING_FORMAT = struct.Struct("<BH16f")


def load_tuning_catalog():
    row = re.compile(r"TUNE\('([A-Za-z])',\s*(\d+),\s*\w+,\s*(\w+),\s*([^,]+),\s*([^,]+),\s*([^,)]+)\)")
    catalog = {effect: {} for effect in EFFECTS}
    for line in TUNING_CATALOG.read_text(encoding="utf-8").splitlines():
        if not line.startswith("TUNE("):
            continue
        match = row.fullmatch(line)
        if match is None:
            raise ValueError(f"Некорректная запись в {TUNING_CATALOG.name}")
        effect, slot, name, default, minimum, maximum = match.groups()
        slot = int(slot)
        if not 0 <= slot < 16 or name in PARAMETERS or name in catalog[effect] or any(
                slot == parameter[0] for parameter in catalog[effect].values()):
            raise ValueError(f"Повтор или неверный номер для параметра {effect}.{name}")
        catalog[effect][name] = (slot, float(default), float(minimum), float(maximum))
    return catalog


TUNING = load_tuning_catalog()


def validate_value(effect, name, value):
    if name not in PARAMETERS:
        raise ValueError(f"Неизвестный параметр {name!r}")
    minimum, maximum = PARAMETERS[name]
    if effect == "o" and name == "idle_speed":
        minimum = 5
    if type(value) is not int or not minimum <= value <= maximum:
        raise ValueError(f"{name}: ожидается целое число от {minimum} до {maximum}")


def encode(config):
    if not isinstance(config, dict) or set(config) not in ({"version", "effects"}, {"version", "effects", "tuning"}):
        raise ValueError("В файле требуются поля version и effects")
    if type(config["version"]) is not int or config["version"] != VERSION:
        raise ValueError(f"Ожидается версия настроек {VERSION}")
    effects = config["effects"]
    order = next((order for order in SUPPORTED_EFFECT_ORDERS
                  if isinstance(effects, dict) and effects.keys() == set(order)), None)
    if order is None:
        raise ValueError(f"В файле должны быть все эффекты: {', '.join(EFFECTS)}")

    data = bytearray([VERSION])
    for effect in order:
        values = effects[effect]
        if not isinstance(values, dict) or set(values) != PARAMETERS.keys():
            raise ValueError(f"Эффект {effect}: требуются поля {', '.join(PARAMETERS)}")
        data.append(ord(effect))
        for name in PARAMETERS:
            validate_value(effect, name, values[name])
            data.append(values[name])
    return bytes(data)


def decode(data):
    order = next((order for order in SUPPORTED_EFFECT_ORDERS if len(data) == 1 + len(order) * RECORD_SIZE), None)
    if order is None or data[0] != VERSION:
        raise ValueError("Плата вернула настройки неизвестного формата")
    effects = {}
    for index, effect in enumerate(order):
        offset = 1 + index * RECORD_SIZE
        if data[offset] != ord(effect):
            raise ValueError("Плата вернула неизвестный порядок эффектов")
        values = dict(zip(PARAMETERS, data[offset + 1:offset + RECORD_SIZE]))
        for name, value in values.items():
            validate_value(effect, name, value)
        effects[effect] = values
    return {"version": VERSION, "effects": effects}


def parse_assignments(effect, assignments):
    changes = {}
    tuning = {}
    for assignment in assignments:
        name, separator, value = assignment.partition("=")
        if not separator or name in changes or name in tuning or (name not in PARAMETERS and name not in TUNING[effect]):
            raise ValueError(f"Укажите параметр один раз в формате имя=значение: {assignment!r}")
        try:
            number = int(value) if name in PARAMETERS else float(value)
        except ValueError:
            raise ValueError(f"{name}: неверный числовой формат") from None
        if name in PARAMETERS:
            validate_value(effect, name, number)
            changes[name] = number
        else:
            tuning[name] = number
    return changes, tuning


def encode_patch(effect, changes):
    mask = sum(1 << index for index, name in enumerate(PARAMETERS) if name in changes)
    return bytes([VERSION, ord(effect), mask, *(changes.get(name, 0) for name in PARAMETERS)])


def encode_tuning(effect, settings):
    if not isinstance(settings, dict) or not settings or not settings.keys() <= TUNING[effect].keys():
        raise ValueError(f"Неизвестные или пустые настройки эффекта {effect}")
    values = [0.0] * 16
    mask = 0
    for name, value in settings.items():
        slot, _, minimum, maximum = TUNING[effect][name]
        if type(value) not in (int, float) or not minimum <= value <= maximum:
            raise ValueError(f"{effect}.{name}: ожидается число от {minimum:g} до {maximum:g}")
        mask |= 1 << slot
        values[slot] = value
    return TUNING_FORMAT.pack(VERSION, mask, *values)


def decode_tuning(effect, payload, expected=None):
    if len(payload) != TUNING_FORMAT.size:
        raise ValueError(f"Плата вернула параметры {effect} неверной длины")
    version, mask, *values = TUNING_FORMAT.unpack(payload)
    parameters = TUNING[effect]
    if version != VERSION or mask != sum(1 << slot for slot, *_ in parameters.values()):
        raise ValueError(f"Версия параметров эффекта {effect} на плате отличается от локального каталога")
    if expected is not None:
        _, expected_mask, *expected_values = TUNING_FORMAT.unpack(expected)
        if any(values[i] != expected_values[i] for i in range(16) if expected_mask & (1 << i)):
            raise ValueError(f"Плата вернула параметры {effect}, отличные от отправленных")

    result = {}
    for name, (slot, _, minimum, maximum) in parameters.items():
        value = values[slot]
        if not math.isfinite(value):
            raise ValueError(f"Плата вернула некорректное значение {effect}.{name}")
        for precision in range(1, 10):
            rounded = float(f"{value:.{precision}g}")
            if minimum <= rounded <= maximum and struct.pack("<f", rounded) == struct.pack("<f", value):
                value = rounded
                break
        result[name] = int(value) if value.is_integer() else value
    return result


async def transfer(address, payload=None, tuning_writes=None, read_all=False):
    if address:
        device = await BleakScanner.find_device_by_address(address, timeout=10)
    else:
        device = await BleakScanner.find_device_by_name("Cocademon-BLE", timeout=10)
    if device is None:
        raise ValueError("Cocademon-BLE не найден")
    async with BleakClient(device, timeout=15) as client:
        if client.services.get_characteristic(CONFIG_UUID) is None:
            raise ValueError("Не удалось обнаружить сервис настроек эффектов")
        tuning_writes = tuning_writes or {}
        available = {effect for effect, uuid in TUNING_UUIDS.items()
                     if client.services.get_characteristic(uuid) is not None}
        if tuning_writes.keys() - available:
            raise ValueError("Расширенные параметры на плате недоступны. Проверьте версию прошивки и список сервисов BLE.")
        if payload is not None:
            await client.write_gatt_char(CONFIG_UUID, payload, response=True)
        common = bytes(await client.read_gatt_char(CONFIG_UUID))
        if read_all and available and available != decode(common)["effects"].keys():
            raise ValueError("Плата вернула неполный каталог параметров эффектов")
        if payload is not None and len(payload) != 3 + len(PARAMETERS) and common[:len(payload)] != payload:
            raise ValueError("Плата вернула настройки, отличные от отправленных")
        tuning = {}
        for effect in EFFECTS:
            packet = tuning_writes.get(effect)
            if packet is not None:
                await client.write_gatt_char(TUNING_UUIDS[effect], packet, response=True)
            if packet is not None or (read_all and effect in available):
                tuning[effect] = decode_tuning(effect, await client.read_gatt_char(TUNING_UUIDS[effect]), packet)
        return common, tuning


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
    list_parameters = commands.add_parser("list", help="Показать параметры, диапазоны и исходные значения эффекта")
    list_parameters.add_argument("effect", choices=EFFECTS)
    args = parser.parse_args()

    try:
        if args.command == "apply":
            config = json.loads(args.file.read_text(encoding="utf-8"))
            payload = encode(config)
            section = config.get("tuning", {})
            if not isinstance(section, dict) or section.keys() - set(EFFECTS):
                raise ValueError("В секции tuning ожидаются параметры по буквам эффектов")
            packets = {effect: encode_tuning(effect, settings) for effect, settings in section.items()}
            asyncio.run(transfer(args.address, payload, packets))
            print(f"Настройки применены и сохранены на плате ({args.file})")
        elif args.command == "set":
            changes, extras = parse_assignments(args.effect, args.assignments)
            payload = encode_patch(args.effect, changes) if changes else None
            packets = {args.effect: encode_tuning(args.effect, extras)} if extras else {}
            common, updated = asyncio.run(transfer(args.address, payload, packets))
            config = decode(common)
            if args.effect not in config["effects"]:
                raise ValueError(f"Эффект {args.effect} отсутствует в прошивке платы")
            current = config["effects"][args.effect]
            if any(current[name] != value for name, value in changes.items()):
                raise ValueError("Плата вернула параметры, отличные от отправленных")
            selected = {name: current[name] for name in changes}
            if extras:
                selected.update({name: updated[args.effect][name] for name in extras})
            print(f"Эффект {args.effect} обновлён: " + ", ".join(f"{name}={value}" for name, value in selected.items()))
        elif args.command == "list":
            for name, (minimum, maximum) in PARAMETERS.items():
                default = 100
                if args.effect == "o" and name == "idle_speed":
                    minimum, default = 5, 10
                elif args.effect == "f" and name == "idle_brightness":
                    default = 35
                print(f"{name:<20} {minimum:g} .. {maximum:g}   ({default:g})")
            for name, (_, default, minimum, maximum) in TUNING[args.effect].items():
                print(f"{name:<20} {minimum:g} .. {maximum:g}   ({default:g})")
        else:
            common, tuning = asyncio.run(transfer(args.address, read_all=True))
            config = decode(common)
            if tuning:
                config["tuning"] = tuning
            output = json.dumps(config, indent=2, ensure_ascii=False) + "\n"
            if args.file is None:
                print(output, end="")
            else:
                args.file.write_text(output, encoding="utf-8")
    except (BleakError, OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
