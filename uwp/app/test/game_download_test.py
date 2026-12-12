"""Exercise the native libcurl transfer with an isolated local file index."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from threading import Thread
from urllib.parse import urlsplit
import subprocess
import sys
import io
import random
import zipfile


class Unseekable(io.BytesIO):
    def seek(self, *args):
        raise io.UnsupportedOperation()


def zipped(path):
    storage = Unseekable() if path == "/streamed.zip" else io.BytesIO()
    method = zipfile.ZIP_STORED if path == "/stored.zip" else zipfile.ZIP_DEFLATED
    with zipfile.ZipFile(storage, "w", compression=method) as archive:
        if path == "/stored.zip":
            archive.writestr("Game/", b"")
            archive.writestr("Game/README.txt", b"test")
        if path == "/text.zip":
            archive.writestr("README.txt", bytes(4096))
        else:
            disc = bytearray(random.Random(3).randbytes(1024 * 1024)) if path == "/full.zip" else bytearray(1048576)
            disc[0x8001:0x8006] = b"CD001"
            disc[-1] = 87
            with archive.open("Game/disc.ISO", "w", force_zip64=path in ("/zip64.zip", "/streamed.zip")) as f:
                f.write(disc)
            if path == "/multi.zip":
                archive.writestr("second.iso", disc)
    data = bytearray(storage.getvalue())
    if path == "/badcrc.zip":
        data[data.index(b"PK\x01\x02") + 16] ^= 1
    if path == "/damaged.zip":
        data = data[:-28]
    return data


class Files(BaseHTTPRequestHandler):
    def do_GET(self):
        path = urlsplit(self.path).path
        payload = bytearray(512)
        payload[:8] = b"\x7fPKG\x80\x00\x00\x01"
        payload[24:32] = len(payload).to_bytes(8, "big")
        code = 200
        if path.endswith(".zip"):
            payload = zipped(path)
        elif path == "/":
            payload = b"""<a href="Demo%20Disc.ISO">Play</a><a href='Update.pkg'>Install</a>
                <a href="Demo%20Disc.dkey">own</a><a href="Other.key">unrelated</a>
                <a href="Demo%20Disc.ISO">dup</a><a href="http://other/Bad.iso">evil</a>
                <a href="../x.iso">up</a><a href="..%2Fbad.iso">escape</a>
                <a href="bad%00name.iso">zero</a><a href="key.rap">license</a>"""
        elif path == "/Demo%20Disc.dkey":
            payload = b"00112233445566778899AABBCCDDEEFF\r\n"
        elif path == "/invalid.key":
            payload = b"x" * 32
        elif path == "/oversize.key":
            payload = b"x" * 256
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
