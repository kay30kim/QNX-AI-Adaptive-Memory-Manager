"""Atomic status publication and concurrent observers on Windows and POSIX."""
import os
import json
from pathlib import Path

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


def publish(path, value):
    """Strict publication for reports/evidence; callers must not hide failures."""
    temp = path.with_suffix(path.suffix + '.tmp')
    temp.write_text(value if isinstance(value, str) else json.dumps(value, indent=2, allow_nan=False),
                    encoding='utf-8')
    atomic_replace(temp, path)


def status_conflict(error):
    # Only errors that leave the destination in place. ReplaceFileW 1176/1177
    # may have renamed/deleted it and must not be treated as a harmless reader.
    # https://learn.microsoft.com/windows/win32/api/winbase/nf-winbase-replacefilew
    return getattr(error, 'winerror', None) in (5, 32, 33, 1175)


def error_details(error, operation):
    """Useful host diagnostics without exception text, filenames or locals.

    Transport exceptions can embed API credentials. Keep numeric OS codes and
    repository source locations only; never serialize str(error)/args.
    """
    result = {'type': type(error).__name__, 'operation': operation}
    for field in ('errno', 'winerror'):
        value = getattr(error, field, None)
        if type(value) is int:
            result[field] = value
    root = Path(__file__).resolve().parents[1]
    trace, frame = [], error.__traceback__
    while frame is not None:
        try:
            name = Path(frame.tb_frame.f_code.co_filename).resolve().relative_to(root).as_posix()
        except ValueError:
            pass
        else:
            trace.append({'source': name, 'line': frame.tb_lineno,
                          'function': frame.tb_frame.f_code.co_name})
        frame = frame.tb_next
    result['trace'] = trace
    return result
