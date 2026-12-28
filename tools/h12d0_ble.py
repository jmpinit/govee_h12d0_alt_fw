"""Bluetooth LE transport for provisioning and controlling the H12D0."""


import asyncio
import threading
import time

from bleak import BleakClient, BleakScanner


NUS_SERVICE = "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
NUS_RX = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"  # central -> device
NUS_TX = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"  # device -> central
DEFAULT_NAME = "H12D0"


class BleStream:
    """Byte stream over the NUS-style service, with a blocking interface.

    bleak is asyncio-only, so it runs on its own event loop in a thread.
    """

    def __init__(self, address=None, name=DEFAULT_NAME, timeout=10.0):
        self._loop = asyncio.new_event_loop()
        self._thread = threading.Thread(target=self._loop.run_forever, daemon=True)
        self._thread.start()
        self._rx = bytearray()
        self._cv = threading.Condition()
        self.client = None
        try:
            self._run(self._connect(address, name, timeout), timeout + 20)
        except BaseException:
            self._stop_loop()
            raise

    def _run(self, coro, timeout=None):
        return asyncio.run_coroutine_threadsafe(coro, self._loop).result(timeout)

    async def _connect(self, address, name, timeout):
        if address:
            device = await BleakScanner.find_device_by_address(address, timeout=timeout)
        else:
            device = await BleakScanner.find_device_by_filter(
                lambda d, adv: (adv.local_name or d.name) == name, timeout=timeout)
        if device is None:
            raise TimeoutError(f"no BLE device {address or repr(name)} found")
        self.address = device.address
        self.client = BleakClient(device)
        await self.client.connect()
        await self.client.start_notify(NUS_TX, self._on_notify)
        rx = self.client.services.get_characteristic(NUS_RX)
        self.chunk = rx.max_write_without_response_size

    def _on_notify(self, _char, data):
        with self._cv:
            self._rx += data
            self._cv.notify_all()

    def _can_send(self):
        """CoreBluetooth's canSendWriteWithoutResponse, or None on other backends."""
        peripheral = getattr(getattr(self.client, "_backend", None), "_peripheral", None)
        if peripheral is None or not hasattr(peripheral, "canSendWriteWithoutResponse"):
            return None
        return bool(peripheral.canSendWriteWithoutResponse())

    async def _write(self, data):
        for i in range(0, len(data), self.chunk):
            # bleak 0.22 doesn't wait for CoreBluetooth's queue to have room,
            # and CoreBluetooth silently drops writes made while it's full.
            deadline = time.monotonic() + 2.0
            while self._can_send() is False and time.monotonic() < deadline:
                await asyncio.sleep(0.001)
            await self.client.write_gatt_char(NUS_RX, data[i:i + self.chunk], response=False)

    def write(self, data):
        self._run(self._write(bytes(data)), 10)

    def read(self, timeout):
        with self._cv:
            if not self._rx and timeout > 0:
                self._cv.wait(timeout)
            data = bytes(self._rx)
            self._rx.clear()
        return data

    @property
    def mtu(self):
        return self.client.mtu_size

    def close(self):
        if self.client is not None:
            try:
                self._run(self.client.disconnect(), 10)
            except Exception:
                pass
        self._stop_loop()

    def _stop_loop(self):
        self._loop.call_soon_threadsafe(self._loop.stop)
        self._thread.join(2)
