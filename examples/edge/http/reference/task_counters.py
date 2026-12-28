"""Darwin worker counters for the optional HTTP benchmark diagnostics."""
import ctypes
import os


# sys/proc_info.h, struct proc_taskinfo. The kernel exposes 32-bit counters.
class TaskInfo(ctypes.Structure):
    _fields_ = [(name, ctypes.c_uint64) for name in (
        "virtual_size", "resident_size", "total_user", "total_system",
        "threads_user", "threads_system",
    )] + [(name, ctypes.c_int32) for name in (
        "policy", "faults", "pageins", "cow_faults", "messages_sent", "messages_received",
        "syscalls_mach", "syscalls_unix", "csw", "threadnum", "numrunning", "priority",
    )]


def snapshot(pids):
    proc_pidinfo = ctypes.CDLL("/usr/lib/libproc.dylib", use_errno=True).proc_pidinfo
    proc_pidinfo.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_uint64, ctypes.c_void_p, ctypes.c_int]
    task_info = 4  # PROC_PIDTASKINFO
    data = {}
    for pid in pids:
        info = TaskInfo()
        size = ctypes.sizeof(info)
        ctypes.set_errno(0)
        if proc_pidinfo(int(pid), task_info, 0, ctypes.byref(info), size) != size:
            err = ctypes.get_errno()
            reason = os.strerror(err) if err else "incomplete task info"
            raise RuntimeError(f"proc_pidinfo failed for worker {pid}: {reason}")
        data[pid] = info.syscalls_unix, info.csw
    return data


def deltas(before, after):
    if not before or before.keys() != after.keys():
        raise RuntimeError("worker group changed during the run")
    # Each worker is freshly launched for one short trial.
    return {p: tuple((after[p][i] - before[p][i]) % (1 << 32) for i in range(2)) for p in before}


def totals(before, after):
    return tuple(map(sum, zip(*deltas(before, after).values())))
