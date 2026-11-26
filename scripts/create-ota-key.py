#!/usr/bin/env python3
"""Create a new project RSA-3072 signing key; never overwrite an existing key."""
import argparse
import hashlib
import os
from pathlib import Path
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import rsa

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    path = args.output.expanduser().resolve()
    root = Path(__file__).resolve().parents[1]
    if path.is_relative_to(root):
        parser.error('Keep the private key outside the source checkout and build outputs')
    os.umask(0o077)
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    key = rsa.generate_private_key(public_exponent=65537, key_size=3072)
    encoded = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                serialization.NoEncryption())
    with path.open('xb') as output:
        output.write(encoded)
        output.flush()
        os.fsync(output.fileno())
    public = key.public_key().public_bytes(serialization.Encoding.DER,
                                           serialization.PublicFormat.SubjectPublicKeyInfo)
    print(f'Created project RSA-3072 key at {path}; public-key SHA256 {hashlib.sha256(public).hexdigest()}')

if __name__ == '__main__':
    main()
