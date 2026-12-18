from concurrent.futures import ThreadPoolExecutor
from http.client import HTTPConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import socket
import subprocess
from tempfile import TemporaryDirectory
from threading import Event, Thread
from time import monotonic, sleep
import unittest


LOCALHOST = "127.0.0.1"
TEST_PAGE = b"Hello from the test web server!\n"
DEFAULT_PROXY_EXE = Path(__file__).resolve().parents[1] / "build" / "http_proxy.exe"
REQUEST_TIMEOUT = 5


class TestPageHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        self.reply(TEST_PAGE)

    def do_HEAD(self):
        self.reply(TEST_PAGE)

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        self.reply(body, request_body=body)

    def reply(self, body, *, request_body=b""):
        self.server.requests.append((self.command, self.path, request_body))
        if self.path == "/slow":
            self.server.slow_started.set()
            if not self.server.release_slow.wait(2 * REQUEST_TIMEOUT):
                self.send_error(500, "Test did not release the delayed response")
                return
            if self.server.withhold_slow_response:
                return

        status, headers = self.server.responses.get(self.path, (200, {}))
        self.send_response(status)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        for name, value in headers.items():
            self.send_header(name, value)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def log_message(self, format, *args):
        pass


class ProxyTest(unittest.TestCase):
    def setUp(self):
        self.executable = Path(os.environ.get("HTTP_PROXY_EXE", DEFAULT_PROXY_EXE)).resolve()
        self.assertTrue(self.executable.is_file(), f"Build http_proxy.exe first: {self.executable}")

        work = TemporaryDirectory(prefix="http-proxy-test-")
        self.addCleanup(work.cleanup)
        self.work_dir = Path(work.name)
        self.console_log = self.work_dir / "console.log"
        self.request_log = self.work_dir / "proxy.log"
        self.blocklist = self.work_dir / "blocked.txt"

        self.origin = ThreadingHTTPServer((LOCALHOST, 0), TestPageHandler)
        self.origin.requests = []
        self.origin.responses = {}
        self.origin.slow_started = Event()
        self.origin.release_slow = Event()
        self.origin.withhold_slow_response = False
        self.addCleanup(self.origin.server_close)
        server_thread = Thread(target=self.origin.serve_forever, args=(0.05,), daemon=True)
        server_thread.start()
        self.addCleanup(server_thread.join, REQUEST_TIMEOUT)
        self.addCleanup(self.origin.shutdown)
        self.origin_url = f"http://{LOCALHOST}:{self.origin.server_port}/"

        self.proxy = None
        self.addCleanup(self.stop_proxy)
        self.addCleanup(self.origin.release_slow.set)
        self.start_proxy()

    def start_proxy(self, timeout=10):
        with socket.socket() as port_probe:
            port_probe.bind((LOCALHOST, 0))
            self.proxy_port = port_probe.getsockname()[1]

        with self.console_log.open("wb") as output:
            self.proxy = subprocess.Popen(
                [str(self.executable), "--port", str(self.proxy_port), "--timeout", str(timeout)],
                cwd=self.work_dir,
                stdin=subprocess.PIPE,
                stdout=output,
                stderr=subprocess.STDOUT,
                text=True,
                creationflags=subprocess.CREATE_NO_WINDOW,
            )
        self.wait_for_text(self.console_log, f"Listening on {LOCALHOST}:{self.proxy_port}")

    def stop_proxy(self):
        if self.proxy is None:
            return
        proxy = self.proxy
        self.proxy = None
        try:
            proxy.communicate(input="quit\n" if proxy.poll() is None else None, timeout=REQUEST_TIMEOUT)
        except subprocess.TimeoutExpired:
            proxy.kill()
            proxy.communicate()
            self.fail("Proxy did not stop after quit")

    def wait_for_text(self, path, expected, offset=0):
        deadline = monotonic() + REQUEST_TIMEOUT
        while True:
            output = path.read_text(encoding="utf-8", errors="replace")[offset:]
            if expected in output:
                return output
            if self.proxy.poll() is not None or monotonic() >= deadline:
                self.fail(f"Expected {expected!r} in {path.name}. Got:\n{output}")
            sleep(0.02)

    def command(self, text, expected):
        offset = len(self.console_log.read_text(encoding="utf-8", errors="replace"))
        self.proxy.stdin.write(text + "\n")
        self.proxy.stdin.flush()
        self.wait_for_text(self.console_log, expected, offset)

    def request(self, method, url, *, body=None, headers=None):
        connection = HTTPConnection(LOCALHOST, self.proxy_port, timeout=REQUEST_TIMEOUT)
        try:
            connection.request(method, url, body=body, headers=headers or {})
            response = connection.getresponse()
            return response.status, response.headers, response.read()
        finally:
            connection.close()

    def get_page(self, path="", *, headers=None):
        return self.request("GET", self.origin_url + path, headers=headers)

    def test_proxy_returns_page(self):
        status, _, body = self.get_page()

        self.assertEqual(status, 200)
        self.assertEqual(body, TEST_PAGE)

    def test_second_request_uses_cache(self):
        _, first_headers, _ = self.get_page()
        _, second_headers, _ = self.get_page()

        self.assertIsNone(first_headers.get("Age"))
        self.assertIsNotNone(second_headers.get("Age"))
        self.assertEqual(self.origin.requests, [("GET", "/", b"")])

    def test_forwards_head_and_content_length(self):
        status, headers, _ = self.request("HEAD", self.origin_url)

        self.assertEqual(status, 200)
        self.assertEqual(headers.get("Content-Length"), str(len(TEST_PAGE)))
        self.assertEqual(self.origin.requests, [("HEAD", "/", b"")])

    def test_forwards_post_body(self):
        payload = b"message=hello"
        status, _, body = self.request("POST", self.origin_url, body=payload)

        self.assertEqual(status, 200)
        self.assertEqual(body, payload)
        self.assertEqual(self.origin.requests, [("POST", "/", payload)])

    def test_cache_keeps_query_values_separate(self):
        self.get_page("?lang=ru")
        _, other_headers, _ = self.get_page("?lang=en")
        _, repeated_headers, _ = self.get_page("?lang=ru")

        self.assertIsNone(other_headers.get("Age"))
        self.assertIsNotNone(repeated_headers.get("Age"))
        self.assertEqual(self.origin.requests, [("GET", "/?lang=ru", b""), ("GET", "/?lang=en", b"")])

    def test_cache_normalizes_scheme_and_empty_path(self):
        alternate_url = self.origin_url.rstrip("/").replace("http://", "HTTP://", 1)
        status, _, _ = self.request("GET", alternate_url)
        _, repeated_headers, _ = self.get_page()

        self.assertEqual(status, 200)
        self.assertIsNotNone(repeated_headers.get("Age"))
        self.assertEqual(self.origin.requests, [("GET", "/", b"")])

    def test_request_headers_can_bypass_existing_cache(self):
        self.get_page()
        bypass_headers = (
            {"Cache-Control": "no-cache"},
            {"Authorization": "Bearer test"},
            {"Cookie": "session=test"},
            {"Range": "bytes=0-1"},
        )
        for headers in bypass_headers:
            with self.subTest(headers=headers):
                status, response_headers, _ = self.get_page(headers=headers)
                self.assertEqual(status, 200)
                self.assertIsNone(response_headers.get("Age"))

        _, cached_headers, _ = self.get_page()
        self.assertIsNotNone(cached_headers.get("Age"))
        self.assertEqual(len(self.origin.requests), 1 + len(bypass_headers))

    def test_responses_with_cache_restrictions_are_not_stored(self):
        responses = {
            "no-store": {"Cache-Control": "no-store"},
            "private": {"Cache-Control": "private"},
            "vary": {"Vary": "Accept-Language"},
            "set-cookie": {"Set-Cookie": "session=test"},
        }
        for path, headers in responses.items():
            with self.subTest(path=path):
                self.origin.responses["/" + path] = (200, headers)
                self.get_page(path)
                status, second_headers, _ = self.get_page(path)

                self.assertEqual(status, 200)
                self.assertIsNone(second_headers.get("Age"))
                self.assertEqual(self.origin.requests.count(("GET", "/" + path, b"")), 2)

    def test_already_stale_response_is_not_stored(self):
        self.origin.responses["/"] = (200, {"Cache-Control": "max-age=10", "Age": "10"})
        self.get_page()
        status, _, _ = self.get_page()

        self.assertEqual(status, 200)
        self.assertEqual(self.origin.requests.count(("GET", "/", b"")), 2)

    def test_cache_refetches_page_after_max_age(self):
        max_age = 2
        self.origin.responses["/"] = (200, {"Cache-Control": f"max-age={max_age}"})
        self.get_page()
        _, cached_headers, _ = self.get_page()
        self.assertIsNotNone(cached_headers.get("Age"))

        sleep(max_age)
        status, refreshed_headers, _ = self.get_page()

        self.assertEqual(status, 200)
        self.assertIsNone(refreshed_headers.get("Age"))
        self.assertEqual(self.origin.requests.count(("GET", "/", b"")), 2)

    def test_error_response_from_origin_is_forwarded_without_caching(self):
        self.origin.responses["/"] = (404, {})
        first_status, _, first_body = self.get_page()
        second_status, _, _ = self.get_page()

        self.assertEqual((first_status, second_status), (404, 404))
        self.assertEqual(first_body, TEST_PAGE)
        self.assertEqual(self.origin.requests.count(("GET", "/", b"")), 2)

    def test_cache_clear_refetches_page(self):
        self.get_page()
        self.command("cache list", self.origin_url)
        self.command("cache clear", "Cache cleared.")
        self.command("cache list", "Cache is empty.")
        _, headers, _ = self.get_page()

        self.assertIsNone(headers.get("Age"))
        self.assertEqual(self.origin.requests.count(("GET", "/", b"")), 2)

    def test_cache_clear_discards_result_from_pending_fetch(self):
        with ThreadPoolExecutor(max_workers=1) as worker:
            pending = worker.submit(self.get_page, "slow")
            try:
                self.assertTrue(self.origin.slow_started.wait(REQUEST_TIMEOUT))
                self.command("cache clear", "Cache cleared.")
            finally:
                self.origin.release_slow.set()
            self.assertEqual(pending.result(timeout=REQUEST_TIMEOUT)[0], 200)

        _, headers, _ = self.get_page("slow")
        self.assertIsNone(headers.get("Age"))
        self.assertEqual(self.origin.requests.count(("GET", "/slow", b"")), 2)

    def test_post_invalidates_only_the_modified_url(self):
        self.get_page("changed")
        self.get_page("other")
        status, _, _ = self.request("POST", self.origin_url + "changed", body=b"new value")

        _, changed_headers, _ = self.get_page("changed")
        _, other_headers, _ = self.get_page("other")

        self.assertEqual(status, 200)
        self.assertIsNone(changed_headers.get("Age"))
        self.assertIsNotNone(other_headers.get("Age"))

    def test_empty_blocklist_is_created_on_startup(self):
        self.command("block list", "Blocklist is empty.")

        self.assertEqual(self.blocklist.read_text(encoding="utf-8"), "")

    def test_blocked_destination_cannot_read_cached_response(self):
        self.get_page()
        self.command(f"block add {LOCALHOST}", "Domain added to blocklist.")
        status, _, body = self.get_page()

        self.assertEqual(status, 403)
        self.assertIn(b"Access Denied", body)
        self.assertEqual(self.origin.requests, [("GET", "/", b"")])

    def test_blocking_domain_also_blocks_subdomain(self):
        self.command("block add example.invalid", "Domain added to blocklist.")
        for host in ("example.invalid", "sub.example.invalid"):
            with self.subTest(host=host):
                status, _, _ = self.request("GET", f"http://{host}/")
                self.assertEqual(status, 403)

    def test_block_remove_reopens_access(self):
        self.command(f"block add {LOCALHOST}", "Domain added to blocklist.")
        self.assertEqual(self.get_page()[0], 403)
        self.command(f"block remove {LOCALHOST}", "Domain removed from blocklist.")

        self.assertEqual(self.get_page()[0], 200)
        self.assertEqual(self.blocklist.read_text(encoding="utf-8"), "")

    def test_blocklist_survives_proxy_restart(self):
        self.command(f"block add {LOCALHOST}", "Domain added to blocklist.")
        self.stop_proxy()
        self.start_proxy()

        self.command("block list", LOCALHOST)
        self.assertEqual(self.get_page()[0], 403)
        self.assertEqual(self.blocklist.read_text(encoding="utf-8").splitlines(), [LOCALHOST])

    def test_request_with_relative_url_returns_bad_request(self):
        status, _, _ = self.request("GET", "/")

        self.assertEqual(status, 400)
        self.assertEqual(self.origin.requests, [])

    def test_https_target_is_rejected(self):
        https_url = self.origin_url.replace("http://", "https://", 1)
        status, _, _ = self.request("GET", https_url)

        self.assertEqual(status, 501)
        self.assertEqual(self.origin.requests, [])

    def test_unsupported_expectation_returns_417(self):
        status, _, _ = self.get_page(headers={"Expect": "unsupported"})

        self.assertEqual(status, 417)
        self.assertEqual(self.origin.requests, [])

    def test_unavailable_origin_returns_bad_gateway(self):
        with socket.socket() as inactive_socket:
            inactive_socket.bind((LOCALHOST, 0))
            origin_port = inactive_socket.getsockname()[1]
            status, _, _ = self.request("GET", f"http://{LOCALHOST}:{origin_port}/")

        self.assertEqual(status, 502)

    def test_slow_origin_returns_gateway_timeout(self):
        self.stop_proxy()
        self.start_proxy(timeout=1)
        self.origin.withhold_slow_response = True

        try:
            status, _, _ = self.get_page("slow")
        finally:
            self.origin.release_slow.set()

        self.assertTrue(self.origin.slow_started.is_set())
        self.assertEqual(status, 504)

    def test_slow_connection_does_not_block_another_client(self):
        with ThreadPoolExecutor(max_workers=1) as worker:
            slow = worker.submit(self.get_page, "slow")
            try:
                self.assertTrue(self.origin.slow_started.wait(REQUEST_TIMEOUT))
                self.assertEqual(self.get_page("fast")[0], 200)
                self.assertFalse(slow.done())
            finally:
                self.origin.release_slow.set()
            self.assertEqual(slow.result(timeout=REQUEST_TIMEOUT)[0], 200)

    def test_proxy_log_records_miss_hit_and_blocked(self):
        self.get_page()
        self.get_page()
        self.command(f"block add {LOCALHOST}", "Domain added to blocklist.")
        self.assertEqual(self.get_page()[0], 403)

        for result, status in (("MISS", 200), ("HIT", 200), ("BLOCKED", 403)):
            with self.subTest(result=result):
                self.wait_for_text(self.request_log, f"GET {self.origin_url} {result} {status} ")

    def test_stats_counts_request_results(self):
        self.get_page()
        self.get_page()
        self.wait_for_text(self.request_log, " MISS 200 ")
        self.wait_for_text(self.request_log, " HIT 200 ")

        self.command("stats", "Requests: 2 | HIT: 1 (50.0%) | MISS: 1 | BLOCKED: 0 | ERROR: 0")

    def test_watch_prints_new_log_records(self):
        self.command("watch", "Watch mode.")
        self.get_page()

        self.wait_for_text(self.console_log, f"GET {self.origin_url} MISS 200")
        self.command("", "> ")


if __name__ == "__main__":
    unittest.main()
