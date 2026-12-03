"""Keep a bounded experiment awake; restore this thread's state on every exit."""
from contextlib import contextmanager
import os


class PowerConditionError(ValueError):
    pass


def power_status():
    if os.name != 'nt':
        return {'ac_connected':None,'battery_percent':None}
    import ctypes
    from ctypes import wintypes
    class Status(ctypes.Structure):
        _fields_=[('ac',wintypes.BYTE),('flags',wintypes.BYTE),
                  ('percent',wintypes.BYTE),('saver',wintypes.BYTE),
                  ('life',wintypes.DWORD),('full',wintypes.DWORD)]
    value=Status()
    if not ctypes.windll.kernel32.GetSystemPowerStatus(ctypes.byref(value)):
        raise PowerConditionError('Cannot read Windows power status; connect AC power and retry.')
    return {'ac_connected':True if value.ac==1 else False if value.ac==0 else None,
            'battery_percent':value.percent if value.percent<=100 else None}


def check_power(require_ac=False, status=None):
    status=power_status() if status is None else status
    if status['ac_connected'] is False and (require_ac or
            (status['battery_percent'] is not None and status['battery_percent']<=15)):
        raise PowerConditionError('Connect the charger before this QNX experiment (long run or battery at/below 15%). No VM or API request started.')
    if require_ac and os.name=='nt' and status['ac_connected'] is None:
        raise PowerConditionError('AC power could not be confirmed; check the charger before this long QNX experiment.')
    return status


@contextmanager
def keep_awake(set_state=None):
    if set_state is None:
        if os.name != 'nt':
            yield False
            return
        import ctypes
        set_state = ctypes.WinDLL('kernel32', use_last_error=True).SetThreadExecutionState
        set_state.argtypes = (ctypes.c_uint,)
        set_state.restype = ctypes.c_uint
    # No display, away-mode or permanent power-plan changes. Explicit user
    # sleep and critical-battery actions still take precedence.
    previous = set_state(0x80000001)  # ES_CONTINUOUS | ES_SYSTEM_REQUIRED
    if not previous:
        raise OSError('Windows rejected the experiment wake request')
    try:
        yield True
    finally:
        if not set_state(previous | 0x80000000):
            raise OSError('Windows could not restore the thread execution state')


if __name__=='__main__':
    import sys
    try:check_power('--require-ac' in sys.argv)
    except PowerConditionError as error:
        print(str(error),file=sys.stderr)
        raise SystemExit(2)
