"""Local HTTP integration checks for a console linked with libcurl."""
import argparse
import http.server
import pathlib
import subprocess
import tempfile
import threading
import time


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        if self.path == "/slow":
            time.sleep(0.15)
        self.send_response({"/redirect": 302, "/missing": 404, "/error": 500, "/partial": 503}.get(self.path, 200))
        if self.path == "/redirect":
            self.send_header("Location", "/")
        if self.path == "/partial":
            self.send_header("Content-Length", "200")
        self.end_headers()
        try:
            self.wfile.write(b"get-response")
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        self.send_response(200)
        self.end_headers()
        self.wfile.write(self.headers.get("X-Test", "").encode() + b":" + body)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("console", type=pathlib.Path)
    args = parser.parse_args()
    console = args.console.resolve()
    root = pathlib.Path(__file__).resolve().parents[1]
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = "http://127.0.0.1:" + str(server.server_port)
    cases = [
        (f'a.get(1000,"{base}/{path}",Done); a.wait();', 'ok && text=="get-response"', status)
        for path, status in (("", 200), ("redirect", 302), ("missing", 404), ("error", 500))
    ] + [
        (f'a.add_header("X-Test","header"); a.post(1000,"{base}/","payload",Done); a.wait();',
         'ok && text=="header:payload"', 200),
        (f'a.get(1000,"{base}/partial",Done); a.wait();', '!ok', 503),
        ('a.get(1000,"file:///not-http",Done); a.wait();', '!ok', 0),
        (f'a.get(10,"{base}/slow",Done); a.wait(); while(!done) {{ sleep(0); system.async_poll(); }}', '!ok', 0),
        (f'a.get(1000,"{base}/slow",Done); while(!done) {{ system.async_poll(); sleep(0); }}',
         'ok && text=="get-response"', 200),
    ]
    invalid = [
        ('"bad\\nname","x"', 'name'),
        ('"bad name","x"', 'name'),
        ('"X-Test","a\\rb"', 'value'),
        ('"X-Test","a\\nb"', 'value'),
    ]
    try:
        with tempfile.TemporaryDirectory(prefix="neo-http-") as folder:
            for i, (request, expected, status) in enumerate(cases):
                script = pathlib.Path(folder) / f"case{i}.nc"
                script.write_text('import system; bool passed=false; bool done=false; '
                    'AsyncRequest a=system.async_create(); '
                    f'void Done(bool ok,string text){{passed=({expected}) && a.status_code()=={status}; done=true;}} '
                    f'{request} print(passed && a.status_code()=={status});', encoding="utf-8")
                result = subprocess.run([str(console), "--file", str(script)], cwd=root / "Samples/neocore",
                                        capture_output=True, text=True, timeout=10)
                if result.returncode or result.stdout.strip() != "true":
                    raise RuntimeError(f"case {i}: {result.returncode}\n{result.stdout}\n{result.stderr}")
            for arguments, field in invalid:
                script = pathlib.Path(folder) / "invalid.nc"
                script.write_text('import system; AsyncRequest a=system.async_create(); '
                    f'a.add_header({arguments}); print("accepted");', encoding="utf-8")
                result = subprocess.run([str(console), "--file", str(script)], cwd=root / "Samples/neocore",
                                        capture_output=True, text=True, timeout=10)
                if (result.returncode == 0 or "accepted" in result.stdout or
                        f"AsyncRequest.add_header: invalid HTTP header {field}" not in result.stdout + result.stderr):
                    raise RuntimeError(f"invalid {field}: {result.returncode}\n{result.stdout}\n{result.stderr}")
        print(f"HTTP console: {len(cases) + len(invalid)} cases passed")
    finally:
        server.shutdown()
        server.server_close()


if __name__ == "__main__":
    main()
