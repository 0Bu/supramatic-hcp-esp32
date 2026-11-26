# Hardware

AtomS3 Lite + Atomic RS485 Base A131, profile `atoms3_lite_a131`, is the
supported board. ESP32-S3 ROM identity alone establishes the chip family.

| Item | Configuration |
| --- | --- |
| Flash | 8 MiB |
| HCP | GPIO5 RX, GPIO6 TX, 57600 8E1, automatic RS485 direction |
| Button | GPIO41, released once after boot |
| LED | GPIO35, SK6812 RGB |

| HCP 6P6C/RJ12 contact in the reference | A131 terminal |
| --- | --- |
| 1 or 2 | Ground / supply − |
| 3 | B− |
| 4 | A+ |
| 5 or 6 | Bus supply + (see voltage limits below) |

Verify connector orientation, polarity and supply before connecting. The HCP
reference gives approximately 25 V, above the A131's 6–24 V input range.
Turn off the drive before changing the wiring. With USB power, isolate HCP
supply + and keep A/B/ground connected. Use one accessory at HCP address 2.
[HCP reference](https://esphome.io/components/cover/hoermann_hcp/#hardware) ·
[A131 specifications](https://docs.m5stack.com/en/atom/Atomic_RS485_Base).

The button warns at three seconds and requests a factory reset at five.
[Setup and reset](PROVISIONING.md) and [LED signals](LED.md).
