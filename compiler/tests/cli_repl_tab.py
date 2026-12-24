"""Drive the actual editor, including redraw after ambiguous completion."""
import os
import pty
import re
import select
import subprocess
import sys
import time
import termios

master, slave = pty.openpty()
proc = subprocess.Popen([sys.argv[1], "repl"], stdin=slave, stdout=slave, stderr=slave,
                        env=dict(os.environ, TERM="xterm-256color"))
os.close(slave)


def rendered(out):
    # libedit can redraw a completion by returning to column one and
    # moving to column N (CSI n G) instead of writing a contiguous word.
    # Replay the ASCII edit lines so a jump to the wrong column still fails.
    # expect() already consumed the four-column >>> or ... prompt.
    lines = []
    for line in (b"    " + out).split(b"\n"):
        row = bytearray()
        col = 0
        for token in re.findall(rb"\x1b\[\d*G|.", line):
            if token.startswith(b"\x1b["):
                col = max(0, int(token[2:-1] or b"1") - 1)
            elif token == b"\r":
                col = 0
            elif token == b"\b":
                col = max(0, col - 1)
            elif token == b"\t":
                col += 8 - col % 8
            else:
                if col >= len(row):
                    row.extend(b" " * (col + 1 - len(row)))
                row[col] = token[0]
                col += 1
        lines.append(bytes(row))
    return b"\r\n".join(lines)


def expect(end, *parts):
    deadline = time.monotonic() + 6
    out = b""
    def complete():
        return out.endswith(end) or (out.endswith(b"\n") and rendered(out).endswith(end))

    while not complete() and time.monotonic() < deadline:
        if select.select([master], [], [], 0.1)[0]:
            data = os.read(master, 16384)
            if not data:
                break
            out += data
    if not complete() or any(part not in out and part not in rendered(out) for part in parts):
        raise AssertionError((out, end, parts))


def send(data):
    # The prompt can reach the master before libedit switches the slave
    # out of canonical mode. Avoid an extra line echoed by the terminal.
    deadline = time.monotonic() + 5
    while termios.tcgetattr(master)[3] & termios.ICANON:
        if time.monotonic() >= deadline:
            raise AssertionError("editor never entered raw input mode")
        time.sleep(0.001)
    os.write(master, data)


def command(text, *parts):
    send((text + "\n").encode())
    expect(b">>> ", *parts)


try:
    expect(b">>> ")
    command('21 + 5', b'\n26\r\n')
    command('17 + 3', b'\n20\r\n')
    command('\x1b[A\x1b[A', b'\n26\r\n')
    command('\x1b[A\x1b[A\x1b[B', b'\n26\r\n')
    command('10 + 3\x1bOA\x1bOB', b'\n13\r\n')
    command('val counts = {"pear": 2}')
    command('cou\t.ge\t("pear")', b"Some(value = 2)")
    command(':mo\te', b"interpret")
    command(':mode j\t')
    command('val word = "ёж"')
    command('wor\t.sca\t()', b"\n2\r\n")
    command(':help files.read_text("missing").map_e\t', b'T = Text, E = FileError')
    command(':type files.read_text("missing").map_e\t(e => e)', b'Result[Text, FileError]')
    command('[word][0].sca\t()', b'\n2\r\n')
    command('val rows = enumerate(word)')
    command('val cursor = rows.it\t()')
    command(':help cursor.ne\t', b'Some((item, rest)) or None')
    command('cursor.ne\t()', b'Some(value = ((0,')
    send(b':re\t')
    expect(b'>>> :re', b'reload', b'reset')
    command('load')
    command(':ty\t coun\t', b'Map[Text, Int]')
    command(':eff\t console.write_l\t("not printed")', b'\n[io]\r\n')
    command(':type counts.ge\t("pear")', b'Option[Int]')
    send(b'function double(input_number: Int) -> Int:\n')
    expect(b'... ')
    send(b'\tval amount = inp\t * 2\n')
    expect(b'... ', b'input_number * 2')
    send(b'\treturn amo\t\n')
    expect(b'... ', b'return amount')
    command('')
    command('doub\t(7)', b'\n14\r\n')
    send(b'function skip(inout source: Rea\t[Text]):\n')
    expect(b'... ', b'Reader[Text]')
    send(b'\tignore source.ne\t()\n')
    expect(b'... ', b'source.next()')
    command('')
    send(b'with val rows = files.lines(""):\n')
    expect(b'... ')
    send(b'\tignore rows.ne\t()\n')
    expect(b'... ', b'rows.next()')
    send(b'\twith val other = files.lines(""):\n')
    expect(b'... ')
    for reader in (b'rows', b'other'):
        send(b'\t\tignore ' + reader + b'.ne\t()\n')
        expect(b'... ', reader + b'.next()')
    command('')
    command('val scratch = 7')
    command(':va\t', b'val scratch: Int')
    command(':dr\t scr\t')
    command('val scratch = "reused"')
    command('scratch', b'\n"reused"\r\n')
    send(b':qui\t\n')
    # Drain terminal echo before libedit restores the tty in drain mode.
    expect(b":quit\r\n")
    if proc.wait(timeout=5) != 0:
        raise AssertionError("unexpected REPL failure")
finally:
    if proc.poll() is None:
        proc.kill()
        proc.wait()
    os.close(master)
