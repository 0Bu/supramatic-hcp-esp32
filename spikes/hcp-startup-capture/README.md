# Passive E4 startup capture

USB diagnostic for a physically confirmed AtomS3 Lite + A131. It requires a
power-on reset and the bound MAC. RMT and UART independently observe GPIO5.
GPIO6 stays idle high. There is no HCP responder or OTA offer.

```sh
scripts/build-hcp-startup-capture.sh "$BOARD_MAC"
scripts/sign-startup-capture.sh /absolute/private/project-key.pem dist/poc/unique-capture
python3 scripts/decode-hcp-startup-capture.py /absolute/private/usb-capture.log
```

The [pinned RMT RX API](https://github.com/espressif/esp-idf/blob/v5.5.4/components/esp_driver_rmt/include/driver/rmt_rx.h)
rearms reception between records. The capture contains digital RX samples
with rearm gaps and software timestamps. Decoder output is a framing hypothesis.

Before installing or restoring the diagnostic, power off the drive, isolate
HCP supply + and verify a full flash backup and the signed product recovery
image. Write only the verified active application slot and check readback.
Cold-cycle USB with the drive still off before opening the bound port without
DTR/RTS changes. Keep raw captures local.
