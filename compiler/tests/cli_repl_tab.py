"""Drive the actual editor, including redraw after ambiguous completion."""
import os
import pty
import re
import select
import subprocess
import sys
import time
import termios

enable = b"\x1b[?2004h"
disable = b"\x1b[?2004l"
master, slave = pty.openpty()
original = termios.tcgetattr(slave)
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
    visible = out.replace(enable, b"").replace(disable, b"")
    if not complete() or any(part not in visible and part not in rendered(visible) for part in parts):
        raise AssertionError((out, end, parts))
    return out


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
    assert enable in expect(b">>> ")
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
    command('from std import reader')
    command(':help Inp\t.ne\t', b'function next(inout self: Self) -> Option[Item]')
    command(':help Lis\t.ge\t', b'List[T].get(index) -> Option[T]')
    command(':help reader.Lookahead.read_w\t', b'Collect up to count matching items.')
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
    # Paste stays editable. Input markers may cross read boundaries, and a
    # trailing newline in the clipboard must not submit any part of the cell.
    for mode in ("interpret", "jit"):
        command(":mode " + mode)
        command("\x1b[200~[1, 2, 3]\n    |> (xs => xs.length())\x1b[201~", b"\n3\r\n")
    # Repeat the whole cell from history, including its import.
    command("\x1b[200~from std import iter\nrange(3)\n    |> iter.nth(it, 2)\x1b[201~", b"Some(value = 2)")
    command("\x1b[A", b"Some(value = 2)")
    send(b"\x1b[200~range(10)\r\n    |> iter.nth(it, 5)\x1b[20")
    send(b"1~")
    assert disable not in expect(b"5)")
    send(b"\r")
    assert disable in expect(b">>> ", b"Some(value = 5)")
    command("\x1b[A", b"Some(value = 5)")
    command("\x1b[200~1 +\x1b[201~ 9", b"\n10\r\n")
    command('\x1b[200~"""a\r\nb\rc\n\nd"""\x1b[201~', b'"a\\nb\\nc\\n\\nd"')
    send('\x1b[200~val title = "ёж猫"\n\ntitle\n\x1b[201~'.encode())
    send(b"\n")
    result = expect(b">>> ", '"ёж猫"'.encode())
    assert result.count(disable) == 1
    command("title", '"ёж猫"'.encode())
    command("\x1b[200~val invalid = 1\ninvalid + true\x1b[201~", b"error[E_TYPE]")
    command("invalid", b"error[E_NAME]")
    command('val scratch = 7')
    command(':va\t', b'val scratch: Int')
    command(':dr\t scr\t')
    command('val scratch = "reused"')
    command('scratch', b'\n"reused"\r\n')
    send(b':qui\t\n')
    # Drain terminal echo before libedit restores the tty in drain mode.
    expect(disable, b":quit\r\n")
    if proc.wait(timeout=5) != 0:
        raise AssertionError("unexpected REPL failure")
    restored = termios.tcgetattr(master)
    assert restored[0] == original[0] and restored[3] == original[3], (original, restored)
finally:
    if proc.poll() is None:
        proc.kill()
        proc.wait()
    os.close(master)
