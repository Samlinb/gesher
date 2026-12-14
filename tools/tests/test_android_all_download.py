"""Real isolated HTTP controls for the pinned android-all acquisition boundary.

Tiny fixture bytes are never a usable framework jar or Java qualification.
"""
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
from pathlib import Path
import tempfile
import threading
import unittest
from unittest import mock

SPEC = importlib.util.spec_from_file_location('android_all_fetcher', Path(__file__).parents[1] / 'android_all.py')
ANDROID = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(ANDROID)
PAYLOAD = b'isolated verified android-all download fixture; never loaded\n'
DIGEST = hashlib.sha256(PAYLOAD).hexdigest()


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.requests.append(self.path)
        status, body, missing = self.server.replies[self.path]
        self.send_response(status)
        self.send_header('Content-Length', str(len(body) + missing))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


class AndroidAllDownloadTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.cache = self.root / 'cache'
        self.cache.mkdir()
        self.target = self.cache / ('android-all-' + ANDROID.VERSION + '.jar')
        self.server = self.enterContext(ThreadingHTTPServer(('127.0.0.1', 0), Handler))
        self.server.requests = []
        self.server.replies = {}
        worker = threading.Thread(target=self.server.serve_forever, kwargs={'poll_interval': 0.01})
        worker.start()
        self.addCleanup(worker.join)
        self.addCleanup(self.server.shutdown)
        origins = tuple(f'http://127.0.0.1:{self.server.server_port}/{name}'
                        for name in ('primary', 'alternate', 'mirror'))
        self.enterContext(mock.patch.object(ANDROID, 'ORIGINS', origins))
        self.enterContext(mock.patch.object(ANDROID, 'SHA256', DIGEST))
        self.enterContext(mock.patch.dict('os.environ', {'GESHER_ANDROID_ALL_CACHE': str(self.cache)}))
        self.paths = ['/' + name + '/' + ANDROID.ARTIFACT for name in ('primary', 'alternate', 'mirror')]
        for path in self.paths:
            self.server.replies[path] = (200, PAYLOAD, 0)

    def test_primary_success_then_verified_cache_uses_no_more_network(self):
        self.assertEqual(ANDROID.jar(), self.target)
        self.assertEqual(ANDROID.jar(), self.target)
        self.assertEqual(self.server.requests, self.paths[:1])
        self.assertEqual(self.target.read_bytes(), PAYLOAD)
        self.assertEqual(list(self.cache.iterdir()), [self.target])

    def test_primary_rate_limit_uses_alternate(self):
        self.server.replies[self.paths[0]] = (429, b'limited', 0)
        self.assertEqual(ANDROID.jar().read_bytes(), PAYLOAD)
        self.assertEqual(self.server.requests, self.paths[:2])

    def test_two_rate_limited_origins_use_mirror_then_cache(self):
        for path in self.paths[:2]:
            self.server.replies[path] = (429, b'limited', 0)
        self.assertEqual(ANDROID.jar().read_bytes(), PAYLOAD)
        self.assertEqual(ANDROID.jar().read_bytes(), PAYLOAD)
        self.assertEqual(self.server.requests, self.paths)
        self.assertEqual(list(self.cache.iterdir()), [self.target])

    def test_all_origins_fail_once_and_preserve_invalid_cache(self):
        self.target.write_bytes(b'stale cache')
        for path in self.paths:
            self.server.replies[path] = (429, b'limited', 0)
        with self.assertRaisesRegex(SystemExit, 'Cannot acquire verified'):
            ANDROID.jar()
        self.assertEqual(self.server.requests, self.paths)
        self.assertEqual(self.target.read_bytes(), b'stale cache')
        self.assertEqual(list(self.cache.iterdir()), [self.target])

    def test_wrong_primary_bytes_do_not_publish_or_try_mirrors(self):
        self.target.write_bytes(b'stale cache')
        self.server.replies[self.paths[0]] = (200, b'wrong primary', 0)
        with self.assertRaisesRegex(SystemExit, 'SHA-256 mismatch'):
            ANDROID.jar()
        self.assertEqual(self.server.requests, self.paths[:1])
        self.assertEqual(self.target.read_bytes(), b'stale cache')
        self.assertEqual(list(self.cache.iterdir()), [self.target])

    def test_wrong_mirror_bytes_do_not_replace_invalid_cache(self):
        self.target.write_bytes(b'stale cache')
        for path in self.paths[:2]:
            self.server.replies[path] = (429, b'limited', 0)
        self.server.replies[self.paths[2]] = (200, b'wrong mirror', 0)
        with self.assertRaisesRegex(SystemExit, 'SHA-256 mismatch'):
            ANDROID.jar()
        self.assertEqual(self.server.requests, self.paths)
        self.assertEqual(self.target.read_bytes(), b'stale cache')
        self.assertEqual(list(self.cache.iterdir()), [self.target])

    def test_interrupted_transfer_uses_next_verified_origin(self):
        self.server.replies[self.paths[0]] = (200, b'partial', 100)
        self.assertEqual(ANDROID.jar().read_bytes(), PAYLOAD)
        self.assertEqual(self.server.requests, self.paths[:2])
        self.assertEqual(list(self.cache.iterdir()), [self.target])

    def test_explicit_input_is_verified_without_network_or_cache_publication(self):
        explicit = self.root / 'explicit.jar'
        explicit.write_bytes(PAYLOAD)
        self.assertEqual(ANDROID.jar(explicit), explicit)
        explicit.write_bytes(b'wrong explicit')
        with self.assertRaisesRegex(SystemExit, 'SHA-256 is not android-all'):
            ANDROID.jar(explicit)
        self.assertFalse(self.server.requests)
        self.assertFalse(list(self.cache.iterdir()))


if __name__ == '__main__':
    unittest.main()
