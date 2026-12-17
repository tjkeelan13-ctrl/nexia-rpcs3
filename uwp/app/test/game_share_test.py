"""Round-trip a synthetic folder through Nexia Game Share, the native client and libarchive."""
import ctypes as ct
import os
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Thread
from urllib.error import HTTPError
from urllib.request import build_opener, ProxyHandler

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "share"))
from NexiaGameShare import Disc, File, Library, Node, EXTENT, SECTOR, matching_licenses, selected_licenses, records


def add_on(directory):
    cid = "UP9000-BCUS12345_00-TESTCONTENT00001"
    pkg = directory / "Extra Costume.pkg"
    rap = directory / (cid + ".rap")
    payload = bytearray(512)
    payload[:8] = b"\x7fPKG\x80\0\0\1"
    payload[24:32] = len(payload).to_bytes(8, "big")
    payload[48:84] = cid.encode()
    struct.pack_into(">III", payload, 8, 192, 2, 24)
    struct.pack_into(">IIIIII", payload, 192, 2, 4, 4, 3, 4, 4)
    for pos in (0, 4, 7, 8, 12, 16, 24, 48, 84, 196, 203, 215):
        invalid = bytearray(payload)
        invalid[pos] = 0xff
        pkg.write_bytes(invalid)
        assert not File(pkg).content_id
    pkg.write_bytes(payload)
    package = File(pkg)
    assert package.content_id == cid
    unrelated = directory / "UP9000-BCUS12345_00-TESTCONTENT00002.rap"
    unrelated.write_bytes(bytes(16))
    assert not matching_licenses([package])
    rap.symlink_to(unrelated)
    assert not matching_licenses([package])
    rap.unlink()
    for length in (15, 17, 32):
        rap.write_bytes(b"0" * length)
        assert not matching_licenses([package])
    rap.write_bytes(bytes(range(16)))
    try:
        File(rap)
    except ValueError:
        pass
    else:
        raise AssertionError("RAP exposed without opt-in")
    with Library("127.0.0.1", [package]) as server:
        assert b".rap" not in server.index and len(server.sources) == 1
    duplicate = directory / "copy"
    duplicate.mkdir()
    (duplicate / "Second.pkg").write_bytes(payload)
    (duplicate / rap.name).write_bytes(bytes(16))
    assert not matching_licenses([package, File(duplicate / "Second.pkg")])
    licenses = matching_licenses([package, package])
    assert len(licenses) == 1 and licenses[0].path == rap
    return [package, *licenses]


def personal_collection(client, directory):
    cid = "UP9000-BCUS12345_00-TESTCONTENT0000"
    first, second = directory / (cid + "1.rap"), directory / (cid + "2.RAP")
    first.write_bytes(bytes(range(16)))
    second.write_bytes(bytes(16))
    unselected = directory / (cid + "3.rap")
    unselected.write_bytes(bytes(16))
    short = directory / (cid + "4.rap")
    short.write_bytes(bytes(15))
    unrecognized = directory / "malformed.rap"
    unrecognized.write_bytes(bytes(16))
    disc_key = directory / "sample.dkey"
    disc_key.write_bytes(bytes(16))
    duplicate = directory / "copy" / (cid + "1.RAP")
    duplicate.write_bytes(bytes(16))
    link = directory / (cid + "5.rap")
    link.symlink_to(first)
    warnings = []

    def confirm(title, message, default):
        assert default == "no" and "unencrypted HTTP" in message and "selected RAP" in message
        warnings.append(title)
        return len(warnings) > 1

    assert not selected_licenses([], confirm)
    for names in ([first, duplicate], [first, short], [unrecognized], [link], [disc_key], [first] * 513):
        try:
            selected_licenses(names, confirm)
        except ValueError:
            pass
        else:
            raise AssertionError("Accepted invalid or ambiguous collection")
    assert not warnings and not selected_licenses([first, second], confirm)
    items = selected_licenses([first, second], confirm)
    assert len(warnings) == 2 and len(items) == 2
    try:
        with Library("127.0.0.1", [*items, File(duplicate, sidecar=True)]):
            raise AssertionError("Shared a duplicate license")
    except ValueError:
        pass
    reads = []
    for item in items:
        def counted(out, item=item, send=item.send):
            reads.append(item.name)
            send(out)
        item.send = counted
    with Library("127.0.0.1", items) as server:
        assert unselected.name.encode() not in server.index and len(server.sources) == 2
        assert server.index.count(b"data-ps3-license=") == 2
        Thread(target=server.serve_forever, daemon=True).start()
        try:
            address = f"127.0.0.1:{server.server_port}" + server.prefix.rstrip("/")
            subprocess.run([client, address, "--licenses"], check=True, timeout=15)
        finally:
            server.shutdown()
    assert reads == [first.name, first.name]


def read_iso(path):
    # libarchive is independent of the writer and the emulator.
    lib = ct.CDLL("libarchive.so.13")

    def declare(name, ret, *args):
        fn = getattr(lib, "archive_" + name)
        fn.argtypes = args
        fn.restype = ret
        return fn

    p = ct.c_void_p
    reader = declare("read_new", p)()
    files = {}
    try:
        assert declare("read_support_format_iso9660", ct.c_int, p)(reader) == 0
        assert declare("read_open_filename", ct.c_int, p, ct.c_char_p, ct.c_size_t)(reader, os.fsencode(path), 65536) == 0
        next_entry = declare("read_next_header", ct.c_int, p, ct.POINTER(p))
        pathname = declare("entry_pathname", ct.c_char_p, p)
        entry_type = declare("entry_filetype", ct.c_uint, p)
        read = declare("read_data", ct.c_ssize_t, p, p, ct.c_size_t)
        buf = ct.create_string_buffer(65536)
        entry = p()
        while True:
            rc = next_entry(reader, ct.byref(entry))
            if rc == 1:
                return files
            assert rc == 0
            if entry_type(entry) != 0o100000:
                continue
            name = pathname(entry).decode()
            data = bytearray()
            while True:
                count = read(reader, buf, len(buf))
                assert count >= 0
                if not count:
                    break
                data.extend(buf.raw[:count])
            files[name] = bytes(data)
    finally:
        declare("read_free", ct.c_int, p)(reader)


def run(client):
    with TemporaryDirectory() as tmp:
        game = Path(tmp) / "Demo & Friends"
        expected = {"PS3_DISC.SFB": b".SFB" + bytes(28), "PS3_GAME/PARAM.SFO": b"synthetic",
                    "PS3_GAME/USRDIR/EBOOT.BIN": bytes(range(256)) * 4097,
                    "PS3_GAME/USRDIR/empty.dat": b""}
        expected.update({f"PS3_GAME/USRDIR/a/File_{i:03d}.bin": bytes([i]) * (i + 5) for i in range(150)})
        for name, data in expected.items():
            file = game / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_bytes(data)
        (game / "unselected.txt").write_bytes(b"private")
        (game / "PS3_GAME/link").symlink_to(game / "unselected.txt")
        try:
            Disc(game)
        except ValueError:
            pass
        else:
            raise AssertionError("Followed a symlink")
        (game / "PS3_GAME/link").unlink()
        test_key = game / "Demo & Friends.dkey"
        test_key.write_bytes(b"0" * 32)
        assert File(test_key, sidecar=True).size == 32
        try:
            File(test_key)
        except ValueError:
            pass
        else:
            raise AssertionError("Key exposed without opt-in")
        image = Disc(game / "PS3_GAME")
        received = Path(tmp) / "received.iso"
        with Library("127.0.0.1", [image, *add_on(Path(tmp))]) as server:
            Thread(target=server.serve_forever, daemon=True).start()
            try:
                address = f"127.0.0.1:{server.server_port}"
                opener = build_opener(ProxyHandler({}))
                for path in ("/", server.prefix + "unselected.txt", server.prefix + "../unselected.txt"):
                    try:
                        opener.open("http://" + address + path, timeout=2)
                    except HTTPError as e:
                        assert e.code == 404
                    else:
                        raise AssertionError("Unexpected shared resource")
                subprocess.run([client, address + server.prefix.rstrip("/"), received], check=True, timeout=20)
            finally:
                server.shutdown()

        data = received.read_bytes()
        assert len(data) == image.size and len(data) % SECTOR == 0
        assert struct.unpack_from(">IIII", data) == (1, 0, 0, image.size // SECTOR - 1)
        assert data[0x8000:0x8007] == b"\1CD001\1"
        actual = read_iso(received)
        assert actual.keys() == expected.keys(), actual.keys() ^ expected.keys()
        assert actual == expected
        personal_collection(client, Path(tmp))
        # A large file uses a multi-extent record with sector-aligned continuation.
        node = Node(Path("file.bin"), b"file.bin", 1, False, lba=1024, size=EXTENT + 9)
        first, last = records(node, node.name)
        assert first[25] == 128 and last[25] == 0
        assert int.from_bytes(last[2:6], "little") == 1024 + EXTENT // SECTOR
        assert int.from_bytes(last[10:14], "little") == 9
        print(f"Folder transfer passed, {len(expected)} files verified byte for byte")


if __name__ == "__main__":
    run(sys.argv[1])
