# Neutral native-UART reference capture

USB diagnostic for a physically confirmed AtomS3 Lite + A131. It requires a
power-on reset and the bound MAC. UART responses to recognized requests carry
zero action words. The unknown ASCII startup envelope receives no reply.

The neutral replies follow the
[hkiam reference](https://github.com/hkiam/HCPBridge/blob/6017cafad1298d3e7905bbf50d14c54f0824c66c/HCPBridgeESP32/src/hciemulator.cpp),
its `dump2.txt` and the
[DuPas UAP1 investigation](https://blog.dupas.be/posts/hoermann-uap-hcp1/).

```sh
scripts/test-hcp-reference.sh
scripts/build-hcp-reference-capture.sh "$BOARD_MAC"
scripts/sign-reference-capture.sh /absolute/private/project-key.pem dist/poc/unique-reference-build
```

Use a verified full flash backup and signed recovery image. With the drive
powered off and HCP supply + isolated, write only the verified active
application slot and check readback. Cold-cycle USB before opening the bound
port without DTR/RTS changes. Keep raw captures local. Software timestamps
and UART echo cannot establish drive turnaround or acknowledgement.
