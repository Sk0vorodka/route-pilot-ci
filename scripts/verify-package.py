"""Validate the mod archive without loading or executing its DLL."""
import hashlib
import json
from pathlib import Path
import struct
import sys
import zipfile


def check(path):
    with zipfile.ZipFile(path) as package:
        names = package.namelist()
        assert "mod.json" in names, "Missing mod.json"
        for name in names:
            assert not Path(name).is_absolute() and ".." not in Path(name).parts, "Unsafe member path"
        metadata = json.loads(package.read("mod.json"))
        assert metadata["id"] == "artem.route_pilot", "Unexpected mod ID"
        assert metadata["geode"] == "6.0.0-beta.1", "Unexpected Geode target"
        assert metadata["gd"]["win"] == "2.2091", "Unexpected GD target"
        dlls = [name for name in names if name.lower().endswith(".dll")]
        assert len(dlls) == 1, "Expected exactly one mod DLL"
        dll = package.read(dlls[0])
        assert dll[:2] == b"MZ", "Not a PE image"
        pe = struct.unpack_from("<I", dll, 0x3c)[0]
        assert dll[pe:pe + 4] == b"PE\0\0", "Invalid PE header"
        assert struct.unpack_from("<H", dll, pe + 4)[0] == 0x8664, "DLL is not Windows x64"
        for name in names:
            assert not any(part in name.lower() for part in [".env", "token", "credential", "github_cli", "private/"]), "Unexpected private file"
            data = package.read(name)
            assert b"CCIPAT_" not in data, "Credential marker in archive"
        print(f"PASS: {metadata['id']} {metadata['version']}, Windows x64, GD 2.2091 / Geode 6 beta.1")
        print(f"DLL: {dlls[0]}, {len(dll):,} bytes")
    print(f"SHA256: {hashlib.sha256(Path(path).read_bytes()).hexdigest()}")


if __name__ == "__main__":
    check(sys.argv[1])
