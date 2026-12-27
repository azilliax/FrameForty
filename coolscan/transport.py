"""USB transport for Nikon Coolscan USB scanners (LS-40 / LS-50 / LS-5000).

Talks to the scanner from user space through libusb (via pyusb). No kernel
driver is needed on macOS; on Windows the device must be bound to WinUSB
(see README). The product IDs are those of SANE's coolscan3; the Python tools
have only been used with an LS-40.
"""

from __future__ import annotations

import logging
import time

log = logging.getLogger("coolscan.usb")

NIKON_VID = 0x04B0
PRODUCT_IDS = {
    0x4000: "LS-40 ED (Coolscan IV ED)",
    0x4001: "LS-50 ED (Coolscan V ED)",
    0x4002: "LS-5000 ED (Super Coolscan 5000 ED)",
}

DEFAULT_TIMEOUT_MS = 30_000  # same as SANE's sanei_usb


class TransportError(RuntimeError):
    """USB access failed (no backend, no scanner, or a transfer error)."""
    pass


def _hex(data: bytes, limit: int = 64) -> str:
    """Hex dump of the first `limit` bytes, for the trace."""
    h = data[:limit].hex(" ")
    return h + (f" ... (+{len(data) - limit} bytes)" if len(data) > limit else "")


def _backend():
    """Return a libusb-1.0 backend, preferring the bundled libusb-package DLL/dylib."""
    try:
        import libusb_package  # type: ignore

        be = libusb_package.get_libusb1_backend()
        if be is not None:
            return be
    except Exception:  # pragma: no cover - optional dependency
        pass
    import usb.backend.libusb1 as lb1

    return lb1.get_backend()


def find_devices():
    """Return a list of (usb.core.Device, model_name) for attached Coolscans."""
    import usb.core

    be = _backend()
    if be is None:
        raise TransportError(
            "No libusb backend found. Install it with 'pip install libusb-package' "
            "(Windows/macOS) or 'brew install libusb' (macOS)."
        )
    found = []
    for dev in usb.core.find(find_all=True, idVendor=NIKON_VID, backend=be) or []:
        if dev.idProduct in PRODUCT_IDS:
            found.append((dev, PRODUCT_IDS[dev.idProduct]))
    return found


class Transport:
    """Minimal interface the protocol layer needs."""

    def write(self, data: bytes) -> None:  # pragma: no cover - interface
        raise NotImplementedError

    def read(self, size: int) -> bytes:  # pragma: no cover - interface
        raise NotImplementedError

    def close(self) -> None:
        pass


class UsbTransport(Transport):
    """The scanner's bulk endpoints through pyusb; the first Coolscan found unless `dev` is given."""

    def __init__(self, dev=None, timeout_ms: int = DEFAULT_TIMEOUT_MS, trace: bool = False):
        import usb.core
        import usb.util

        self._usb_core = usb.core
        self._usb_util = usb.util
        if dev is None:
            devs = find_devices()
            if not devs:
                raise TransportError(
                    "No Nikon Coolscan found on USB (looking for 04b0:4000/4001/4002). "
                    "Check the cable and power, and on Windows that the WinUSB driver is installed."
                )
            dev, name = devs[0]
            log.info("Using %s at bus %s address %s", name, dev.bus, dev.address)
        self.dev = dev
        self.timeout = timeout_ms
        self.trace = trace

        # Detach kernel driver where that concept exists (Linux); harmless elsewhere.
        try:
            if dev.is_kernel_driver_active(0):
                dev.detach_kernel_driver(0)
        except (NotImplementedError, usb.core.USBError):
            pass

        # Like sanei_usb: make sure configuration 1 is active. macOS and Windows
        # may refuse to re-set an already active configuration; that is fine.
        try:
            cfg = dev.get_active_configuration()
        except usb.core.USBError:
            cfg = None
        if cfg is None:
            try:
                dev.set_configuration()
            except (NotImplementedError, usb.core.USBError) as e:
                log.debug("set_configuration: %s", e)
            cfg = dev.get_active_configuration()

        intf = cfg[(0, 0)]
        try:
            usb.util.claim_interface(dev, intf.bInterfaceNumber)
        except usb.core.USBError as e:
            raise TransportError(
                f"Could not claim the scanner's USB interface ({e}). Another program "
                "(VueScan, Nikon Scan, SANE) may be using it, or on Windows the "
                "WinUSB driver is not installed."
            ) from e
        self.intf = intf

        def ep_match(direction):
            return lambda e: (
                usb.util.endpoint_type(e.bmAttributes) == usb.util.ENDPOINT_TYPE_BULK
                and usb.util.endpoint_direction(e.bEndpointAddress) == direction
            )

        self.ep_out = usb.util.find_descriptor(intf, custom_match=ep_match(usb.util.ENDPOINT_OUT))
        self.ep_in = usb.util.find_descriptor(intf, custom_match=ep_match(usb.util.ENDPOINT_IN))
        if self.ep_out is None or self.ep_in is None:
            raise TransportError("Scanner has no bulk IN/OUT endpoints; unexpected device.")
        log.debug(
            "Endpoints: OUT 0x%02x, IN 0x%02x (max packet %d)",
            self.ep_out.bEndpointAddress,
            self.ep_in.bEndpointAddress,
            self.ep_in.wMaxPacketSize,
        )

    def write(self, data: bytes) -> None:
        if self.trace:
            log.debug("OUT %4d: %s", len(data), _hex(data))
        try:
            n = self.ep_out.write(data, timeout=self.timeout)
        except self._usb_core.USBError as e:
            raise TransportError(f"USB write failed: {e}") from e
        if n != len(data):
            raise TransportError(f"Short USB write: {n} of {len(data)} bytes")

    def read(self, size: int) -> bytes:
        t0 = time.monotonic()
        try:
            data = bytes(self.ep_in.read(size, timeout=self.timeout))
        except self._usb_core.USBError as e:
            raise TransportError(f"USB read of {size} bytes failed: {e}") from e
        if self.trace:
            dt = (time.monotonic() - t0) * 1000
            log.debug("IN  %4d/%d (%.0f ms): %s", len(data), size, dt, _hex(data))
        return data

    def close(self) -> None:
        """Release the interface and the device (errors ignored)."""
        try:
            self._usb_util.release_interface(self.dev, self.intf.bInterfaceNumber)
        except Exception:
            pass
        try:
            self._usb_util.dispose_resources(self.dev)
        except Exception:
            pass
