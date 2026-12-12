"""Exercise the native libcurl transfer with an isolated local file index."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from threading import Thread
from urllib.parse import urlsplit
import subprocess
import sys


class Files(BaseHTTPRequestHandler):
    def do_GET(self):
        path = urlsplit(self.path).path
        payload = bytearray(512)
        payload[:8] = b"\x7fPKG\x80\x00\x00\x01"
        payload[24:32] = len(payload).to_bytes(8, "big")
        code = 200
        if path == "/":
            payload = b"""<a href="Demo%20Disc.ISO">Play</a><a href='Update.pkg'>Install</a>
                <a href="Demo%20Disc.ISO">dup</a><a href="http://other/Bad.iso">evil</a>
                <a href="../x.iso">up</a><a href="..%2Fbad.iso">escape</a>
                <a href="bad%00name.iso">zero</a><a href="key.rap">license</a>"""
        elif path == "/Demo%20Disc.ISO":
            payload = bytearray(1048576)
            payload[0x8001:0x8006] = b"CD001"
        elif path == "/too-large/":
            payload = b"x" * (512 * 1024 + 1)
        elif path == "/partial":
            code = 206
        elif path == "/wrong-platform":
            payload[7] = 2
        elif path == "/wrong-size":
            payload[31] = 5
        elif path == "/web":
            payload = b"<html>sign in</html>" * 100
        elif path == "/empty":
            payload = b""
        elif path == "/missing":
            code = 404
        elif path == "/redirect":
            code = 302
        self.send_response(code)
        if path == "/redirect":
            self.send_header("Location", "/Update.pkg")
        if path != "/no-size":
            self.send_header("Content-Length", str(6 << 30 if path == "/large" else len(payload)))
        self.end_headers()
        try:
            self.wfile.write(payload[:150] if path == "/truncated" else payload)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def log_message(self, *args):
        pass


with ThreadingHTTPServer(("127.0.0.1", 0), Files) as server:
    Thread(target=server.serve_forever, daemon=True).start()
    try:
        subprocess.run([sys.argv[1], f"127.0.0.1:{server.server_port}"], check=True, timeout=30)
    finally:
        server.shutdown()
