# touch2key fork notes for usbip-server

Source: https://github.com/freand76/usbip-server (MIT, Copyright (c) 2016-2026
Fredrik Andersson). See `LICENSE`.

Local modifications (touch2key):

- `include/usbip_server_api.h`: added optional `speed`, `busid`, `busnum`,
  `devnum` fields to `usbip_device_t` (full-speed profiles and stable device
  IDs for multiple USBIP helper processes).
- `src/lib/usbip_protocol.c`: use per-device speed/busid/devnum in
  `OP_REQ_DEVLIST`/`OP_REQ_IMPORT`; calculate interrupt polling intervals for
  full-speed and high-speed devices.
- `src/lib/usbip_device.c`: only answer device-qualifier/other-speed requests
  for high-speed devices; added non-blocking `usbip_device_transmit_replace`
  and `usbip_device_endpoint_pending` helpers for latest-state gamepad reports.
- `src/lib/tcpip_server.*`: support port 0 (OS-assigned) and report the bound
  port; `src/lib/usbip_server.*`: read `USBIP_PORT` environment override and
  expose `usbip_server_get_port()`.

Not vendored: upstream examples, Python tools, and tests.
