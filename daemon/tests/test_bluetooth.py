"""Bluetooth (no receiver) path: device index 0xFF, long reports only."""

from __future__ import annotations

import os
import time

import pytest
from conftest import FakeDevice

from mx4d import daemon as daemon_mod
from mx4d import device as device_mod
from mx4d.config import default_config
from mx4d.haptics import HapticEngine
from mx4d.hidpp import DIRECT_DEVICE_INDEX, HidppError

NODE = "/dev/hidraw3"


def wait_for(condition, timeout: float = 2.0) -> bool:
    end = time.monotonic() + timeout
    while not condition() and time.monotonic() < end:
        time.sleep(0.01)
    return condition()


class FakeBluetoothDevice(FakeDevice):
    """Ignores short reports and never sends any, like a Bluetooth mouse.

    Its feature indices differ from the receiver ones on purpose: they must be
    looked up, not assumed.
    """

    def __init__(self, reply_index: int) -> None:
        self.reply_index = reply_index
        self.ignored: list[bytes] = []
        super().__init__(DIRECT_DEVICE_INDEX)

    def _handle(self, req: bytes) -> bytes | None:
        if req[0] != 0x11 or len(req) != 20 or req[1] != 0xFF:
            self.ignored.append(req)
            return None
        reply = super()._handle(req)
        return bytes([0x11, self.reply_index]) + reply[2:] if reply else None


@pytest.fixture(params=[0xFF, 0x00])
def bt(request, monkeypatch):
    dev = FakeBluetoothDevice(request.param)
    real_open = os.open
    monkeypatch.delenv("MX4_HIDRAW", raising=False)
    monkeypatch.delenv("MX4_DEVICE_INDEX", raising=False)
    monkeypatch.setattr(device_mod.glob, "glob", lambda p: ["/dev/hidraw0", NODE])
    ids = {"/dev/hidraw0": "0003:000004F2:0000B6D0", NODE: "0005:0000046D:0000B042"}
    monkeypatch.setattr(device_mod, "_sysfs_hid_id", lambda n: ids[n])
    monkeypatch.setattr(device_mod, "_sysfs_hid_name", lambda n: "x")
    monkeypatch.setattr(
        os,
        "open",
        lambda p, *a, **k: os.dup(dev.host_fd) if p == NODE else real_open(p, *a, **k),
    )
    yield dev
    dev.close()


@pytest.mark.parametrize("finder", ["find_mx_master_4", "find_mx_master_4_coexist"])
def test_found_and_plays(bt, finder):
    device = getattr(device_mod, finder)()
    try:
        assert (device.path, device.device_index) == (NODE, 0xFF)
        assert (device.haptic_index, device.reprog_index) == (0x0B, 0x0D)
        engine = HapticEngine(device.transport, device.haptic_index)
        assert engine.read_capabilities() == bt.HAPTIC_CAP_MASK
        engine.set_level(40)
        assert engine.play(0, force=True)
        assert wait_for(lambda: any(r[2:4] == b"\x0b\x4e" for r in bt.requests))
        assert not bt.ignored
    finally:
        device.close()


@pytest.mark.parametrize("solaar", [False, True])
def test_daemon_hears_the_thumb_panel(bt, monkeypatch, solaar):
    monkeypatch.setattr(daemon_mod, "solaar_running", lambda: solaar)
    monkeypatch.setattr(daemon_mod.Mx4Daemon, "_build_sources", lambda self: None)
    daemon = daemon_mod.Mx4Daemon(config=default_config())
    presses = []
    monkeypatch.setattr(daemon, "_on_trigger_press", lambda *a: presses.append(1))
    daemon.setup()
    try:
        assert daemon.haptics.capabilities == bt.HAPTIC_CAP_MASK
        daemon.trigger.start()
        # Without Solaar the daemon diverts the panel itself; with it, it listens.
        diverts = [r for r in bt.requests if r[2] == 0x0D and r[3] >> 4 == 3]
        assert bool(diverts) is not solaar
        head = bytes([0x11, bt.reply_index, 0x0D, 0x00])
        bt.send_notification(head + b"\x01\xa0" + b"\x00" * 14)
        assert wait_for(lambda: presses)
        assert not bt.ignored
    finally:
        daemon.trigger.stop()
        daemon.device.close()


def test_long_error_reply_raises(bt):
    device = device_mod.find_mx_master_4()
    try:
        with pytest.raises(HidppError):
            device.transport.call(0x55, 0x0)
    finally:
        device.close()


def test_permission_denied_is_reported(monkeypatch, caplog):
    def denied(*a, **k):
        raise PermissionError(13, "Permission denied")

    monkeypatch.setattr(device_mod, "HidppTransport", denied)
    monkeypatch.setattr(device_mod, "list_bluetooth_nodes", lambda: [NODE])
    assert device_mod.find_bluetooth_mx_master_4() is None
    assert "no permission to open" in caplog.text
