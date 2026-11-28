"""Unit tests for device-name reading and feature resolution against the fake."""

from __future__ import annotations

from mx4d.device import is_hidpp_descriptor, read_device_name


def test_read_device_name(transport):
    # The fake DEVICE NAME feature is at index 3 and returns "MX Master 4".
    name = read_device_name(transport, 0x03)
    assert name == "MX Master 4"


# Trimmed report descriptors. HID++: vendor page 0xFF00 collections with
# Report ID 0x10 (short, 7 bytes) and 0x11 (long, 20 bytes).
_HIDPP = bytes.fromhex(
    "0600ff0901a1018510750895068101c0"  # short report collection
    "0600ff0902a1018511750895138101c0"  # long report collection
)
# A plain mouse interface (Generic Desktop / Mouse, Report ID 0x02).
_MOUSE = bytes.fromhex("05010902a10185020901a100c0c0")


def test_is_hidpp_descriptor():
    assert is_hidpp_descriptor(_HIDPP) is True
    assert is_hidpp_descriptor(_MOUSE) is False
    # Only the short report: not enough to call it HID++.
    assert is_hidpp_descriptor(_HIDPP[:16]) is False
    assert is_hidpp_descriptor(b"") is False
