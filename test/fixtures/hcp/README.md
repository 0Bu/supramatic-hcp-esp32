# Sanitized neutral HCP conformance fixture

`e4-b1-manual-scan.txt` derives from an independent native-UART reference
capture. Each line contains `elapsed_us request_hex recorded_reply_hex`.
`-` means no offered reply. The timestamp origin was moved to zero and the
opaque ASCII startup payload was replaced with synthetic bytes. The manifest
binds the published fixture by SHA256. `spikes/hcp-reference-capture` supplies
the independent reference implementation.

All 4,725 sequential recorded frames are retained: an unverified startup block,
the discovery sweep of addresses 1..243, broadcasts, status polls and the one
observed transfer. Expected status action words are neutral. The fixture contains
protocol bytes only, with no Wi-Fi credentials, HomeKit keys or NVS dump.
Raw capture files and their device identities stay outside Git.

The regular host and Linux sanitizer runners replay the fixture through the
current product domain core and require exact ordered replies and no actions.
The deliberately altered `incorrect-scan-reply.txt` must fail replay. Integrity
contracts also check byte count/digest, monotonic timestamps, CRCs, sweep coverage
and neutral status words independently of the production parser.

This is software byte conformance to an observed manual scan. It does not prove
electrical timing, physical delivery, an automatic cold-start handshake, OTA
continuity or connected-drive acceptance. The startup bytes received no response;
the fixture cannot establish what response the drive might expect there.
