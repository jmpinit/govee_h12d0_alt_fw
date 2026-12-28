"""Client for the H12D0 lamp firmware (docs/lamp-firmware.md).

    from h12d0ctl import Device
    with Device.connect("h12d0-ab12.local") as d:
        print(d.status())
        d.push(level=0.4)
"""

from .device import Device, DeviceError  # noqa: F401
