"""The publication gate reads staged and historical bytes without logging them."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CHECKER = ROOT / 'scripts/check-publication.py'
PRE_PUSH = ROOT / '.githooks/pre-push'
SYNTHETIC_LAN = '.'.join(map(str, (192, 168, 77, 8)))
SYNTHETIC_TOKEN = 'ghp_' + 'Z' * 35 + 'Q'


class PublicationTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.repo = Path(folder.name)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
        self.env.update(GIT_CONFIG_NOSYSTEM='1', GIT_CONFIG_GLOBAL=os.devnull,
                        GIT_AUTHOR_NAME='Test project', GIT_AUTHOR_EMAIL='test@example.invalid',
                        GIT_COMMITTER_NAME='Test project', GIT_COMMITTER_EMAIL='test@example.invalid')
        self.git('init', '--quiet', '--template=')

    def git(self, *args):
        return subprocess.check_output(['git', *args], cwd=self.repo, env=self.env,
                                       stderr=subprocess.PIPE, text=True).strip()

    def check(self, *args):
        return subprocess.run([sys.executable, str(CHECKER), *args], cwd=self.repo, env=self.env,
                              capture_output=True, text=True)

    def test_index_and_history_use_git_objects_and_hide_matched_values(self):
        source = self.repo / 'example.txt'
        source.write_text('Address for documentation: 192.0.2.8\n')
        self.assertEqual(self.check('--worktree').returncode, 0)
        self.git('add', 'example.txt')
        self.git('commit', '-m', 'Clean base')
        base = self.git('rev-parse', 'HEAD')

        source.write_text(SYNTHETIC_LAN + '\n' + SYNTHETIC_TOKEN + '\n')
        self.git('add', 'example.txt')
        source.write_text('Documentation address: 192.0.2.8\n')
        staged = self.check('--index')
        self.assertEqual(staged.returncode, 1)
        self.assertIn('private-ipv4', staged.stderr)
        self.assertIn('access-token', staged.stderr)
        self.assertNotIn(SYNTHETIC_LAN, staged.stderr)
        self.assertNotIn(SYNTHETIC_TOKEN, staged.stderr)
        self.git('commit', '-m', 'Synthetic leak canary')
        self.git('add', 'example.txt')
        self.git('commit', '-m', 'Remove synthetic canary')
        self.assertEqual(self.check('--index').returncode, 0)
        self.assertEqual(self.check('--history', base).returncode, 0)
        self.assertEqual(self.check('--history', 'HEAD', '--exclude', base).returncode, 1)

        metadata = self.repo / 'pr.json'
        metadata.write_text('{"title": "Example", "body": "' + SYNTHETIC_TOKEN + '"}')
        self.assertEqual(self.check('--pr-metadata', str(metadata)).returncode, 1)

    def test_github_service_email_is_allowed_only_in_commit_committer_header(self):
        service_email = 'noreply' + '@' + 'github.com'
        self.env['GIT_COMMITTER_EMAIL'] = service_email
        self.git('commit', '--allow-empty', '-m', 'Merge a pull request')
        self.assertEqual(self.check('--history', 'HEAD').returncode, 0)

        self.git('commit', '--allow-empty', '-m', f'committer GitHub <{service_email}> 123 +0000')
        self.assertIn('email', self.check('--history', 'HEAD').stderr)

        self.git('reset', '--hard', 'HEAD^')
        self.env['GIT_AUTHOR_EMAIL'] = service_email
        self.git('commit', '--allow-empty', '-m', 'Unexpected author')
        self.assertIn('email', self.check('--history', 'HEAD').stderr)

    def test_pre_push_scans_incoming_history_and_falls_back_for_unknown_tips_and_tags(self):
        scripts = self.repo / 'scripts'
        scripts.mkdir()
        shutil.copyfile(CHECKER, scripts / CHECKER.name)

        def commit(message):
            self.git('commit', '--allow-empty', '-m', message)
            return self.git('rev-parse', 'HEAD')

        def push(*updates):
            return subprocess.run(['bash', str(PRE_PUSH)], cwd=self.repo, env=self.env,
                                  input='\n'.join(updates) + '\n', capture_output=True, text=True)

        base = commit('Initial snapshot')
        published = commit(SYNTHETIC_TOKEN)
        tip = commit('Clean incoming branch update')
        self.git('switch', '-c', 'side', base)
        side_published = commit(SYNTHETIC_LAN)
        side_tip = commit('Clean incoming side update')
        zero, unknown = '0' * len(tip), 'f' * len(tip)

        def update(oid, previous, branch='primary'):
            ref = f'refs/heads/{branch}'
            return f'{ref} {oid} {ref} {previous}'

        self.assertEqual(push(update(tip, published), update(side_tip, side_published, 'side')).returncode, 0)
        for previous in (zero, unknown, base):
            with self.subTest(previous=previous):
                self.assertIn('access-token', push(update(tip, previous)).stderr)
        self.assertIn('access-token', push(update(tip, published), update(side_tip, zero, 'side')).stderr)
        self.assertEqual(push(f'(delete) {zero} refs/heads/primary {published}').returncode, 0)

        self.git('tag', '-a', 'canary', base, '-m', SYNTHETIC_TOKEN)
        tag = self.git('rev-parse', 'refs/tags/canary')
        result = push(f'refs/tags/canary {tag} refs/tags/canary {zero}')
        self.assertIn('access-token', result.stderr)
        self.assertNotIn(SYNTHETIC_TOKEN, result.stderr)

    def test_ui_artwork_images_require_magic_headers_location_and_clean_metadata(self):
        www = self.repo / 'main/www'
        www.mkdir(parents=True)
        (self.repo / 'docs').mkdir()
        valid_images = {
            'art.png': b'\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR',
            'photo.jpg': b'\xff\xd8\xff\xe0\x00\x10JFIF\x00',
            'spray.webp': b'RIFF\x18\x00\x00\x00WEBPVP8 \x00',
        }
        for name, payload in valid_images.items():
            (www / name).write_bytes(payload)
        self.assertEqual(self.check('--worktree').returncode, 0)
        self.git('add', 'main/www')
        self.assertEqual(self.check('--index').returncode, 0)

        (www / 'leak.png').write_bytes(valid_images['art.png'] + SYNTHETIC_TOKEN.encode())
        leak = self.check('--worktree')
        self.assertEqual(leak.returncode, 1)
        self.assertIn('access-token', leak.stderr)
        self.assertNotIn(SYNTHETIC_TOKEN, leak.stderr)
        (www / 'leak.png').unlink()

        (www / 'fake.png').write_bytes(b'NOTPNG\x00\x01\x02')
        fake = self.check('--worktree')
        self.assertEqual(fake.returncode, 1)
        self.assertIn('binary-or-oversize', fake.stderr)
        (www / 'fake.png').unlink()

        (self.repo / 'docs/pic.png').write_bytes(valid_images['art.png'])
        outside = self.check('--worktree')
        self.assertEqual(outside.returncode, 1)
        self.assertIn('binary-or-oversize', outside.stderr)


if __name__ == '__main__':
    unittest.main()
