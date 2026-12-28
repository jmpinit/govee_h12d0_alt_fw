"""Dedicated lamp signing keys and pinned lamp identities."""

import base64
import getpass
import hashlib
import os
import stat
import struct
from pathlib import Path

from cryptography.exceptions import UnsupportedAlgorithm
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey

KEY_TYPE = b"ssh-ed25519"
CONFIG_DIR = os.path.expanduser(os.environ.get("H12D0_CONFIG", "~/.config/h12d0"))

ADMIN_KEY = "lamp_admin_ed25519"
HOMEAPP_KEY = "homeapp_ed25519"
ADMIN_KEY_LABEL = "h12d0-admin"
HOMEAPP_KEY_LABELS = ("homeapp", "homeapp@light.home")
LAMP_KEY_LABELS = (ADMIN_KEY_LABEL, "h12d0-input", *HOMEAPP_KEY_LABELS)


class LampKeyError(ValueError):
    """A lamp key file is missing or unusable."""


def _sshstr(b):
    return struct.pack(">I", len(b)) + b


def _read_sshstr(data, pos):
    (n,) = struct.unpack_from(">I", data, pos)
    return data[pos + 4:pos + 4 + n], pos + 4 + n


def blob(pub):
    """The SSH wire form of an Ed25519 public key."""
    return _sshstr(KEY_TYPE) + _sshstr(pub)


def fingerprint(pub):
    return "SHA256:" + base64.b64encode(hashlib.sha256(blob(pub)).digest()).decode().rstrip("=")


def format_public(pub, comment=""):
    line = "ssh-ed25519 " + base64.b64encode(blob(pub)).decode()
    return f"{line} {comment}".rstrip()


def parse_public(line):
    """Parse an "ssh-ed25519 AAAA... comment" line. Returns (raw 32-byte key, comment)."""
    parts = line.strip().split(None, 2)
    if len(parts) < 2 or parts[0] != "ssh-ed25519":
        raise ValueError("not an ssh-ed25519 public key (only Ed25519 keys are supported)")
    data = base64.b64decode(parts[1])
    kind, pos = _read_sshstr(data, 0)
    pub, _ = _read_sshstr(data, pos)
    if kind != KEY_TYPE or len(pub) != 32:
        raise ValueError("malformed ssh-ed25519 key")
    return pub, parts[2] if len(parts) > 2 else ""


def _lamp_path(path):
    path = Path(path).expanduser()
    if any(part.casefold() == ".ssh" for part in path.parts):
        raise LampKeyError("use a dedicated lamp key or configuration outside SSH directories")
    parent = path.parent.resolve()
    if any(part.casefold() == ".ssh" for part in parent.parts):
        raise LampKeyError("use a dedicated lamp key or configuration outside SSH directories")
    return parent / path.name


def _open_key(path, flags):
    return os.open(path, flags | os.O_NOFOLLOW | os.O_NONBLOCK)


def _check_key_file(file, path, *, private=False):
    info = os.fstat(file.fileno())
    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
        raise LampKeyError(f"{path} must be a regular key file without links")
    if private and (info.st_uid != os.getuid() or info.st_mode & 0o077):
        raise LampKeyError(f"{path} must be owned by the current user and accessible only to that user")


def load_public(path):
    path = _lamp_path(path)
    if path.suffix != ".pub":
        raise LampKeyError("expected a dedicated lamp public key file ending in .pub")
    try:
        with open(path, opener=_open_key) as f:
            _check_key_file(f, path)
            public, label = parse_public(f.read())
    except (OSError, ValueError, struct.error) as e:
        raise LampKeyError(f"cannot read lamp public key {path}: {e}") from e
    if label not in LAMP_KEY_LABELS:
        raise LampKeyError(f"{path} is missing a dedicated lamp key label. Generate a new key as shown in docs/provisioning.md")
    return public, label


class KeySigner:
    """Signs with an in-memory Ed25519 private key."""

    def __init__(self, private_key, comment=""):
        self._key = private_key
        self.public = private_key.public_key().public_bytes(
            serialization.Encoding.Raw, serialization.PublicFormat.Raw)
        self.comment = comment

    @classmethod
    def generate(cls, comment="ephemeral"):
        return cls(Ed25519PrivateKey.generate(), comment)

    def sign(self, data):
        return self._key.sign(data)


def load_signer(*, homeapp=False):
    """Load the dedicated key for the CLI or the Home App from CONFIG_DIR."""
    name = HOMEAPP_KEY if homeapp else ADMIN_KEY
    path = _lamp_path(Path(CONFIG_DIR) / name)
    labels = HOMEAPP_KEY_LABELS if homeapp else (ADMIN_KEY_LABEL,)
    try:
        path.lstat()
    except FileNotFoundError:
        raise LampKeyError(f"missing dedicated lamp key {path}. See docs/provisioning.md or docs/home-app.md") from None
    except OSError as e:
        raise LampKeyError(f"cannot inspect dedicated lamp key {path}: {e.strerror}") from e
    public, label = load_public(path.with_suffix(".pub"))
    if label not in labels:
        purpose = "Home App" if homeapp else "admin"
        raise LampKeyError(f"{path}.pub must identify a dedicated {purpose} key")

    try:
        with open(path, "rb", opener=_open_key) as f:
            _check_key_file(f, path, private=True)
            data = f.read()
    except OSError as e:
        raise LampKeyError(f"cannot open dedicated lamp key {path}: {e.strerror}") from e

    try:
        try:
            key = serialization.load_ssh_private_key(data, password=None)
        except TypeError:
            if homeapp:
                raise LampKeyError(f"Home App key {path} must be usable without a passphrase") from None
            key = serialization.load_ssh_private_key(
                data, password=getpass.getpass(f"Passphrase for lamp key {path}: ").encode())
    except LampKeyError:
        raise
    except (TypeError, ValueError, UnsupportedAlgorithm) as e:
        raise LampKeyError(f"cannot load dedicated lamp key {path}: {e}") from e
    if not isinstance(key, Ed25519PrivateKey):
        raise LampKeyError(f"{path} must contain a dedicated Ed25519 lamp key")
    signer = KeySigner(key, name)
    if signer.public != public:
        raise LampKeyError(f"{path} does not match its dedicated public key file")
    return signer


class KnownDevices:
    """~/.config/h12d0/known_devices: one "<name> ssh-ed25519 <base64>" per line."""

    def __init__(self, path=None):
        self.path = str(_lamp_path(path or os.path.join(CONFIG_DIR, "known_devices")))
        self.entries = {}
        if os.path.exists(self.path):
            with open(self.path, opener=_open_key) as f:
                for line in f:
                    parts = line.split()
                    if len(parts) >= 3 and not line.startswith("#"):
                        try:
                            self.entries[parts[0]] = parse_public(" ".join(parts[1:3]))[0]
                        except ValueError:
                            pass

    def name_of(self, pub):
        for name, key in self.entries.items():
            if key == pub:
                return name
        return None

    def add(self, name, pub):
        self.entries[name] = pub
        os.makedirs(os.path.dirname(self.path), exist_ok=True)
        tmp = self.path + ".tmp"
        with open(tmp, "w") as f:
            for n, k in sorted(self.entries.items()):
                f.write(f"{n} {format_public(k)}\n")
        os.replace(tmp, self.path)


def verify_key_pub(pub):
    """Raise if pub isn't a valid Ed25519 point."""
    Ed25519PublicKey.from_public_bytes(pub)
