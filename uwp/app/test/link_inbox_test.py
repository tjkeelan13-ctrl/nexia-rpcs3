"""Decode the actual TV QR and exercise a phone browser submission on loopback."""
import ctypes as ct
import subprocess
import sys
import tempfile
import urllib.parse
import urllib.request
from pathlib import Path
from urllib.error import HTTPError, URLError


def scan(data, side):
    lib = ct.CDLL("libzbar.so.0")

    def fn(name, restype, *args):
        f = getattr(lib, "zbar_" + name)
        f.argtypes, f.restype = args, restype
        return f

    p, u = ct.c_void_p, ct.c_uint
    scanner = fn("image_scanner_create", p)()
    image = fn("image_create", p)()
    try:
        fn("image_set_format", None, p, ct.c_ulong)(image, int.from_bytes(b"Y800", "little"))
        fn("image_set_size", None, p, u, u)(image, side, side)
        fn("image_set_data", None, p, ct.c_char_p, ct.c_ulong, p)(image, data, len(data), None)
        assert fn("scan_image", ct.c_int, p, p)(scanner, image) == 1
        symbol = fn("image_first_symbol", p, p)(image)
        return fn("symbol_get_data", ct.c_char_p, p)(symbol).decode()
    finally:
        fn("image_destroy", None, p)(image)
        fn("image_scanner_destroy", None, p)(scanner)


def main(client):
    with tempfile.TemporaryDirectory() as tmp:
        # Decode each static guide before opening a loopback session. Never visit the URLs.
        expected = [
            "https://www.lbpunion.com/beacon/",
            "https://beacon.lbpunion.com/register",
            "https://beacon.lbpunion.com/authentication",
            "https://github.com/LittleBigRefresh/Refresher/releases/latest",
            "https://docs.lbpbonsai.com/rpcs3.html",
            "https://lbp.lbpbonsai.com/register",
            "https://infinitelbp.com/login",
        ]
        prefix = str(Path(tmp) / "guide")
        sizes = subprocess.check_output([client, "--guides", prefix], text=True).splitlines()
        assert len(sizes) == len(expected)
        for index, size in enumerate(sizes):
            assert scan(Path(prefix + str(index)).read_bytes(), int(size)) == expected[index]
        qr = Path(tmp) / "code"
        proc = subprocess.Popen([client, qr], stdout=subprocess.PIPE, text=True)
        try:
            url, side = proc.stdout.readline().split()
            assert scan(qr.read_bytes(), int(side)) == url
            opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
            with opener.open(url, timeout=3) as response:
                assert b"Send to Xbox" in response.read()
                assert response.headers["Cache-Control"] == "no-store"
            for target, params, code in [(url + "0", None, 404),
                                         (url, {"link": "file:///demo.iso"}, 400),
                                         (url, {"link": "https://user:pass@example.org"}, 400)]:
                try:
                    opener.open(target, urllib.parse.urlencode(params).encode() if params else None, timeout=3)
                except HTTPError as err:
                    assert err.code == code
                else:
                    raise AssertionError("Expected rejection")

            for origin, site in (("null", "cross-site"), ("https://other.example", "same-origin")):
                req = urllib.request.Request(url, b"link=https%3A%2F%2Fexample.org%2Fother.iso",
                                             {"Origin": origin, "Sec-Fetch-Site": site})
                try:
                    opener.open(req, timeout=3)
                except (URLError, ConnectionError):
                    pass
                else:
                    raise AssertionError("Cross-origin submission should be rejected")

            def send(addr, link, mode):
                payload = urllib.parse.urlencode({"link": link, "mode": mode}).encode()
                origin = addr.rsplit("/", 1)[0]
                req = urllib.request.Request(addr, payload, {"Origin": origin})
                with opener.open(req, timeout=3) as response:
                    body = response.read()
                    assert b"Link sent" in body and b"abc=" not in body

            send(url, "https://example.org/disc%20one.zip?part=1&abc=AZ%2b+6", "file")
            second = proc.stdout.readline().strip()
            assert second != url
            try:
                opener.open(url, timeout=2)
            except (URLError, ConnectionError):
                pass
            else:
                raise AssertionError("A used link was still active")
            send(second, "192.168.1.5:8123/1234", "folder")
            assert proc.wait(timeout=5) == 0
            print("QR decoded, one-time phone link, query preservation, folder and cancel passed")
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait()


if __name__ == "__main__":
    main(sys.argv[1])
