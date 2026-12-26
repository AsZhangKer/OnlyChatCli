"""Windows MCP integration test. Uses only a loopback Minecraft fixture and temporary config."""
import contextlib
import json
import os
from pathlib import Path
import queue
import shutil
import socketserver
import subprocess
import sys
import tempfile
import threading
import time


def varint(value):
    out = bytearray()
    while value >= 128:
        out.append((value & 127) | 128)
        value >>= 7
    out.append(value)
    return bytes(out)


def read_varint(stream):
    value = 0
    for shift in range(0, 35, 7):
        raw = stream.read(1)
        if not raw:
            raise EOFError
        value |= (raw[0] & 127) << shift
        if raw[0] < 128:
            return value
    raise ValueError("invalid VarInt")


def mc_string(value):
    raw = value.encode("utf-8")
    return varint(len(raw)) + raw


class MinecraftFixture(socketserver.StreamRequestHandler):
    def send(self, packet_id, payload):
        body = varint(packet_id) + payload
        self.wfile.write(varint(len(body)) + body)

    def handle(self):
        self.request.settimeout(35)
        try:
            handshake = self.rfile.read(read_varint(self.rfile))
            self.rfile.read(read_varint(self.rfile))
            if handshake[-1] == 1:
                self.send(0, mc_string(json.dumps({"version": {"name": "1.19", "protocol": 759},
                                                    "players": {"online": 1, "max": 10}, "description": {"text": "MCP test"}})))
                ping = self.rfile.read(read_varint(self.rfile))
                self.send(1, ping[1:])
                return
            assert handshake[-1] == 2
            uuid = bytes.fromhex("102030405060708090a0b0c0d0e0f001")
            self.send(2, uuid + mc_string("McpTester") + b"\0")
            world = mc_string("minecraft:overworld")
            # 1.19 Join Game, empty dimension registry, then one player and two messages.
            join = b"\0\0\0\1\0\0\xff\1" + world + b"\x0a\0\0\0" + world * 2
            self.send(0x23, join + b"\0" * 8 + b"\x0a\x08\x08\0\1\0\0\0")
            self.send(0x34, b"\0\1" + uuid + mc_string("Peer") + b"\0\0\x0f\0\0")
            for text in ("hello from fixture", "second fixture line"):
                self.send(0x5f, mc_string(json.dumps({"text": text})) + b"\x01")
            while True:
                body = self.rfile.read(read_varint(self.rfile))
                if body and body[0] in (3, 4):
                    # Small fixture messages have a single-byte string length.
                    self.server.received.put((body[0], body[2:2 + body[1]].decode("utf-8")))
        except (EOFError, ConnectionError, TimeoutError):
            pass


def start_server(stack):
    server = stack.enter_context(socketserver.ThreadingTCPServer(("127.0.0.1", 0), MinecraftFixture))
    server.daemon_threads = True
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    server.received = queue.Queue()
    thread.start()
    stack.callback(server.shutdown)
    return server


def output_lines(stream):
    lines = queue.Queue()
    def read():
        for line in stream:
            lines.put(line)
        lines.put(None)
    threading.Thread(target=read, daemon=True).start()
    return lines


class Mcp:
    def __init__(self, exe, args, env, cwd):
        self.proc = subprocess.Popen([exe, *args], env=env, cwd=cwd, stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                     encoding="utf-8", creationflags=subprocess.CREATE_NO_WINDOW)
        self.lines = output_lines(self.proc.stdout)
        self.counter = 0

    def __enter__(self):
        return self

    def __exit__(self, *_exc):
        if not self.proc.stdin.closed:
            self.proc.stdin.close()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)
        self.proc.stdout.close()
        stderr = self.proc.stderr.read()
        self.proc.stderr.close()
        if _exc[0] is None:
            assert self.proc.returncode == 0 and stderr == "", (self.proc.returncode, stderr)

    def send(self, body):
        self.proc.stdin.write(json.dumps({"jsonrpc": "2.0", **body}) + "\n")
        self.proc.stdin.flush()

    def rpc(self, method, **params):
        self.counter += 1
        self.send({"id": self.counter, "method": method, "params": params})
        raw = self.lines.get(timeout=8)
        assert raw is not None, "MCP stdout closed early"
        reply = json.loads(raw)
        assert reply["id"] == self.counter and reply["jsonrpc"] == "2.0", reply
        return reply

    def initialize(self):
        reply = self.rpc("initialize", protocolVersion="2025-11-25", capabilities={},
                         clientInfo={"name": "mistcraft-test", "version": "1"})
        assert reply["result"]["protocolVersion"] == "2025-11-25"
        self.send({"method": "notifications/initialized"})

    def tool(self, name, **arguments):
        result = self.rpc("tools/call", name=name, arguments=arguments)["result"]
        body = json.loads(result["content"][0]["text"])
        assert result["isError"] is not body["ok"], body
        return body


def await_value(test):
    deadline = time.monotonic() + 6
    while time.monotonic() < deadline:
        result = test()
        if result:
            return result
        threading.Event().wait(0.025)
    raise AssertionError("Timed out waiting for expected state")


def main():
    exe = Path(sys.argv[1]).resolve()
    test_window = Path(sys.argv[2]).resolve()
    with contextlib.ExitStack() as stack:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="mistcraft-mcp-")))
        server = start_server(stack)
        env = dict(os.environ, MISTCRAFT_DATA_DIR=str(root), LOCALAPPDATA=str(root / "local"), APPDATA=str(root / "roaming"))
        (root / "local").mkdir()
        (root / "roaming").mkdir()
        release = root / "Mistcraft portable test.exe"
        shutil.copy2(exe, release)
        marker, worker = subprocess.check_output([release, "--bridge-dir"], env=env, encoding="utf-8", timeout=8).strip().split(" ", 1)
        assert marker == "[embedded]"
        config = {"accounts": [{"name": "McpTester"}], "servers": [
            {"name": "Fixture", "host": "127.0.0.1", "port": server.server_address[1], "version": "1.19"}]}
        (root / "config.json").write_text(json.dumps(config), encoding="utf-8")
        window = subprocess.Popen([test_window, Path(worker).parent], env=env, cwd=root,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, encoding="utf-8",
                                  creationflags=subprocess.CREATE_NO_WINDOW)
        def stop_window():
            # Close the fixture's stdin so it can shut down its Go child first.
            window.stdin.close()
            try:
                window.wait(timeout=5)
            except subprocess.TimeoutExpired:
                window.kill()
                window.wait(timeout=5)
            window.stdout.close()
        stack.callback(stop_window)
        lines = output_lines(window.stdout)
        settings = []
        while True:
            line = lines.get(timeout=8)
            assert line is not None, "Fixture could not enable MCP"
            settings.append(line)
            if line.rstrip() == "}":
                break
        spec = json.loads("".join(settings))["mcpServers"]["mistcraft"]
        assert Path(spec["command"]).resolve() == test_window
        args = spec["args"]
        assert args[:2] == ["--mcp-stdio", "--attach"] and len(args[2]) == 64

        wrong = args[2][:-1] + ("1" if args[2][-1] == "0" else "0")
        with Mcp(release, [*args[:2], wrong], env, root) as rejected:
            rejected.initialize()
            assert not rejected.tool("acquire_control")["ok"]

        with Mcp(release, args, env, root) as client:
            assert client.rpc("tools/list")["error"]["code"] == -32002
            client.initialize()
            assert client.rpc("ping")["result"] == {}
            tools = client.rpc("tools/list")["result"]["tools"]
            assert len(tools) == 11 and all(isinstance(tool["inputSchema"]["properties"], dict) for tool in tools)
            assert client.rpc("tools/call", name="connect_server", arguments={"index": -1})["error"]["code"] == -32602
            assert client.tool("list_servers")["servers"][0]["name"] == "Fixture"
            assert not client.tool("status")["controlled"]
            assert not client.tool("connect_server", index=0)["ok"]
            assert client.tool("acquire_control")["lease_seconds"] == 120
            with Mcp(release, args, env, root) as second:
                second.initialize()
                assert not second.tool("status")["ok"], "multiple Agents attached"
            session = client.tool("connect_server", index=0)["session"]
            await_value(lambda: any(s["state"] == "playing" for s in client.tool("status")["sessions"]))
            await_value(lambda: client.tool("list_players", session=session)["total"] == 1)
            recent = await_value(lambda: (r if len((r := client.tool("read_chat", session=session))["messages"]) == 2 else None))
            assert recent["messages"][0]["text"] == "hello from fixture", recent
            assert client.tool("read_chat", session=session, after=recent["messages"][0]["id"])["messages"] == recent["messages"][1:]
            assert client.tool("focus_session", session=session)["ok"]
            assert not client.tool("send_chat", text="/list")["ok"]
            assert not client.tool("send_game_command", text="/say a\nb")["ok"]
            assert client.tool("send_chat", text="你好 MCP")["ok"]
            assert client.tool("send_game_command", text="/list")["ok"]
            assert server.received.get(timeout=6) == (4, "你好 MCP")
            assert server.received.get(timeout=6) == (3, "list")
            assert client.tool("release_control")["ok"]
            assert not client.tool("status")["controlled"]
            assert not client.tool("send_chat", text="do not send")["ok"]
            assert client.tool("acquire_control")["ok"]
        # The previous Agent closed stdin while it still owned control.
        with Mcp(release, args, env, root) as client:
            client.initialize()
            assert not await_value(lambda: (s if (s := client.tool("status"))["ok"] else None))["controlled"]
            assert client.tool("acquire_control")["ok"]
            assert client.tool("disconnect_session", session=session)["ok"]
            assert not client.tool("status")["sessions"]
            window.stdin.write("R")
            window.stdin.flush()
            assert lines.get(timeout=8).strip() == "revoked"
            assert not client.tool("status")["ok"]
            assert not client.tool("acquire_control")["ok"], "revoked settings still attach"
            window.stdin.write("Q")
            window.stdin.flush()
            assert window.wait(timeout=8) == 0
        assert not list(root.rglob("*.log")) and not list(root.rglob("chat-*.txt"))
        assert args[2] not in (root / "config.json").read_text(encoding="utf-8")
        print("PASS: MCP stdio, attach validation, exclusivity, live Minecraft chat/commands, release and disconnect, no log or token persistence")


if __name__ == "__main__":
    main()
