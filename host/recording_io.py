"""Atomic status publication and concurrent observers on Windows and POSIX."""
import os

if os.name == 'nt':
    import ctypes
    from ctypes import wintypes
    import msvcrt

    _kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)
    _create_file = _kernel32.CreateFileW
    _create_file.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                            wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE)
    _create_file.restype = wintypes.HANDLE
    _close_handle = _kernel32.CloseHandle
    _close_handle.argtypes = (wintypes.HANDLE,)
    _close_handle.restype = wintypes.BOOL
    _replace_file = _kernel32.ReplaceFileW
    _replace_file.argtypes = (wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.LPCWSTR,
                             wintypes.DWORD, wintypes.LPVOID, wintypes.LPVOID)
    _replace_file.restype = wintypes.BOOL


def open_recording(path):
    """Read without preventing a producer from replacing this file."""
    if os.name != 'nt':
        return path.open('rb')
    # GENERIC_READ; FILE_SHARE_READ | WRITE | DELETE; OPEN_EXISTING.
    handle = _create_file(str(path), 0x80000000, 0x1 | 0x2 | 0x4, None, 3, 0x80, None)
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        fd = msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY)
    except BaseException:
        _close_handle(handle)
        raise
    try:
        return os.fdopen(fd, 'rb')  # closes the Windows handle too
    except BaseException:
        os.close(fd)
        raise


def atomic_replace(source, target):
    """Publish a complete file without interrupting readers of its predecessor.

    Windows os.replace uses MoveFileExW, which rejects an open destination even
    with delete sharing. ReplaceFileW supports readers opened by open_recording.
    No unlink gap, busy wait, or retry sleep is added to the control loop.
    """
    if os.name != 'nt':
        source.replace(target)
        return
    if _replace_file(str(target), str(source), None, 0, None, None):
        return
    error = ctypes.get_last_error()
    if error == 2 and not target.exists():  # first publication has no predecessor
        source.replace(target)
        return
    raise ctypes.WinError(error)
