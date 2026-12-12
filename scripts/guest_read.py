def checked_read(reply, source, *, grep=False):
    status, output = reply
    if status == 0 or (grep and status == 1):
        return output
    reason = "no reply" if status is None else f"exit {status}"
    raise RuntimeError(f"guest read failed ({reason}) for {source}: {output[-400:]!r}")


def read_guest(run, *args, timeout=45, grep=False):
    return checked_read(run(*args, timeout), args[-1], grep=grep)
