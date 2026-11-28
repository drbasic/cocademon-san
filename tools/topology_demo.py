"""Show closed paths through the calibrated ring junctions over BLE."""

import argparse
import asyncio

from bleak import BleakClient, BleakScanner
from ble_command import COMMAND_UUID, POINT_MAP_UUID
from ring_topology import face_routes


FACE_COLORS = ((6, 14, 0), (13, 7, 0), (9, 0, 14), (0, 9, 14))


def closed_paths(surface):
    for number, route in enumerate(face_routes(surface)):
        yield FACE_COLORS[number % len(FACE_COLORS)], tuple(arc.pixels() for arc in route)


async def play(cycles, route, surface):
    paths = tuple(closed_paths(surface))
    device = await BleakScanner.find_device_by_name("Cocademon-BLE", timeout=10)
    if device is None:
        raise SystemExit("Cocademon-BLE не найден")

    async with BleakClient(device, timeout=15) as client:
        for cycle in range(cycles):
            for number, (color, segments) in enumerate(paths, 1):
                if route is not None and number != route:
                    continue
                await client.write_gatt_char(COMMAND_UUID, b"x", response=True)
                active = set()
                for segment in segments:
                    red, green, blue = color
                    for ring, pixel in segment:
                        if (ring, pixel) in active:
                            continue
                        await client.write_gatt_char(
                            COMMAND_UUID, b"l" + bytes((ring, pixel, green, red, blue)), response=True
                        )
                        active.add((ring, pixel))
                        await asyncio.sleep(0.025)
                    await asyncio.sleep(0.35)

                snapshot = await client.read_gatt_char(POINT_MAP_UUID)
                shown = {
                    (address // 200 + 1, address % 200)
                    for address in range(600)
                    if snapshot[address // 8] & (1 << (address % 8))
                }
                if shown != active:
                    raise RuntimeError(f"Несовпадение адресов на маршруте {number}")
                print(f"Цикл {cycle + 1}, маршрут {number}, проверено точек {len(shown)}", flush=True)
                await asyncio.sleep(1.5)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cycles", type=int, default=4, choices=range(1, 11), metavar="1–10")
    parser.add_argument("--route", type=int, choices=range(1, 9))
    parser.add_argument("--surface", choices=("outer", "inner"), default="outer")
    args = parser.parse_args()
    asyncio.run(play(args.cycles, args.route, args.surface))
