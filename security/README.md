# OTA trust anchor

`ota-public-key.txt` is the project's public RSA-3072 key in PEM encoding. It contains no private
material. Local signing and USB artifact assembly must match this key. The private key stays
outside this repository and is never available to the device or ordinary builds. OTA uses the
pinned SDK's signed-image verification against the running image's trusted signature block.
Key replacement requires a separately reviewed bootstrap/migration; never substitute donor keys.
