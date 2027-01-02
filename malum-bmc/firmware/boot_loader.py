"""Permanent tiny A/B boot loader (installed as /main.py, never replaced by updates).

Hardware reset safety:
  - RP2040 resets all GPIO pads with OE=0 (Hi-Z) and FUNCSEL=NULL.
  - This loader never touches GP2 (PW) or GP5 (D) before handing off to the slot.
  - If a pending update crashes on import/startup or is not confirmed over USB within
    90 s (causing a reset with boot_attempts >= 1), the loader automatically reverts to
    the fallback slot.
  - If the confirmed slot crashes, the loader logs <= 1 KB of the error, retries after
    3 s, falls back to the other slot (if populated) after 3 crashes within 10 minutes,
    and never stops trying. Ctrl-C disables the RP2040 watchdog and returns to REPL.
"""
import json
import os
import sys
import time

try:
    import io
except ImportError:
    io = None

try:
    import machine as _machine
except ImportError:
    _machine = None

BOOT_STATE_PATH = "/boot_state.json"
CRASH_LOG_PATH = "/last_crash.txt"
MAX_CRASH_LOG_BYTES = 1024
RETRY_DELAY_S = 3
CRASH_WINDOW_S = 600
CRASH_THRESHOLD = 3
WATCHDOG_CTRL_ADDR = 0x40058000
WATCHDOG_CTRL_ENABLE = 1 << 30
VALID_SLOTS = ("slot_a", "slot_b")
DEFAULT_STATE = {
    "active": "slot_a",
    "pending": None,
    "fallback": "slot_b",
    "boot_attempts": 0,
    "confirmed": True,
}


def disable_watchdog():
    """Clear RP2040 WATCHDOG CTRL.ENABLE (bit 30) so Ctrl-C/mpremote stays in REPL."""
    mod = sys.modules.get("machine") or _machine
    if mod is None or not hasattr(mod, "mem32"):
        return False
    try:
        mod.mem32[WATCHDOG_CTRL_ADDR] &= ~WATCHDOG_CTRL_ENABLE
        return True
    except Exception:
        return False


def _now_seconds():
    if hasattr(time, "ticks_ms"):
        return time.ticks_ms() // 1000
    return int(time.time())


def _slot_dir(root, slot):
    return (root.rstrip("/") + "/" + slot) if root != "/" else ("/" + slot)


def _slot_has_program(slot_dir):
    try:
        names = os.listdir(slot_dir)
    except OSError:
        return False
    return "main.mpy" in names or "main.py" in names


def _write_crash_log(exc, slot, path=CRASH_LOG_PATH):
    """Write at most 1 KB of crash information to flash without ever raising."""
    try:
        header = "slot=%s\n" % slot
        body = ""
        if hasattr(sys, "print_exception") and io is not None and hasattr(io, "StringIO"):
            buf = io.StringIO()
            sys.print_exception(exc, buf)
            body = buf.getvalue()
        else:
            body = repr(exc) + "\n"
        raw = (header + body).encode("utf-8")[:MAX_CRASH_LOG_BYTES]
        tmp = path + ".tmp"
        with open(tmp, "wb") as f:
            f.write(raw)
        if hasattr(os, "replace"):
            os.replace(tmp, path)
        else:
            os.rename(tmp, path)
    except Exception:
        pass


def load_boot_state(path=BOOT_STATE_PATH):
    try:
        with open(path, "r") as f:
            st = json.load(f)
        if isinstance(st, dict) and st.get("active") in VALID_SLOTS:
            return st
    except Exception:
        pass
    return dict(DEFAULT_STATE)


def save_boot_state(st, path=BOOT_STATE_PATH):
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(st, f)
    if hasattr(os, "replace"):
        os.replace(tmp, path)
    else:
        os.rename(tmp, path)


def select_slot(state_path=BOOT_STATE_PATH):
    """Choose the slot to boot and update boot_attempts / auto-rollback atomically."""
    st = load_boot_state(state_path)
    pending = st.get("pending")
    fallback = st.get("fallback") if st.get("fallback") in VALID_SLOTS else st.get("active", "slot_a")
    if pending in VALID_SLOTS:
        attempts = int(st.get("boot_attempts", 0))
        if attempts >= 1:
            # Previous boot into pending slot crashed or timed out without USB confirm.
            st["active"] = fallback
            st["pending"] = None
            st["boot_attempts"] = 0
            st["confirmed"] = True
            save_boot_state(st, state_path)
            return fallback, False, st
        st["boot_attempts"] = attempts + 1
        st["confirmed"] = False
        save_boot_state(st, state_path)
        return pending, True, st
    return st.get("active", "slot_a"), False, st


def rollback_state(state_path=BOOT_STATE_PATH):
    st = load_boot_state(state_path)
    fallback = st.get("fallback") if st.get("fallback") in VALID_SLOTS else "slot_a"
    if fallback == st.get("pending"):
        fallback = "slot_b" if fallback == "slot_a" else "slot_a"
    st["active"] = fallback
    st["pending"] = None
    st["boot_attempts"] = 0
    st["confirmed"] = True
    save_boot_state(st, state_path)
    return fallback, st


def _purge_slot_modules():
    for name in ("main", "config", "power_state", "link_rx", "blackbox",
                 "expansion", "trace_capture", "wifi_web", "updater", "textfilter"):
        if name in sys.modules:
            del sys.modules[name]


def _run_slot(slot_dir, is_pending, state_path):
    if slot_dir not in sys.path:
        sys.path.insert(0, slot_dir)
    import main as app_main
    if hasattr(app_main, "run_app"):
        app_main.run_app(is_pending=is_pending, state_path=state_path)
    else:
        import uasyncio as asyncio
        bmc = app_main.PicoBMC()
        asyncio.run(bmc.run())


def boot(root="/", state_path=BOOT_STATE_PATH, crash_log_path=CRASH_LOG_PATH,
         sleep_fn=None, time_fn=None, max_loops=None):
    do_sleep = sleep_fn if sleep_fn is not None else time.sleep
    now_s = time_fn if time_fn is not None else _now_seconds
    slot, is_pending, _ = select_slot(state_path)
    crash_times = []
    loops = 0
    while max_loops is None or loops < max_loops:
        loops += 1
        sdir = _slot_dir(root, slot)
        try:
            _run_slot(sdir, is_pending, state_path)
            return
        except KeyboardInterrupt:
            disable_watchdog()
            raise
        except Exception as exc:
            _write_crash_log(exc, slot, crash_log_path)
            if sdir in sys.path:
                sys.path.remove(sdir)
            _purge_slot_modules()
            if is_pending:
                slot, _ = rollback_state(state_path)
                is_pending = False
                crash_times = []
                continue
            t = now_s()
            crash_times = [ts for ts in crash_times if (t - ts) <= CRASH_WINDOW_S]
            crash_times.append(t)
            if len(crash_times) >= CRASH_THRESHOLD:
                other = "slot_b" if slot == "slot_a" else "slot_a"
                if _slot_has_program(_slot_dir(root, other)):
                    st = load_boot_state(state_path)
                    st["fallback"] = slot
                    st["active"] = other
                    st["pending"] = None
                    st["boot_attempts"] = 0
                    st["confirmed"] = True
                    try:
                        save_boot_state(st, state_path)
                    except Exception:
                        pass
                    slot = other
                    crash_times = []
            try:
                do_sleep(RETRY_DELAY_S)
            except KeyboardInterrupt:
                disable_watchdog()
                raise


if __name__ == "__main__":
    boot()
