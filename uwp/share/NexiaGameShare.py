"""Temporary read-only source for the Xbox Install menu. Python 3.9+, no pip packages."""

from dataclasses import dataclass, field
from html import escape
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from ipaddress import ip_address, ip_network
from pathlib import Path
from threading import Thread
from urllib.parse import quote
import re
import secrets
import socket
import stat
import struct

SECTOR = 2048
EXTENT = 0xFFFFF800
LIMIT = 64 << 30
MAX_LICENSES = 512
PRIVATE = tuple(map(ip_network, ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")))
CONTENT_ID = re.compile(rb"[A-Z]{2}[0-9]{4}-[A-Z]{4}[0-9]{5}_[0-9]{2}-[A-Z0-9]{16}")


def package_id(path, size):
    """Return a PS3 catalog hint. The Xbox rechecks the original PKG before installing."""
    with path.open("rb") as src:
        header = src.read(128)
    if (len(header) != 128 or size < 192 or header[:4] != b"\x7fPKG" or
            header[4:8] not in (b"\x80\0\0\1", b"\0\0\0\1") or
            int.from_bytes(header[24:32], "big") != size or header[84:96] != bytes(12)):
        return ""
    # A base game and its title updates can use the same serial as the
    # DLC. Only advertise PS3 GameData without EBOOT or patch flags here.
    offset, count, span = struct.unpack_from(">III", header, 8)
    if not (192 <= offset <= size and 2 <= count <= 256 and 24 <= span <= min(1 << 20, size - offset)):
        return ""
    with path.open("rb") as src:
        src.seek(offset)
        metadata = src.read(span)
    cursor, fields = 0, {}
    for _ in range(count):
        if cursor + 8 > len(metadata):
            return ""
        tag, length = struct.unpack_from(">II", metadata, cursor)
        cursor += 8
        if length > len(metadata) - cursor:
            return ""
        if tag in (2, 3):
            if length != 4 or tag in fields:
                return ""
            fields[tag] = int.from_bytes(metadata[cursor:cursor + length], "big")
        cursor += length
    if fields.get(2) != 4 or 3 not in fields or fields[3] & 0x12:
        return ""
    candidate = header[48:84]
    return candidate.decode("ascii") if CONTENT_ID.fullmatch(candidate) else ""


def checked_stat(path):
    info = path.lstat()
    if (getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT or
            not (stat.S_ISREG(info.st_mode) or stat.S_ISDIR(info.st_mode))):
        raise ValueError(f"Links and special files are unsupported. Check {path.name}.")
    return info


def snapshot(path):
    info = checked_stat(path)
    if not stat.S_ISREG(info.st_mode):
        raise ValueError(f"Expected a regular file for {path.name}.")
    return (info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns)


def send_file(out, path, expected):
    if snapshot(path) != expected:
        raise OSError("Source changed")
    with path.open("rb") as src:
        remaining = expected[2]
        while remaining:
            part = src.read(min(1024 * 1024, remaining))
            if not part:
                raise OSError("Source truncated")
            out.write(part)
            remaining -= len(part)


class File:
    def __init__(self, path, sidecar=False):
        self.path = path
        self.name = path.name
        self.info = snapshot(path)
        self.size = self.info[2]
        self.content_id = ""
        if sidecar:
            if path.suffix.lower() == ".rap":
                if not CONTENT_ID.fullmatch(path.stem.encode()) or self.size != 16:
                    raise ValueError("Choose a 16-byte RAP named for its PS3 content ID.")
            elif path.suffix.lower() not in {".key", ".dkey"} or self.size not in (16, 32, 33, 34):
                raise ValueError("Choose a matching personal disc key.")
        elif path.suffix.lower() not in {".iso", ".pkg", ".zip"} or not 0 < self.size <= LIMIT:
            raise ValueError("Choose an ISO, PKG or single-disc ZIP up to 64 GiB.")
        elif path.suffix.lower() == ".pkg":
            self.content_id = package_id(path, self.size)

    def send(self, out):
        send_file(out, self.path, self.info)


def matching_licenses(items):
    # Only try exact siblings of selected packages. Refuse ambiguous duplicates.
    matches = {}
    for item in items:
        if not item.content_id:
            continue
        for suffix in (".rap", ".RAP"):
            path = item.path.with_name(item.content_id + suffix)
            try:
                candidate = File(path, sidecar=True)
            except (OSError, ValueError):
                continue
            matches.setdefault(item.content_id, {})[path] = candidate
    return [next(iter(group.values())) for group in matches.values() if len(group) == 1]


def selected_licenses(names, confirm):
    """Offer only individually selected license files for this temporary session."""
    if not names:
        return []
    if len(names) > MAX_LICENSES:
        raise ValueError(f"Choose up to {MAX_LICENSES} licenses at a time.")
    licenses = {}
    for name in names:
        path = Path(name)
        if path.suffix.lower() != ".rap":
            raise ValueError("Select only your own PS3 .rap files.")
        if path.stem in licenses:
            raise ValueError("Choose only one license for each PS3 content ID.")
        licenses[path.stem] = File(path, sidecar=True)
    if not confirm("Share personal licenses?",
                   f"Share {len(licenses)} selected RAP file(s) until this window closes? "
                   "Anyone with the address on this network can read these licenses over unencrypted HTTP. "
                   "Share only your own licenses on a trusted private network. "
                   "Nexia will request a matching file only when you confirm an install or import.",
                   default="no"):
        return []
    return list(licenses.values())


def both(number, width=4):
    return number.to_bytes(width, "little") + number.to_bytes(width, "big")


def sectors(size):
    return (size + SECTOR - 1) // SECTOR


def pad(data):
    return data + bytes(-len(data) % SECTOR)


@dataclass
class Node:
    path: Path
    name: bytes
    parent: int
    folder: bool
    lba: int = 0
    size: int = 0
    children: list = field(default_factory=list)
    info: tuple = ()


def records(node, name):
    # A PS3 file may be larger than the 32-bit ISO 9660 extent length.
    offset = 0
    while True:
        length = min(node.size - offset, EXTENT)
        more = offset + length < node.size
        flags = (2 if node.folder else 0) | (128 if more else 0)
        body = (b"\0" + both(node.lba + offset // SECTOR) + both(length) +
                bytes((100, 1, 1, 0, 0, 0, 0, flags, 0, 0)) + both(1, 2) +
                bytes([len(name)]) + name + bytes(1 - len(name) % 2))
        yield bytes([len(body) + 1]) + body
        if not more:
            break
        offset += length


def directory(node, parent):
    block = bytearray()
    entries = [(node, b"\0"), (parent, b"\1")]
    entries.extend((child, child.name if child.folder else child.name + b";1") for child in node.children)
    for child, name in entries:
        for record in records(child, name):
            if len(block) % SECTOR + len(record) > SECTOR:
                block.extend(bytes(-len(block) % SECTOR))
            block.extend(record)
    return pad(block)


def path_table(dirs, order):
    result = bytearray()
    for d in dirs:
        result.extend(bytes([len(d.name), 0]) + d.lba.to_bytes(4, order) +
                      (d.parent + 1).to_bytes(2, order) + d.name + bytes(len(d.name) % 2))
    return result


class Disc:
    """Stream an unencrypted disc image from a user's complete game folder, without a temp ISO."""

    def __init__(self, root):
        if root.name.upper() == "PS3_GAME":
            root = root.parent
        checked_stat(root)
        for sub in ("PS3_GAME", "PS3_GAME/USRDIR"):
            if not (root / sub).is_dir():
                raise ValueError("Choose the game folder containing PS3_GAME and PS3_DISC.SFB.")
            checked_stat(root / sub)
        for item in ("PS3_DISC.SFB", "PS3_GAME/PARAM.SFO", "PS3_GAME/USRDIR/EBOOT.BIN"):
            path = root / item
            if not path.is_file() or not snapshot(path)[2]:
                raise ValueError(f"Missing or empty {item}. Choose a complete disc backup.")
        with (root / "PS3_DISC.SFB").open("rb") as sfb:
            if sfb.read(4) != b".SFB":
                raise ValueError("The disc metadata could not be read.")
        self.name = (root.name or "Disc") + ".iso"
        self.files = []
        dirs = [Node(root, b"\0", 0, True)]
        total = 0
        # Breadth-first order is also the path table order. Share no unrelated root files.
        for i, folder in enumerate(dirs):
            for path in sorted(folder.path.iterdir(), key=lambda p: p.name):
                if not i and path.name.upper() not in {"PS3_GAME", "PS3_DISC.SFB", "PS3_EXTRA"}:
                    continue
                name = (path.name if i else path.name.upper()).encode("utf-8")
                if not 0 < len(name) <= 218 or b";" in name or name.endswith(b"."):
                    raise ValueError(f"Unsupported ISO filename in {folder.path.name}.")
                info = checked_stat(path)
                node = Node(path, name, i, stat.S_ISDIR(info.st_mode))
                folder.children.append(node)
                if node.folder:
                    dirs.append(node)
                else:
                    node.info = snapshot(path)
                    node.size = node.info[2]
                    self.files.append(node)
                    total += node.size
                if total > LIMIT or len(dirs) > 65535 or len(self.files) > 250000:
                    raise ValueError("The selected game is too large. Use USB for this copy.")

        # Two path tables, then all directories, then the files. Directory records never
        # straddle a sector boundary. Reserve positions before filling in the addresses.
        path_bytes = len(path_table(dirs, "little"))
        first_dir = 18 + 2 * sectors(path_bytes)
        lba = first_dir
        for d in dirs:
            d.lba = lba
            d.size = len(directory(d, dirs[d.parent]))
            lba += sectors(d.size)
        for node in self.files:
            node.lba = lba
            lba += sectors(node.size)
        self.size = lba * SECTOR
        if self.size > LIMIT:
            raise ValueError("The disc is too large. Use USB for this copy.")

        # RPCS3 expects one region covering this already readable game dump.
        header = bytearray(16 * SECTOR)
        struct.pack_into(">IIII", header, 0, 1, 0, 0, lba - 1)
        pvd = bytearray(SECTOR)
        pvd[:7] = b"\1CD001\1"
        pvd[8:40] = b"PS3".ljust(32)
        pvd[40:72] = b"PS3_GAME".ljust(32)
        pvd[80:88] = both(lba)
        pvd[120:132] = both(1, 2) + both(1, 2) + both(SECTOR, 2)
        pvd[132:140] = both(path_bytes)
        struct.pack_into("<I", pvd, 140, 18)
        struct.pack_into(">I", pvd, 148, 18 + sectors(path_bytes))
        pvd[156:190] = next(records(dirs[0], b"\0"))
        pvd[190:813] = b" " * 623
        pvd[813:881] = (b"2000010100000000\0" * 2) + (b"0000000000000000\0" * 2)
        pvd[881] = 1
        header.extend(pvd)
        header.extend(pad(b"\xffCD001\1"))
        for order in ("little", "big"):
            header.extend(pad(path_table(dirs, order)))
        for d in dirs:
            header.extend(directory(d, dirs[d.parent]))
        self.header = header

    def send(self, out):
        out.write(self.header)
        for node in self.files:
            send_file(out, node.path, node.info)
            out.write(bytes(-node.size % SECTOR))


class Handler(BaseHTTPRequestHandler):
    server_version = "NexiaGameShare"
    sys_version = ""

    def log_message(self, *args):
        pass  # Never log the private share address or request path.

    def do_GET(self):
        if self.path == self.server.prefix:
            data = self.server.index
            content_type = "text/html; charset=utf-8"
            length = len(data)
        elif self.path in self.server.sources:
            data = self.server.sources[self.path]
            content_type = "application/octet-stream"
            length = data.size
        else:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(length))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            if isinstance(data, bytes):
                self.wfile.write(data)
            else:
                data.send(self.wfile)
        except OSError:
            self.close_connection = True


class Library(ThreadingHTTPServer):
    def __init__(self, host, sources):
        self.sources = {}
        self.prefix = f"/{secrets.randbelow(10**8):08d}/"
        links = []
        file_count = 0
        licenses = set()
        packages = set()
        for source in sources:
            name = quote(source.name, safe="")
            cid = getattr(source, "content_id", "")
            hint = ""
            if source.name.lower().endswith(".rap"):
                rid = source.name[:-4]
                if (not CONTENT_ID.fullmatch(rid.encode()) or source.size != 16 or rid in licenses or
                        len(licenses) >= MAX_LICENSES):
                    raise ValueError("Select distinct, valid personal RAP files.")
                licenses.add(rid)
                hint = f' data-ps3-license="{rid}"'
            elif cid:
                if cid in packages:
                    raise ValueError("Choose only one package for each PS3 content ID.")
                packages.add(cid)
                hint = f' data-ps3-content="{cid}"'
            if not source.name.lower().endswith((".rap", ".key", ".dkey")):
                file_count += 1
            if (self.prefix + name in self.sources or len(name) > 512 or file_count > 128 or
                    len(links) >= 256 + MAX_LICENSES):
                raise ValueError("Select up to 128 games or packages with distinct, shorter names.")
            self.sources[self.prefix + name] = source
            links.append(f'<a href="{name}"{hint}>{escape(source.name)}</a>')
        self.index = "\n".join(links).encode()
        super().__init__((host, 0), Handler)

    def verify_request(self, request, address):
        request.settimeout(60)
        ip = ip_address(address[0])
        return any(ip in subnet for subnet in PRIVATE) or (ip.is_loopback and self.server_address[0] == "127.0.0.1")


def main():
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk

    root = tk.Tk()
    root.title("Nexia Game Share")
    root.resizable(False, False)
    card = ttk.Frame(root, padding=24)
    card.grid()
    ttk.Label(card, text="Share with your Xbox", font=("Segoe UI", 17, "bold")).grid(sticky="w")
    ttk.Label(card, text="Keep both devices on the same trusted private network.", padding=(0, 6, 0, 18)).grid(sticky="w")
    addresses = sorted({a[4][0] for a in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET)
                        if any(ip_address(a[4][0]) in net for net in PRIVATE)})
    address = tk.StringVar(value=addresses[0] if addresses else "")
    ttk.Label(card, text="This computer's private IPv4 address").grid(sticky="w")
    network = ttk.Combobox(card, textvariable=address, values=addresses)
    network.grid(sticky="ew", pady=(4, 14))
    buttons = ttk.Frame(card)
    buttons.grid(sticky="ew")
    label = tk.StringVar(value="Choose a PS3 game folder or individual game files. For DLC from the catalog, you can share your own matching licenses separately.")
    ttk.Label(card, textvariable=label, justify="left", wraplength=440).grid(sticky="w", pady=(18, 8))
    code = tk.StringVar()
    ttk.Label(card, textvariable=code, font=("Consolas", 18, "bold")).grid(sticky="w")
    ttk.Label(card, text="Anyone on this network with the address can download the selected files. "
              "Keep this window open until the transfer finishes. Closing it stops sharing.",
              wraplength=440, justify="left").grid(sticky="w", pady=(16, 12))

    server = None

    def stop():
        nonlocal server
        if server:
            server.shutdown()
            server.server_close()
            server = None
        root.destroy()

    def start(mode):
        nonlocal server
        try:
            host = address.get().strip()
            if not any(ip_address(host) in net for net in PRIVATE):
                raise ValueError("Enter this computer's private IPv4 address.")
            if mode == "licenses":
                names = filedialog.askopenfilenames(title="Choose your PS3 licenses", filetypes=[("PS3 licenses", "*.rap *.RAP")])
                items = selected_licenses(names, messagebox.askyesno)
                if not items:
                    return
            elif mode == "folder":
                selected = filedialog.askdirectory(title="Choose a PS3 game folder")
                if not selected:
                    return
                items = [Disc(Path(selected))]
            else:
                names = filedialog.askopenfilenames(title="Choose PS3 games", filetypes=[("PS3 files", "*.iso *.pkg *.zip")])
                if not names:
                    return
                items = [File(Path(name)) for name in names]
            keys = []
            if mode == "files":
                for item in items:
                    if item.path.suffix.lower() not in {".iso", ".zip"}:
                        continue
                    for ext in (".dkey", ".key"):
                        key = item.path.with_suffix(ext)
                        if key.is_file() and key.stat().st_size in (16, 32, 33, 34):
                            keys.append(File(key, sidecar=True))
                            break
            if keys and messagebox.askyesno("Include your disc keys?", f"Found {len(keys)} same-name key file(s). Share these too? Anyone with the address on this network could read them. Choose No for decrypted games.", default="no"):
                items.extend(keys)
            licenses = matching_licenses(items) if mode == "files" else []
            if licenses and messagebox.askyesno(
                    "Share matching licenses?",
                    f"Found {len(licenses)} RAP license(s) matching the selected packages. "
                    "Anyone with the share address on this network can read them over HTTP. "
                    "Choose No to share the packages without these licenses.", default="no"):
                items.extend(licenses)
            if not messagebox.askokcancel("Start sharing?", f"Share {len(items)} selection(s) over HTTP on {host} until this window closes? Only continue on your private home network."):
                return
            server = Library(host, items)
            Thread(target=server.serve_forever, daemon=True).start()
            network.configure(state="disabled")
            buttons.grid_remove()
            if mode == "licenses":
                label.set("On Xbox, select a game and press Menu → DLC & Updates → Connect Game Share. "
                          "Enter this address. Close this window when your installs finish.")
            else:
                label.set("On Xbox open Install → Browse a shared folder.\nEnter this address to browse the files. "
                          "For DLC, press Menu on the game and choose DLC & Updates.")
            code.set(f"{host}:{server.server_port}{server.prefix.rstrip('/')}")
            close.configure(text="Stop sharing and close")
        except (OSError, ValueError) as exc:
            messagebox.showerror("Could not start sharing", str(exc))

    ttk.Button(buttons, text="Choose a game folder", command=lambda: start("folder")).grid(row=0, column=0)
    ttk.Button(buttons, text="Choose ISO, ZIP or PKG files", command=lambda: start("files")).grid(row=0, column=1, padx=10)
    ttk.Button(buttons, text="Share my DLC licenses (.rap)", command=lambda: start("licenses")).grid(
        row=1, column=0, columnspan=2, sticky="ew", pady=(10, 0))
    close = ttk.Button(card, text="Close", command=stop)
    close.grid(sticky="e")
    root.protocol("WM_DELETE_WINDOW", stop)
    root.mainloop()


if __name__ == "__main__":
    main()
