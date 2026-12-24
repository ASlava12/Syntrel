"""Independent Python oracle for the flat JSON Lines pilot."""
import json
import sys
import re
import select
import time


def fields(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError()
    for key, value in pairs:
        if not isinstance(value, str):
            raise ValueError()
        # json.loads accepts unpaired surrogate escapes. Text does not.
        key.encode("utf-8")
        value.encode("utf-8")
    return result


def lines(stream, timeout_ms):
    if timeout_ms is None:
        yield from iter(stream.readline, b"")
        return
    # Raw stdin, no buffered read-ahead. Account for a possible CRLF.
    while True:
        deadline = time.monotonic() + timeout_ms / 1000
        row = bytearray()
        while True:
            if not select.select([stream], [], [], max(0, deadline - time.monotonic()))[0]:
                yield None
                return
            byte = stream.read(1)
            if not byte:
                if row:
                    yield bytes(row)
                return
            row.extend(byte)
            if byte == b"\n":
                yield bytes(row)
                break


def summarize(stream, timeout_ms=None):
    counts = dict(debug=0, info=0, warn=0, error=0)
    offset = 0
    for number, raw in enumerate(lines(stream, timeout_ms), 1):
        if raw is None:
            return 124, b"", f"line {number}: stdin timed out\n".encode()
        content = raw[:-2] if raw.endswith(b"\r\n") else raw.removesuffix(b"\n")
        try:
            line = content.decode("utf-8")
        except UnicodeDecodeError as error:
            return 2, b"", f"line {number}: invalid UTF-8 at byte {offset + error.start}\n".encode()
        try:
            item = json.loads(line, object_pairs_hook=fields)
            if not isinstance(item, dict) or "message" not in item:
                raise ValueError()
            level = item["level"]
            if level not in ("DEBUG", "INFO", "WARN", "ERROR"):
                raise ValueError()
            counts[level.lower()] += 1
        except (ValueError, KeyError, RecursionError):
            return 2, b"", f"line {number}: invalid record\n".encode()
        offset += len(raw)
    return 0, (json.dumps(counts, separators=(",", ":")) + "\n").encode(), b""


def main(args):
    usage = (64, b"", b"Usage: log_summary [FILE | --timeout-ms MS]\n")
    if args and args[0] == "--timeout-ms":
        if len(args) != 2 or not re.fullmatch(r"[+-]?[0-9]{1,4096}", args[1]):
            return usage
        timeout = int(args[1])
        if not 0 <= timeout <= 4294967295:
            return usage
        return summarize(sys.stdin.buffer.raw, timeout)
    if len(args) > 1:
        return usage
    try:
        if not args:
            return summarize(sys.stdin.buffer)
        with open(args[0], "rb") as stream:
            return summarize(stream)
    except OSError:
        return 1, b"", b"cannot read input\n"


if __name__ == "__main__":
    status, out, err = main(sys.argv[1:])
    sys.stdout.buffer.write(out)
    sys.stderr.buffer.write(err)
    sys.exit(status)
