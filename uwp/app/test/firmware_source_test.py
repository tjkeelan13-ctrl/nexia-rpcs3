"""Check the firmware first-run action against PlayStation's published download.

The test streams the response through SHA-256. Firmware bytes are never written
to the checkout or included in a build artifact.
"""

import hashlib
import re
from pathlib import Path
from urllib.parse import urlsplit
from urllib.request import HTTPRedirectHandler, Request, build_opener


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def main():
    app = Path(__file__).resolve().parents[1]
    header = (app / "uwp_firmware.h").read_text(encoding="utf-8")
    source = (app / "uwp_firmware.cpp").read_text(encoding="utf-8")
    url = re.search(r'official_url\[\] = "([^"]+)"', header)[1]
    expected_size = int(re.search(r"download_size = (\d+)", header)[1])
    initializer = re.search(r"official_hash = \{(.*?)\};", source, re.S)[1]
    expected_hash = bytes(int(n, 16) for n in re.findall(r"0x([0-9a-fA-F]{2})", initializer))
    address = urlsplit(url)
    if (address.scheme not in {"http", "https"} or address.netloc != "dus01.ps3.update.playstation.net"
            or not address.path.endswith("/PS3UPDAT.PUP") or len(expected_hash) != 32):
        raise ValueError("Unexpected PlayStation firmware source or SHA-256 length")

    sha = hashlib.sha256()
    received = 0
    request = Request(url, headers={"Accept-Encoding": "identity"})
    with build_opener(NoRedirect()).open(request, timeout=60) as response:
        if response.status != 200:
            raise ValueError(f"PlayStation returned HTTP {response.status}")
        while chunk := response.read(1024 * 1024):
            received += len(chunk)
            if received > expected_size:
                raise ValueError("Firmware is larger than the pinned size")
            sha.update(chunk)
    if received != expected_size or sha.digest() != expected_hash:
        raise ValueError(f"Firmware size or digest mismatch: {received} bytes, {sha.hexdigest()}")
    print(f"PlayStation firmware verified: {received} bytes, SHA-256 {sha.hexdigest()}")


if __name__ == "__main__":
    main()
