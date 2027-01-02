#!/usr/bin/env python3
"""Supervise the reversible Windows USB filter session used by WSM's QEMU usb-host."""
from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import time
import traceback

from driver_pipe import driver_session, list_devices

APPLE_USB_ID = re.compile(
    r"^USB\\VID_05AC&PID_([0-9A-Fa-f]{4})\\[A-Za-z0-9_&.-]{1,200}$",
    re.IGNORECASE,
)
APPLE_HARDWARE_ID = re.compile(
    r"^USB\\VID_05AC&PID_([0-9A-Fa-f]{4})&REV_[0-9A-Fa-f]{4}$",
    re.IGNORECASE,
)
STILL_ACTIVE = 259
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000


def process_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.GetExitCodeProcess.argtypes = (wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD))
    kernel32.GetExitCodeProcess.restype = wintypes.BOOL
    kernel32.CloseHandle.argtypes = (wintypes.HANDLE,)
    handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not handle:
        return False
    try:
        code = wintypes.DWORD()
        return bool(kernel32.GetExitCodeProcess(handle, ctypes.byref(code)) and code.value == STILL_ACTIVE)
    finally:
        kernel32.CloseHandle(handle)


class State:
    def __init__(self, path: Path, instance_id: str):
        self.path = path
        self.record = {
            "phase": "starting",
            "message": "Preparing the reversible Windows USB driver session.",
            "pid": os.getpid(),
            "instance_id": instance_id,
            "updated_unix": time.time(),
        }
        self.save()

    def report(self, phase: str, message: str):
        self.record.update(phase=phase, message=message, updated_unix=time.time())
        self.save()

    def save(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        fd, name = tempfile.mkstemp(prefix=".wsm-usb-", suffix=".tmp", dir=self.path.parent)
        try:
            with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as stream:
                json.dump(self.record, stream, ensure_ascii=False)
                stream.write("\n")
            os.replace(name, self.path)
        finally:
            try:
                os.unlink(name)
            except FileNotFoundError:
                pass


def wait_for_owner(args) -> bool:
    while True:
        if args.stop_file.exists():
            return False
        if not process_alive(args.parent_pid):
            return False
        if not process_alive(args.qemu_pid):
            return False
        try:
            age = time.time() - args.heartbeat.stat().st_mtime
        except FileNotFoundError:
            return False
        if age > args.heartbeat_timeout:
            return False
        time.sleep(0.25)


def run(args) -> int:
    if args.powershell:
        os.environ["WSM_POWERSHELL"] = str(args.powershell)
    state = State(args.state_file, args.instance_id)
    match = APPLE_USB_ID.fullmatch(args.instance_id)
    if not match:
        state.report("error", "The selected Windows device is not an exact Apple USB composite instance.")
        return 2
    product = int(match.group(1), 16)
    if not 0x1290 <= product <= 0x12AF:
        state.report("error", "The selected Apple USB product is outside the supported iPhone/iPad range.")
        return 2

    devices = list_devices()
    candidates = [d for d in devices if str(d.get("id", "")).casefold() == args.instance_id.casefold()]
    if len(candidates) != 1:
        state.report("error", "The selected iPhone is not present as a Windows USB composite device.")
        return 2
    hardware_id = str(candidates[0].get("hardware_id", ""))
    hardware_match = APPLE_HARDWARE_ID.fullmatch(hardware_id)
    if not hardware_match or int(hardware_match.group(1), 16) != product:
        state.report("error", "The Windows hardware ID does not match the selected iPhone.")
        return 2

    try:
        with driver_session(args.driver_dir, args.instance_id, managed=True, report=state.report) as driver:
            selected = driver.expect("selected", timeout=45)
            if str(selected.get("instance_id", "")).casefold() != args.instance_id.casefold():
                raise RuntimeError("Windows selected a different USB device.")
            if str(selected.get("hardware_id", "")).casefold() != hardware_id.casefold():
                raise RuntimeError("The selected USB hardware identity changed.")
            state.record.update(
                hardware_id=hardware_id,
                hub_instance=selected.get("hub_instance"),
                hub_port=selected.get("hub_port"),
            )
            state.report("selected", "Device identity verified; preparing the temporary signed filter.")
            driver.stream.write(b"B")
            replug = driver.expect("replug", timeout=30)
            state.report("replug", "Unplug the iPhone and reconnect it to the same USB port once to activate the signed filter.")
            driver.expect("probe", timeout=int(replug.get("timeout_seconds", 90)) + 15)
            state.report("probe", "Windows attached the temporary filter; completing the USB handoff.")
            driver.stream.write(b"P")
            driver.expect("switch", timeout=30)
            state.report("ready", "Windows USB filter is active. WSM can now attach the iPhone to QEMU.")
            wait_for_owner(args)
            state.report("releasing", "Releasing the temporary USB filter and restoring the original Windows driver.")
    except Exception as exc:
        message = str(exc).strip() or type(exc).__name__
        state.report("error", message[:500])
        return 1

    # driver_session's context manager sends the release signal and waits for
    # the elevated worker to restore the original filter transaction.
    state.report("restored", "The original Windows USB driver configuration has been restored.")
    return 0


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--instance-id", required=True)
    parser.add_argument("--driver-dir", type=Path, required=True)
    parser.add_argument("--state-file", type=Path, required=True)
    parser.add_argument("--stop-file", type=Path, required=True)
    parser.add_argument("--heartbeat", type=Path, required=True)
    parser.add_argument("--parent-pid", type=int, required=True)
    parser.add_argument("--qemu-pid", type=int, required=True)
    parser.add_argument("--heartbeat-timeout", type=float, default=10.0)
    parser.add_argument("--powershell", type=Path)
    args = parser.parse_args(argv)
    try:
        return run(args)
    except Exception as exc:
        try:
            State(args.state_file, args.instance_id).report("error", str(exc)[:500])
        except Exception:
            pass
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
