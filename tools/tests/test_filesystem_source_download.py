"""Isolated transport tests; fixture bytes are never extracted or built."""
import contextlib
import errno
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import io
import json
from pathlib import Path
import ssl
import tempfile
import threading
import unittest
from unittest import mock
import urllib.error
import urllib.request


SPEC = importlib.util.spec_from_file_location(
    "filesystem_builder", Path(__file__).parents[1] / "filesystem-tools" / "build.py")
BUILD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BUILD)
PAYLOAD = b"isolated authenticated source transport fixture\n"


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.requests += 1
        replies = self.server.replies
        status, body = replies.pop(0) if len(replies) > 1 else replies[0]
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


class FilesystemSourceDownload(unittest.TestCase):
    def setUp(self):
        self.cache = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.source = json.loads(BUILD.MANIFEST.read_text(encoding="utf-8"))["packages"][0].copy()
        # Preserve the real pinned request, but authenticate only isolated fixture bytes.
        self.source.update(bytes=len(PAYLOAD), sha256=hashlib.sha256(PAYLOAD).hexdigest())
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.requests = 0
        self.server.replies = [(200, PAYLOAD)]
        self.thread = threading.Thread(
            target=lambda: self.server.serve_forever(poll_interval=0.01), daemon=True)
        self.thread.start()
        self.addCleanup(self.close_server)
        self.real_urlopen = urllib.request.urlopen
        self.transport_errors = []
        self.secure_response = True
        self.urlopen = self.enterContext(mock.patch.object(
            BUILD.urllib.request, "urlopen", side_effect=self.transport))
        self.sleep = self.enterContext(mock.patch.object(BUILD.time, "sleep"))
        self.enterContext(contextlib.redirect_stderr(io.StringIO()))

    def close_server(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=2)

    def transport(self, request, timeout):
        self.assertEqual(request.full_url, self.source["url"])
        self.assertEqual(request.get_header("User-agent"), "Gesher-source-builder/1")
        self.assertEqual(timeout, 120)
        if self.transport_errors:
            raise self.transport_errors.pop(0)
        response = self.real_urlopen(
            f"http://127.0.0.1:{self.server.server_port}/source", timeout=timeout)
        # Only the test transport substitutes HTTP for the production HTTPS connection.
        # Production still receives its original pinned request and checks the final URL.
        response.url = request.full_url if self.secure_response else "http://insecure.invalid/source"
        return response

    def fetch(self):
        return BUILD.fetch(self.cache, self.source)

    def assert_unpublished(self):
        self.assertEqual(list(self.cache.iterdir()), [])

    def test_success_keeps_pinned_request_and_authenticates_before_publication(self):
        path = self.fetch()
        self.assertEqual(path.read_bytes(), PAYLOAD)
        self.assertEqual(list(self.cache.iterdir()), [path])
        self.assertEqual(self.urlopen.call_count, 1)
        self.sleep.assert_not_called()

    def test_transient_http_statuses_then_real_success(self):
        for status in (500, 502, 503, 504):
            with self.subTest(status=status):
                self.server.replies = [(status, b"unavailable"), (200, PAYLOAD)]
                before = self.server.requests
                path = self.fetch()
                self.assertEqual(path.read_bytes(), PAYLOAD)
                self.assertEqual(self.server.requests - before, 2)
                path.unlink()
        self.assertEqual(self.sleep.call_args_list, [mock.call(1)] * 4)

    def test_observed_network_unreachable_then_real_success(self):
        self.transport_errors = [urllib.error.URLError(OSError(errno.ENETUNREACH, "isolated unreachable"))]
        self.assertEqual(self.fetch().read_bytes(), PAYLOAD)
        self.assertEqual(self.urlopen.call_count, 2)
        self.assertEqual(self.server.requests, 1)
        self.sleep.assert_called_once_with(1)

    def test_exhausted_retries_preserve_failure_and_publish_nothing(self):
        self.server.replies = [(503, b"unavailable")]
        with self.assertRaises(urllib.error.HTTPError) as caught:
            self.fetch()
        self.assertEqual(caught.exception.code, 503)
        caught.exception.close()
        self.assertEqual(self.server.requests, 4)
        self.assertEqual(self.sleep.call_args_list, [mock.call(1), mock.call(2), mock.call(4)])
        self.assert_unpublished()

    def test_partial_failed_attempt_is_removed_before_retry(self):
        error = urllib.error.URLError(OSError(errno.ENETUNREACH, "isolated interrupted stream"))

        class InterruptedResponse(io.BytesIO):
            url = self.source["url"]

            def read(self, size=-1):
                if self.tell():
                    raise error
                return super().read(7)

        first = InterruptedResponse(PAYLOAD)
        calls = 0

        def interrupted_then_real(request, timeout):
            nonlocal calls
            calls += 1
            return first if calls == 1 else self.transport(request, timeout)

        self.urlopen.side_effect = interrupted_then_real
        path = self.fetch()
        self.assertTrue(first.closed)
        self.assertEqual(path.read_bytes(), PAYLOAD)
        self.assertEqual(list(self.cache.iterdir()), [path])
        self.assertEqual(calls, 2)
        self.sleep.assert_called_once_with(1)

    def test_permanent_http_statuses_do_not_retry(self):
        for status in (401, 403, 404):
            with self.subTest(status=status):
                self.server.replies = [(status, b"denied")]
                before = self.server.requests
                with self.assertRaises(urllib.error.HTTPError) as caught:
                    self.fetch()
                self.assertEqual(caught.exception.code, status)
                caught.exception.close()
                self.assertEqual(self.server.requests - before, 1)
                self.assert_unpublished()
        self.sleep.assert_not_called()

    def test_unclassified_network_and_certificate_errors_do_not_retry(self):
        for reason in ("malformed transport", OSError(errno.EACCES, "denied"),
                       ssl.SSLCertVerificationError("untrusted fixture certificate")):
            with self.subTest(reason=reason):
                error = urllib.error.URLError(reason)
                self.transport_errors = [error]
                before = self.urlopen.call_count
                with self.assertRaises(urllib.error.URLError) as caught:
                    self.fetch()
                self.assertIs(caught.exception, error)
                self.assertEqual(self.urlopen.call_count - before, 1)
                self.assert_unpublished()
        self.sleep.assert_not_called()

    def test_digest_and_length_mismatches_do_not_retry_or_publish(self):
        for body, message in ((b"x" * len(PAYLOAD), "SHA256"), (PAYLOAD[:-1], "length")):
            with self.subTest(message=message):
                self.server.replies = [(200, body)]
                before = self.server.requests
                with self.assertRaisesRegex(RuntimeError, message):
                    self.fetch()
                self.assertEqual(self.server.requests - before, 1)
                self.assert_unpublished()
        self.sleep.assert_not_called()

    def test_insecure_redirect_is_not_retried(self):
        self.secure_response = False
        with self.assertRaisesRegex(RuntimeError, "left HTTPS"):
            self.fetch()
        self.assertEqual(self.server.requests, 1)
        self.sleep.assert_not_called()
        self.assert_unpublished()

    def test_valid_and_corrupt_cache_never_trigger_download(self):
        path = self.cache / self.source["filename"]
        path.write_bytes(PAYLOAD)
        self.assertEqual(self.fetch(), path)
        path.write_bytes(b"x" * len(PAYLOAD))
        with self.assertRaisesRegex(RuntimeError, "SHA256"):
            self.fetch()
        self.assertEqual(path.read_bytes(), b"x" * len(PAYLOAD))
        self.urlopen.assert_not_called()
        self.sleep.assert_not_called()


if __name__ == "__main__":
    unittest.main()
