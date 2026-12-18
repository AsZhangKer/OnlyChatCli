"""Smoke-test the Windows standalone release in a clean, disposable directory."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import threading


def read_varint(stream):
    value = 0
    for shift in range(0, 35, 7):
        b = stream.read(1)
        if not b:
            raise EOFError("truncated VarInt")
        value |= (b[0] & 127) << shift
        if b[0] < 128:
            return value
    raise ValueError("invalid VarInt")


def main():
    artifact = Path(sys.argv[1] if len(sys.argv) > 1 else "build/release/mistcraft.exe").resolve()
    with tempfile.TemporaryDirectory(prefix="mistcraft-release-") as temp:
        root = Path(temp)
        exe = root / "mistcraft.exe"
        shutil.copy2(artifact, exe)
        cache = root / "local"
        cache.mkdir()
        appdata = root / "roaming"
        appdata.mkdir()
        env = os.environ.copy()
        env.pop("MISTCRAFT_DATA_DIR", None)
        env.update(LOCALAPPDATA=str(cache), APPDATA=str(appdata), MISTCRAFT_LOG="trace")

        # An adjacent external bridge must not override the embedded no-log build.
        external = root / "bridge"
        external.mkdir()
        (external / "mistcraft-bridge.exe").write_bytes(b"not an executable")
        info = subprocess.check_output([exe, "--bridge-dir"], cwd=root, env=env, timeout=10, encoding="utf-8")
        marker, worker = info.strip().split(" ", 1)
        assert marker == "[embedded]", info
        worker = Path(worker)
        if (artifact.parent.parent / "release-work/bridge-embed.exe").is_file():
            assert hashlib.sha256(worker.read_bytes()).digest() == hashlib.sha256(
                (artifact.parent.parent / "release-work/bridge-embed.exe").read_bytes()).digest()
        result = subprocess.run([worker], input="not json\n" + '{"cmd":"not-a-command"}\n{"cmd":"quit"}\n',
                                cwd=root, env=env, timeout=10, check=True, capture_output=True, encoding="utf-8")
        assert result.stderr == "", result.stderr
        assert [json.loads(line)["ev"] for line in result.stdout.splitlines()] == ["ready", "error", "bye"]

        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            listener.settimeout(10)
            packets = []
            def serve():
                conn, _ = listener.accept()
                with conn, conn.makefile("rb") as stream:
                    conn.settimeout(5)
                    for _ in range(2):
                        packets.append(stream.read(read_varint(stream)))
                    reason = b'{"text":"Local release test"}'
                    conn.sendall(bytes((2 + len(reason), 0, len(reason))) + reason)
            peer = threading.Thread(target=serve, daemon=True)
            peer.start()
            subprocess.run([exe, "--connect", f"127.0.0.1:{listener.getsockname()[1]}",
                            "--mcver", "1.20.1", "--exit-after", "3"], cwd=root, env=env,
                           timeout=15, creationflags=subprocess.CREATE_NEW_CONSOLE, check=True)
            peer.join(6)
            assert len(packets) == 2 and all(p and p[0] == 0 for p in packets), packets
        assert (root / "config.json").is_file(), "portable config missing"
        assert not list(root.rglob("*.log")), "fresh run wrote a log"
        existing = {root / name: b"existing user file\r\n" for name in ("client.log", "bridge.log", "client.old.log", "bridge.old.log")}
        for path, value in existing.items():
            path.write_bytes(value)
        subprocess.run([exe, "--exit-after", "2"], cwd=root, env=env, timeout=12, check=True,
                       creationflags=subprocess.CREATE_NEW_CONSOLE)
        assert set(root.rglob("*.log")) == set(existing)
        assert all(p.read_bytes() == value for p, value in existing.items()), "old logs were modified"
        assert not list(root.rglob("chat-*.txt")), "chat was written to disk"
        print("PASS: embedded backend, local login handshake, portable config, silent stderr, no log creation or rotation")


if __name__ == "__main__":
    main()
