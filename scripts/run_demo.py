import argparse
import subprocess
import sys
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread


ORIGIN_HOST = "127.0.0.1"
ORIGIN_PORT = 8000


class DemoHandler(SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


class DemoServer(ThreadingHTTPServer):
    allow_reuse_address = False
    allow_reuse_port = False


def run_demo(proxy, proxy_port):
    with TemporaryDirectory(prefix="http-proxy-demo-") as directory:
        site = Path(directory) / "site"
        site.mkdir()
        (site / "index.html").write_text("Hello from the demo web server!\n", encoding="utf-8")

        handler = partial(DemoHandler, directory=str(site))
        try:
            server = DemoServer((ORIGIN_HOST, ORIGIN_PORT), handler)
        except OSError as error:
            raise OSError(f"Could not start the demo web server on {ORIGIN_HOST}:{ORIGIN_PORT}: {error}") from error

        with server:
            thread = Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                origin = f"http://{ORIGIN_HOST}:{ORIGIN_PORT}/"
                print(f"Local web server: {origin}", flush=True)
                print("Run twice in a separate PowerShell terminal:", flush=True)
                print(
                    "curl.exe --noproxy example.invalid -i "
                    f"-x http://127.0.0.1:{proxy_port} {origin}",
                    flush=True,
                )
                print("Type 'watch' or 'stats' in this window. Type 'quit' to stop the demo.\n", flush=True)
                return subprocess.run([str(proxy), "--port", str(proxy_port)], cwd=directory).returncode
            finally:
                server.shutdown()
                thread.join()


def main():
    parser = argparse.ArgumentParser(description="Run the proxy with a local demo web server.")
    parser.add_argument("proxy", type=Path, help="Path to the built proxy executable")
    parser.add_argument("--proxy-port", type=int, default=8081)
    parser.add_argument("--new-console", action="store_true")
    args = parser.parse_args()

    try:
        proxy = args.proxy.resolve(strict=True)
        if args.new_console:
            subprocess.Popen(
                [sys.executable, "-B", str(Path(__file__).resolve()), str(proxy), "--proxy-port", str(args.proxy_port)],
                creationflags=subprocess.CREATE_NEW_CONSOLE,
            )
            return 0

        result = run_demo(proxy, args.proxy_port)
    except OSError as error:
        print(f"Demo error: {error}", file=sys.stderr)
        result = 1
    except KeyboardInterrupt:
        return 130

    if result and not args.new_console and sys.stdin.isatty():
        input("Press Enter to close the demo window...")
    return result


if __name__ == "__main__":
    sys.exit(main())
