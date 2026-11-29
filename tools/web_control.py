"""Local HTTP bridge for the Cocademon BLE protocol."""
import asyncio
import json
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from bleak import BleakClient, BleakScanner
from bleak.exc import BleakError

from tools.ble_command import COMMAND_UUID, SENSITIVITY_UUID
from tools.effect_config import CONFIG_UUID, EFFECTS, decode, encode_patch

ORIGIN = "http://192.168.1.63"
ADDRESS = "B8:1F:3F:FE:67:22"
LOCK = threading.Lock()


async def exchange(action, data):
    rssi = None

    def match(device, advertisement):
        nonlocal rssi
        if device.address.upper() != ADDRESS:
            return False
        rssi = advertisement.rssi
        return True

    device = await BleakScanner.find_device_by_filter(match, timeout=5)
    if device is None:
        raise ConnectionError("Плата недоступна по BLE")
    async with BleakClient(device, timeout=8) as client:
        if action == "command":
            await client.write_gatt_char(COMMAND_UUID, data["code"].encode(), response=True)
        elif action == "brightness":
            gain = data["value"]
            patch = encode_patch(data["effect"], {"idle_brightness": gain, "sound_brightness": gain})
            await client.write_gatt_char(CONFIG_UUID, patch, response=True)
        level, levels = await client.read_gatt_char(SENSITIVITY_UUID)
        result = {"connected": True, "level": level, "levels": levels, "rssi": rssi}
        if action in ("status", "brightness"):
            profile = decode(bytes(await client.read_gatt_char(CONFIG_UUID)))
            result["brightness"] = {
                code: settings["idle_brightness"]
                for code, settings in profile["effects"].items()
            }
        return result


class Handler(BaseHTTPRequestHandler):
    def respond(self, code, data):
        encoded = json.dumps(data, ensure_ascii=False).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(encoded)))
        self.end_headers()
        self.wfile.write(encoded)

    def call(self, action, data):
        if not LOCK.acquire(blocking=False):
            self.respond(503, {"error": "Плата занята, повторите попытку"})
            return
        try:
            self.respond(200, asyncio.run(asyncio.wait_for(exchange(action, data), timeout=16)))
        except (BleakError, OSError, ValueError, TimeoutError) as error:
            self.log_error("%s", error)
            self.respond(502, {"connected": False, "error": "Связь с платой недоступна"})
        finally:
            LOCK.release()

    def do_GET(self):
        if self.path == "/api/status":
            self.call("status", {})
        else:
            self.respond(404, {"error": "Неизвестный адрес"})

    def do_POST(self):
        if self.headers.get("Origin") != ORIGIN or self.headers.get_content_type() != "application/json":
            self.respond(403, {"error": "Откройте панель с локального адреса"})
            return
        try:
            size = int(self.headers.get("Content-Length", "0"))
            if not 0 < size <= 512:
                raise ValueError
            data = json.loads(self.rfile.read(size))
            if not isinstance(data, dict):
                raise ValueError
            if self.path == "/api/command":
                code = data.get("code")
                if not isinstance(code, str) or len(code) != 1 or code not in EFFECTS + "px+-":
                    raise ValueError
                action = "command"
            elif self.path == "/api/brightness":
                effect, value = data.get("effect"), data.get("value")
                if not isinstance(effect, str) or len(effect) != 1 or effect not in EFFECTS:
                    raise ValueError
                if type(value) is not int or not 0 <= value <= 200:
                    raise ValueError
                action = "brightness"
            else:
                self.respond(404, {"error": "Неизвестный адрес"})
                return
        except (ValueError, UnicodeError):
            self.respond(400, {"error": "Некорректная команда"})
            return
        self.call(action, data)


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", 8765), Handler).serve_forever()
