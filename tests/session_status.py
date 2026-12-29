"""Record only the lock flag for the process's own Windows session."""
import ctypes
from ctypes import wintypes as wt

def lock_state():
    # WTS_INFO_CLASS.WTSSessionInfoEx, WTSINFOEX_LEVEL1_W, x64.
    # No account, window title or input data is recorded.
    if ctypes.sizeof(ctypes.c_void_p)!=8: return 'unknown'
    api=ctypes.windll.wtsapi32
    buf=ctypes.c_void_p()
    size=wt.DWORD()
    if not api.WTSQuerySessionInformationW(None,-1,25,ctypes.byref(buf),ctypes.byref(size)):
        return 'unknown'
    try:
        if size.value<20 or wt.DWORD.from_address(buf.value).value!=1: return 'unknown'
        flag=wt.DWORD.from_address(buf.value+16).value
        return {0:'locked',1:'unlocked'}.get(flag,'unknown')
    finally:
        api.WTSFreeMemory(buf)

if __name__=='__main__':print(lock_state())
