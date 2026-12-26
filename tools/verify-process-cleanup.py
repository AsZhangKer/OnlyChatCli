"""Verify the Windows client never leaves its embedded bridge process behind.

Covers both a normal --exit-after exit and a hard parent termination (which
skips C++ destructors, like closing the console window). Uses a disposable
LOCALAPPDATA so only workers spawned by this test are inspected.
"""
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time


class PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [
        ("dwSize", wintypes.DWORD),
        ("cntUsage", wintypes.DWORD),
        ("th32ProcessID", wintypes.DWORD),
        ("th32DefaultHeapID", ctypes.c_void_p),
        ("th32ModuleID", wintypes.DWORD),
        ("cntThreads", wintypes.DWORD),
        ("th32ParentProcessID", wintypes.DWORD),
        ("pcPriClassBase", wintypes.LONG),
        ("dwFlags", wintypes.DWORD),
        ("szExeFile", wintypes.WCHAR * 260),
    ]


def process_paths():
    kernel32 = ctypes.windll.kernel32
    kernel32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    snapshot = kernel32.CreateToolhelp32Snapshot(0x00000002, 0)
    if snapshot == wintypes.HANDLE(-1).value:
        raise OSError("CreateToolhelp32Snapshot failed")
    paths = {}
    try:
        entry = PROCESSENTRY32W()
        entry.dwSize = ctypes.sizeof(entry)
        ok = kernel32.Process32FirstW(snapshot, ctypes.byref(entry))
        while ok:
            pid = int(entry.th32ProcessID)
            handle = kernel32.OpenProcess(0x1000, False, pid)  # QUERY_LIMITED_INFORMATION
            if handle:
                try:
                    size = wintypes.DWORD(1024)
                    buf = ctypes.create_unicode_buffer(1024)
                    if kernel32.QueryFullProcessImageNameW(handle, 0, buf, ctypes.byref(size)):
                        paths[pid] = buf.value
                finally:
                    kernel32.CloseHandle(handle)
            ok = kernel32.Process32NextW(snapshot, ctypes.byref(entry))
    finally:
        kernel32.CloseHandle(snapshot)
    return paths


def worker_pids(worker_path):
    target = os.path.normcase(str(worker_path))
    return [pid for pid, path in process_paths().items() if os.path.normcase(path) == target]


def wait_worker(worker_path, present, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        pids = worker_pids(worker_path)
        if bool(pids) == present:
            return pids
        time.sleep(0.05)
    return worker_pids(worker_path)


def main():
    artifact = Path(sys.argv[1] if len(sys.argv) > 1 else "build/release/mistcraft.exe").resolve()
    with tempfile.TemporaryDirectory(prefix="mistcraft-cleanup-") as temp:
        root = Path(temp)
        exe = root / "mistcraft.exe"
        shutil.copy2(artifact, exe)
        local = root / "local"
        roaming = root / "roaming"
        local.mkdir()
        roaming.mkdir()
        env = dict(os.environ, MISTCRAFT_DATA_DIR=str(root), LOCALAPPDATA=str(local), APPDATA=str(roaming))

        marker, worker = subprocess.check_output(
            [exe, "--bridge-dir"], env=env, cwd=root, timeout=10, encoding="utf-8"
        ).strip().split(" ", 1)
        assert marker == "[embedded]", marker
        worker = Path(worker)

        # Normal exit: the bridge should have started and then gone away.
        proc = subprocess.Popen([exe, "--exit-after", "3"], env=env, cwd=root,
                                creationflags=subprocess.CREATE_NEW_CONSOLE)
        pids = wait_worker(worker, True, 2.5)
        assert pids, "embedded bridge did not start"
        assert proc.wait(timeout=12) == 0
        assert not wait_worker(worker, False, 3.0), "bridge left behind after normal exit"

        # Hard parent kill: skips destructors; the Job Object must still reap it.
        proc = subprocess.Popen([exe, "--exit-after", "60"], env=env, cwd=root,
                                creationflags=subprocess.CREATE_NEW_CONSOLE)
        pids = wait_worker(worker, True, 4.0)
        assert pids, "embedded bridge did not start for forced-exit test"
        proc.kill()
        proc.wait(timeout=8)
        assert not wait_worker(worker, False, 4.0), "bridge leaked after parent was killed"
        print("PASS: normal exit and forced parent termination leave no bridge process")


if __name__ == "__main__":
    main()
