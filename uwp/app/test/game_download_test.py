"""Exercise the native libcurl transfer with an isolated local file index."""
from collections import Counter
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
    attempts = Counter()

    def do_GET(self):
        path = urlsplit(self.path).path
        self.attempts[path] += 1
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
        elif path == "/addons/":
            cid = "UP9000-BCUS12345_00-TESTCONTENT0000"
            payload = f"""<a href="{cid}1.PKG">plain listing</a>
                <a href="{cid}1.RAP">own</a><a href="{cid}1.RAP">same</a>
                <a href="Ambiguous.pkg" data-ps3-content="{cid}2">two licenses</a>
                <a href="{cid}2.rap">one</a><a href="{cid}2.RAP">two</a>
                <a href="Invalid.pkg" data-ps3-content="{cid}10">bad ID</a>
                <a href="Remote.pkg" data-ps3-content="{cid}3">no local license</a>
                <a href="https://elsewhere.invalid/{cid}3.rap">offsite</a>
                <a href="//elsewhere.invalid/{cid}3.rap">offsite</a>
                <a href="..%2f{cid}3.rap">escaped</a>
                <a href="..%5C{cid}3.rap">escaped</a>
                <a href="{cid}3.rap?query">query</a>
                <a href="Demo.iso" data-ps3-content="{cid}1">disc</a>""".encode()
        elif path == "/licenses/":
            payload = b'<a href="UP9000-BCUS12345_00-TESTCONTENT00001.rap">license only</a>'
        elif path == "/selected/":
            cid = "UP9000-BCUS12345_00-TESTCONTENT0000"
            payload = f"""<a href="{cid}1.rap" data-ps3-license="{cid}1">valid</a>
                <a href="{cid}1.rap" data-ps3-license="{cid}1">repeat</a>
                <a href="{cid}2.rap" data-ps3-license="{cid}2">duplicate</a>
                <a href="{cid}2.RAP" data-ps3-license="{cid}2">second</a>
                <a href="{cid}3.rap" data-ps3-license="{cid}4">mismatch</a>
                <a href="{cid}4.rap" data-ps3-license="{cid}4">matches package</a>
                <a href="Paired.pkg" data-ps3-content="{cid}4">paired</a>
                <a href="{cid}5.rap" data-ps3-license="{cid}5">ambiguous package</a>
                <a href="First.pkg" data-ps3-content="{cid}5">ambiguous</a>
                <a href="Second.pkg" data-ps3-content="{cid}5">ambiguous</a>
                <a href="//elsewhere.invalid/{cid}6.rap" data-ps3-license="{cid}6">offsite</a>
                <a href="http://10.0.0.1/{cid}6.rap" data-ps3-license="{cid}6">other host</a>
                <a href="..%2F{cid}6.rap" data-ps3-license="{cid}6">escape</a>
                <a href="{cid}6%2Erap" data-ps3-license="{cid}6">encoded</a>
                <a href="{cid}7.rap" data-ps3-license="{cid}7">redirect</a>""".encode()
        elif path == "/collection/":
            ids = [f"UP9000-BCUS12345_00-{i:016d}" for i in range(513)]
            payload = "".join(f'<a href="{cid}.rap" data-ps3-license="{cid}">x</a>' for cid in ids).encode()
        elif path.startswith("/selected/") and path.endswith("7.rap"):
            code = 302
        elif path.startswith("/selected/") and path.endswith("1.rap"):
            payload = bytes(16)
        elif path.endswith(".RAP"):
            payload = b"0" * 32
        elif path == "/short.rap":
            payload = b"0" * 15
        elif path == "/long.rap":
            payload = b"0" * 17
        elif path == "/first%20file.pkg":
            if self.path != path + "?part=1&sig=AZ%2b+6":
                code = 403
            elif self.attempts[path] == 1:
                code = 400
                payload = b"First request rejected"
        elif path in ("/permanent", "/denied.rap"):
            code = 400
        elif path == "/forbidden":
            code = 403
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
        if path.startswith("/selected/") and code == 302:
            self.send_header("Location", "/selected/UP9000-BCUS12345_00-TESTCONTENT00001.rap")
        elif path == "/redirect":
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
        assert Files.attempts["/first%20file.pkg"] == Files.attempts["/permanent"] == 2
        assert Files.attempts["/forbidden"] == Files.attempts["/denied.rap"] == Files.attempts["/truncated"] == 1
        assert Files.attempts["/selected/UP9000-BCUS12345_00-TESTCONTENT00007.rap"] == 1
        assert sum(v for k, v in Files.attempts.items() if k.startswith(("/collection/", "/selected/")) and k.endswith(".rap")) == 1
    finally:
        server.shutdown()
