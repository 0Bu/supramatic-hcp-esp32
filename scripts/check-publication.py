#!/usr/bin/env python3
"""Reject private data in publishable source, Git objects and PR metadata."""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys

LIMIT = 2 * 1024 * 1024
UI_IMAGE_LIMIT = 512 * 1024
RULES = {
    'local-path': rb'(?i)(?:/(?:Users|home)/[a-z0-9._-]+/|file:' rb'///|/dev/(?:cu|tty)\.usbmodem[0-9])',
    'private-ipv4': rb'(?<![\d.])(?:10\.\d{1,3}|192\.168|172\.(?:1[6-9]|2\d|3[01]))\.\d{1,3}\.\d{1,3}(?!\d)',
    'private-ipv6': rb'(?i)(?<![0-9a-f:])(?:f[cd][0-9a-f]{2}|fe[89ab][0-9a-f]):(?=[0-9a-f:]*:)[0-9a-f:]+',
    'mac-address': rb'(?i)(?<![0-9a-f:-])(?:[0-9a-f]{2}(?::[0-9a-f]{2}){5}|[0-9a-f]{2}(?:-[0-9a-f]{2}){5})(?![0-9a-f:-])',
    'device-hostname': rb'(?i)\bsupramatic-hcp-esp32-[0-9a-f]{12}\.local\b',
    'email': rb'[a-zA-Z0-9_.%+\-]+@[a-zA-Z0-9.-]+\.[a-zA-Z]{2,}',
    'private-key': rb'-----BEGIN (?:[A-Z0-9]+ )*PRIVATE KEY-----',
    'access-token': rb'(?:gh[pousr]_[a-zA-Z0-9]{30,}|github_pat_[a-zA-Z0-9_]{30,}|(?:AKIA|ASIA)[A-Z0-9]{16}|xox[baprs]-[a-zA-Z0-9-]{12,}|sk-(?:proj-)?[a-zA-Z0-9_-]{32,}|AIza[a-zA-Z0-9_-]{35})',
    'url-credentials': rb'(?i)(?:https?|mqtts?)://[^/\s:@"\x27]+:[^/\s@"\x27]+@',
    'pairing-code': rb'(?:X-HM://[A-Z0-9]{9,}|MT:[0-9A-Z.\-]{18,}|\b[0-9]{3}-[0-9]{2}-[0-9]{3}\b)',
    'provisioning-secret': rb'(?i)(?:\b(?:wifi_password|psk|passwd|setup_token|api_key|client_secret|access_token|private_key)\s*[:=]\s*["\x27][^"\x27\r\n]{8,}["\x27])',
}
RULES = {name: re.compile(pattern) for name, pattern in RULES.items()}
BLOCKED_DIRS = {'.cache', '.codex', '.idea', '.vscode', 'build', 'dist',
                'managed_components', 'private', 'backups', 'captures'}
BLOCKED_SUFFIXES = {'.pem', '.key', '.p12', '.pfx', '.log', '.jsonl', '.bin', '.elf',
                    '.pcap', '.pcapng', '.sqlite', '.zip', '.gz', '.tar', '.jks'}
FINGERPRINTS = Path(__file__).resolve().parents[1] / 'test/fixtures/pairing-digests.txt'
HEX_ID = re.compile(rb'(?:[0-9a-f]{40}|[0-9a-f]{64})')
GITHUB_COMMITTER = re.compile(
    rb'(?m)^(committer [^\n]* <)noreply@github\.com(> [0-9]+ [+-][0-9]{4})$'
)


def approved(kind, value, path):
    value = value.lower()
    if kind == 'mac-address':
        value = value.replace(b'-', b':')
        return (value in {b'00:00:00:00:00:00', b'ff:ff:ff:ff:ff:ff'}
                or re.fullmatch(rb'02:00:00:00:00:[0-9a-f]{2}', value) is not None)
    if kind == 'device-hostname':
        return value in {b'supramatic-hcp-esp32-abcdef123456.local',
                         b'supramatic-hcp-esp32-000000000000.local',
                         b'supramatic-hcp-esp32-020000000001.local'}
    if kind == 'email':
        return value.split(b'@')[1] in {b'users.noreply.github.com', b'example.invalid',
                                         b'example.com', b'example.test', b'evil.test'}
    if kind == 'pairing-code' and (path.startswith('test/') or path.startswith('scripts/test-')):
        return hashlib.sha256(value).hexdigest() in fixture_digests()
    return False


def fixture_digests():
    if not hasattr(fixture_digests, 'values'):
        fixture_digests.values = set(FINGERPRINTS.read_text().splitlines())
    return fixture_digests.values


def allowed_ui_image(path, data):
    parts = PurePosixPath(path).parts
    if len(parts) != 3 or parts[:2] != ('main', 'www'):
        return False
    if not 0 < len(data) <= UI_IMAGE_LIMIT:
        return False
    suffix = PurePosixPath(parts[2]).suffix.lower()
    if suffix == '.jpg':
        return data.startswith(b'\xff\xd8\xff')
    if suffix == '.png':
        return data.startswith(b'\x89PNG\r\n\x1a\n')
    if suffix == '.webp':
        return len(data) >= 12 and data[:4] == b'RIFF' and data[8:12] == b'WEBP'
    return False


def findings(data, path=''):
    for rule, pattern in RULES.items():
        for match in pattern.finditer(data):
            if not approved(rule, match.group(), path):
                yield rule, data.count(b'\n', 0, match.start()) + 1


def git(*args):
    return subprocess.check_output(['git', *args], stderr=subprocess.DEVNULL)


class Audit:
    def __init__(self, show_paths):
        self.show_paths = show_paths
        self.errors = set()
        self.scanned = set()

    def report(self, path, rule, line=0):
        self.errors.add((path, rule, line))

    def check_path(self, path):
        parts = PurePosixPath(path.lower()).parts
        name = parts[-1] if parts else ''
        if (set(parts) & BLOCKED_DIRS or PurePosixPath(name).suffix in BLOCKED_SUFFIXES
                or name.startswith(('.env', 'id_rsa', 'id_ed25519'))
                or name in {'.git-credentials', '.netrc', '.ds_store', 'sdkconfig.local'}):
            self.report(path, 'local-artifact')
        for rule, _ in findings(os.fsencode(path)):
            self.report(path, rule)

    def check(self, path, data):
        self.scanned.add(path)
        if allowed_ui_image(path, data):
            for rule, line in findings(data, path):
                self.report(path, rule, line)
            return
        if len(data) > LIMIT or b'\0' in data:
            self.report(path, 'binary-or-oversize')
            return
        try:
            data.decode('utf-8')
        except UnicodeDecodeError:
            self.report(path, 'non-utf8')
            return
        for rule, line in findings(data, path):
            self.report(path, rule, line)

    def worktree(self):
        self.check_git_paths()
        names = git('ls-files', '-z', '--cached', '--others', '--exclude-standard')
        for raw in set(names.split(b'\0')) - {b''}:
            name = os.fsdecode(raw)
            path = Path(name)
            if path.is_symlink() or any(parent.is_symlink() for parent in path.parents):
                self.report(name, 'link')
            elif path.is_file():
                self.check_path(name)
                self.check(name, path.read_bytes() if path.stat().st_size <= LIMIT else b'\0')
            elif path.exists():
                self.report(name, 'nonregular-file')

    def check_git_paths(self):
        if Path(git('rev-parse', '--show-prefix').decode().strip()) != Path('.'):
            raise ValueError('Run the check at the repository root')

    def objects(self, entries):
        """Scan every path and each distinct blob in its fixture/non-fixture context."""
        seen = set()
        checked_paths = set()
        with subprocess.Popen(['git', 'cat-file', '--batch'], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL) as reader:
            try:
                for mode, oid, name in entries:
                    if name not in checked_paths:
                        self.check_path(name)
                        checked_paths.add(name)
                    if mode not in {b'100644', b'100755', b'metadata'} or not HEX_ID.fullmatch(oid):
                        self.report(name, 'link-or-nonregular-object')
                        continue
                    identity = (oid, name.startswith(('test/', 'scripts/test-')))
                    if identity in seen:
                        continue
                    seen.add(identity)
                    reader.stdin.write(oid + b'\n')
                    reader.stdin.flush()
                    ident, kind, size = reader.stdout.readline().split()
                    expected_kind = {b'commit', b'tag'} if mode == b'metadata' else {b'blob'}
                    if ident != oid or kind not in expected_kind or int(size) < 0:
                        raise ValueError('Unexpected Git object')
                    if int(size) > LIMIT:
                        self.report(name, 'oversize-object')
                        break
                    data = reader.stdout.read(int(size))
                    if kind == b'commit':
                        # GitHub uses a fixed service committer for web merges.
                        header, separator, message = data.partition(b'\n\n')
                        data = GITHUB_COMMITTER.sub(rb'\1\2', header) + separator + message
                    self.check(name, data)
                    if reader.stdout.read(1) != b'\n':
                        raise ValueError('Incomplete Git object')
            finally:
                if reader.poll() is None:
                    reader.kill()

    def index(self):
        entries = []
        for row in git('ls-files', '--stage', '-z').split(b'\0'):
            if not row:
                continue
            head, raw = row.split(b'\t', 1)
            mode, oid, stage = head.split()
            if stage != b'0':
                raise ValueError('Resolve index conflicts before publication')
            entries.append((mode, oid, os.fsdecode(raw)))
        self.objects(entries)

    def history(self, revisions, exclude):
        if git('rev-parse', '--is-shallow-repository').strip() != b'false':
            raise ValueError('Full history is required')
        roots = revisions or ['HEAD', *git('for-each-ref', '--format=%(objectname)').decode().split()]
        roots = [git('rev-parse', '--verify', '--end-of-options', ref).strip() for ref in roots]
        if any(not HEX_ID.fullmatch(root) for root in roots):
            raise ValueError('Invalid Git revision')
        args = [root.decode() for root in roots]
        for ref in exclude:
            base = git('rev-parse', '--verify', '--end-of-options', ref + '^{commit}').strip()
            args.append('^' + base.decode())

        def entries():
            for oid in roots:
                if git('cat-file', '-t', oid.decode()).strip() == b'tag':
                    yield b'metadata', oid, 'annotated-tag'
            for oid in git('rev-list', *args).splitlines():
                yield b'metadata', oid, 'commit-metadata'
                for row in git('ls-tree', '-rz', '--full-tree', oid.decode()).split(b'\0'):
                    if row:
                        head, raw = row.split(b'\t', 1)
                        mode, _, blob = head.split()
                        yield mode, blob, os.fsdecode(raw)
        self.objects(entries())

    def result(self):
        for name, rule, line in sorted(self.errors):
            label = hashlib.sha256(os.fsencode(name)).hexdigest()[:12]
            if self.show_paths and not list(findings(os.fsencode(name))):
                label = repr(name)
            print(f'Publication blocked [{label}:{line}] {rule}', file=sys.stderr)
        if self.errors:
            return 1
        print(f'Publication privacy check passed ({len(self.scanned)} source paths or metadata classes)')
        return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--worktree', action='store_true')
    mode.add_argument('--index', action='store_true')
    mode.add_argument('--history', nargs='*', metavar='REF')
    mode.add_argument('--pr-metadata', type=Path)
    mode.add_argument('--commit-message', type=Path)
    mode.add_argument('--identities', action='store_true')
    parser.add_argument('--exclude', action='append', default=[], metavar='BASE',
                        help='Exclude known published ancestry from --history (repeatable)')
    parser.add_argument('--show-paths', action='store_true', help='Show safe relative paths locally')
    args = parser.parse_args()
    if args.exclude and not args.history:
        parser.error('--exclude requires an explicit --history tip')
    audit = Audit(args.show_paths)
    try:
        if args.worktree:
            audit.worktree()
        elif args.index:
            audit.index()
        elif args.history is not None:
            audit.history(args.history, args.exclude)
        elif args.pr_metadata:
            if args.pr_metadata.stat().st_size > LIMIT:
                raise ValueError('Oversized PR metadata')
            pr = json.loads(args.pr_metadata.read_text())
            audit.check('PR metadata', (pr['title'] + '\n' + (pr.get('body') or '')).encode())
        elif args.identities:
            for key in ('GIT_AUTHOR_IDENT', 'GIT_COMMITTER_IDENT'):
                audit.check('commit identity', git('var', key))
        else:
            if args.commit_message.stat().st_size > LIMIT:
                raise ValueError('Oversized commit message')
            audit.check('commit message', args.commit_message.read_bytes())
    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError):
        parser.exit(1, 'Publication privacy check could not safely read its input\n')
    return audit.result()


if __name__ == '__main__':
    sys.exit(main())
