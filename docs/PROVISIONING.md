# Setup and LAN operation

1. Confirm the physical AtomS3 Lite + A131 and its USB MAC in the
   [Web Flasher](BUILD.md). **Clean flash** erases device configuration.
   **Flash** preserves NVS after verifying the installed project and partition layout.
2. Scan the device-specific Matter QR to commission Wi-Fi over BLE and add
   the permanent Matter endpoints (direct `OnOff Light` on EP 1,
   `Closure` / `GarageDoor` on EP 2, and `ClosurePanel` / `ClosureDimension`
   on EP 3 for percentage positioning). This is the only Wi-Fi provisioning route.
3. Scan the native HomeKit QR to add the Apple Home door fallback. The code
   remains available while unpaired. Matter stays commissioned.

Matter can save Wi-Fi credentials with IPv4 or a preferred global, unique-local
or link-local IPv6 address. On an IPv6-only LAN, a preferred global or
unique-local address keeps DHCPv4 recovery from disconnecting the station.
Link-local alone still permits recovery after a DHCPv4 timeout.

The LAN management interface and UDP Syslog require a station IPv4 address.
Open `http://supramatic-hcp-esp32.local/` or the station IPv4 address. Settings manages
HomeKit pairing, code rotation, Matter pairing or unpairing, and Syslog (by IPv4
address or DNS hostname resolving to IPv4, with a bounded save-time DNS and TCP
`connect()` preflight without ARP or ICMP ping plus an advisory runtime TCP
reachability check that leaves UDP forwarding unblocked). After
the last Matter fabric is removed, Settings can reopen Matter setup with saved
Wi-Fi and HomeKit intact. Select the garage card name to rename it, or select the
firmware version at the bottom to check for stable updates; read-only diagnostics
use `POST /mcp`, `GET /ota/status`, `GET /debug/ulp*`, and UDP Syslog. Dragging
the garage
door vertically targets an intermediate percentage (`0..100` integer on
`POST /motion` with `command=position&position=<pct>`, strict URL-encoded form
without leading zeros; `<= 3%` snaps to `close`, `>= 97%` snaps to `open`),
while tapping stops or reverses direction. The dashboard shows live feedback at
the bottom of the screen.

LAN writes use the per-boot token from `GET /session` and Host/Origin
checks. Any LAN client can obtain the token. Restrict who can reach the
device at the network boundary.

Release the button once after boot. Holding it for three seconds warns of a
factory reset. At five seconds it requests a reset, which waits for ongoing
flash or ownership transfer before clearing Wi-Fi, Matter and HomeKit.
Ordinary flash and [signed OTA](OTA.md) preserve these data.

[Diagnostics](DIAGNOSTICS.md) · [LED signals](LED.md)
