"""Run a Windows test process on a private, inactive Win32 desktop."""

import argparse
import ctypes
from ctypes import wintypes as win
from contextlib import ExitStack
import os
import shutil
import subprocess
import sys
import uuid


def run(command):
    import msvcrt

    executable = shutil.which(command[0])
    if executable is None:
        raise FileNotFoundError(command[0])

    class StartupInfo(ctypes.Structure):
        _fields_ = [
            ("cb", win.DWORD), ("reserved", win.LPWSTR), ("desktop", win.LPWSTR),
            ("title", win.LPWSTR), ("x", win.DWORD), ("y", win.DWORD),
            ("width", win.DWORD), ("height", win.DWORD), ("columns", win.DWORD),
            ("rows", win.DWORD), ("fill", win.DWORD), ("flags", win.DWORD),
            ("show", win.WORD), ("reserved_size", win.WORD), ("reserved_ptr", win.LPVOID),
            ("stdin", win.HANDLE), ("stdout", win.HANDLE), ("stderr", win.HANDLE),
        ]

    class ProcessInfo(ctypes.Structure):
        _fields_ = [("process", win.HANDLE), ("thread", win.HANDLE),
                    ("process_id", win.DWORD), ("thread_id", win.DWORD)]

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    user = ctypes.WinDLL("user32", use_last_error=True)
    user.CreateDesktopW.argtypes = [win.LPCWSTR, win.LPCWSTR, win.LPVOID, win.DWORD, win.DWORD, win.LPVOID]
    user.CreateDesktopW.restype = win.HANDLE
    user.CloseDesktop.argtypes = [win.HANDLE]
    kernel.CreateProcessW.argtypes = [win.LPCWSTR, win.LPWSTR, win.LPVOID, win.LPVOID, win.BOOL,
                                      win.DWORD, win.LPVOID, win.LPCWSTR, ctypes.POINTER(StartupInfo),
                                      ctypes.POINTER(ProcessInfo)]
    kernel.CloseHandle.argtypes = [win.HANDLE]
    kernel.WaitForSingleObject.argtypes = [win.HANDLE, win.DWORD]
    kernel.WaitForSingleObject.restype = win.DWORD
    kernel.GetExitCodeProcess.argtypes = [win.HANDLE, ctypes.POINTER(win.DWORD)]

    name = "RadRay-Test-" + uuid.uuid4().hex
    with ExitStack() as resources:
        desktop = user.CreateDesktopW(name, None, None, 0, 0x10000000, None)  # GENERIC_ALL
        if not desktop:
            raise ctypes.WinError(ctypes.get_last_error())
        resources.callback(user.CloseDesktop, desktop)
        startup = StartupInfo(cb=ctypes.sizeof(StartupInfo), desktop=name, flags=0x100)  # STARTF_USESTDHANDLES
        null_input = resources.enter_context(open(os.devnull, "rb"))
        for field, stream in [("stdin", null_input), ("stdout", sys.stdout), ("stderr", sys.stderr)]:
            fd = os.dup(stream.fileno())
            resources.callback(os.close, fd)
            os.set_inheritable(fd, True)
            setattr(startup, field, msvcrt.get_osfhandle(fd))

        process = ProcessInfo()
        args = ctypes.create_unicode_buffer(subprocess.list2cmdline(command))
        if not kernel.CreateProcessW(executable, args, None, None, True, subprocess.CREATE_NO_WINDOW,
                                     None, None, ctypes.byref(startup), ctypes.byref(process)):
            raise ctypes.WinError(ctypes.get_last_error())
        resources.callback(kernel.CloseHandle, process.process)
        resources.callback(kernel.CloseHandle, process.thread)
        print(f"Test desktop: {name}", flush=True)
        if kernel.WaitForSingleObject(process.process, 0xFFFFFFFF) != 0:
            raise ctypes.WinError(ctypes.get_last_error())
        result = win.DWORD()
        if not kernel.GetExitCodeProcess(process.process, ctypes.byref(result)):
            raise ctypes.WinError(ctypes.get_last_error())
        return result.value


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if os.name != "nt" or not args.command:
        parser.error("a Windows host and a test command are required")
    sys.exit(run(args.command))
