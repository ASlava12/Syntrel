"""Run the tutorial in a clean workspace and compare all three execution modes."""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

cli = Path(sys.argv[1]).resolve()
examples = Path(sys.argv[2]).resolve()

with tempfile.TemporaryDirectory() as work:
    root = Path(work) / "Мои примеры"
    shutil.copytree(examples, root)

    def run(*cmd, status=0, stdin=""):
        p = subprocess.run(cmd, input=stdin, text=True, capture_output=True, timeout=30, cwd=root)
        assert p.returncode == status, p
        return p

    # Verify the exact exercise and demonstrate why the second clause matters.
    exercises = (examples.parent / "exercises.md").read_text(encoding="utf-8")
    distance = re.search(r"^```text\n(function distance.*?[\n])^```$", exercises, re.MULTILINE | re.DOTALL)[1]
    numbers = (root / "numbers.lsyn").read_text(encoding="utf-8")
    trial = Path(work) / "distance.lsyn"
    def prove_distance(code, status=0):
        trial.write_text(numbers + "\n" + code, encoding="utf-8")
        return run(cli, "prove", trial, "distance", status=status)

    assert "PROVED:" in prove_distance(distance).stdout
    stub = distance.replace("return b - a", "return 0").replace("return a - b", "return 0")
    assert "E_COUNTEREXAMPLE" in prove_distance(stub, 1).stderr
    weak = stub.replace("    ensures result == a - b or result == b - a\n", "")
    assert "PROVED:" in prove_distance(weak).stdout

    # Follow the introductory project in its own directory, including
    # implicit main.lsyn discovery and the error path with a Unicode argument.
    project = root / "Мой первый проект"
    run(cli, "init", project)
    def weather(*cmd, status=0):
        result = subprocess.run(cmd, text=True, capture_output=True, timeout=30, cwd=project)
        assert result.returncode == status, result
        return result

    assert weather(cli, "start").stdout == "Hello, World!\n"
    # Use the snippets a reader copies, including the two intermediate programs.
    lesson = (examples.parent / "first-project.md").read_text(encoding="utf-8")
    snippets = re.findall(r"^```text\n(.*?)^```$", lesson, re.MULTILINE | re.DOTALL)
    steps = ("main", "weather", "main", "main", "weather_test")
    assert len(snippets) == len(steps), "Update steps for first-project.md"
    for index, (name, code) in enumerate(zip(steps, snippets)):
        (project / (name + ".lsyn")).write_text(code, encoding="utf-8")
        if index in (0, 2):
            weather(cli, "check")
            assert weather(cli, "start").stdout == "Дней с морозом: 2\n"
    for source in (root / "weather").glob("*.lsyn"):
        assert (project / source.name).read_bytes() == source.read_bytes(), source
    weather(cli, "check")
    assert "3 passed, 0 failed" in weather(cli, "test").stdout
    assert "3 passed, 0 failed" in weather(cli, "test", "--both").stdout
    weather(cli, "build", ".", "weather-app")
    for cmd in ((cli, "start", "."), (cli, "start-jit", "."), (project / "weather-app",)):
        assert weather(*cmd, "-3", "0", "4", "-1").stdout == "Дней с морозом: 2\n"
        assert weather(*cmd).stdout == "Дней с морозом: 0\n"
        failure = weather(*cmd, "4", "снег", status=2)
        assert not failure.stdout and failure.stderr == "Ожидалось целое число, получено «снег»\n", failure

    # Inspect the actual task example without touching files or running its tasks.
    task_code = (root / "parallel.lsyn").read_text().split("@entry")[0]
    for mode in ([], ["--jit"]):
        query = task_code + '\n:effects measure("missing-a", "missing-b")\n'
        result = run(cli, "repl", *mode, stdin=query)
        assert result.stdout == "[io, suspend]\n" and not result.stderr, result

    for source in root.glob("*.lsyn"):
        run(cli, "check", source.name)
    # The batch version must preserve positions even with room for just two
    # list items. Test an error on either side of the batch boundary.
    for name, flags in (("numbered_input", ()), ("batch_input", ("--list-elements", "2"))):
        source = name + ".lsyn"
        run(cli, "build", *flags, source, name)
        for cmd in ((cli, "start", *flags, source), (cli, "start-jit", *flags, source), (root / name,)):
            for data, status, out, err in (
                    (b"", 0, b"", b""),
                    ("яблоко\r\n\npear".encode(), 0, "1: яблоко\n2: \n3: pear\n".encode(), b""),
                    (b"ok\n\xff\nlater", 1, b"1: ok\n", "Ошибка чтения строки 2: InvalidUtf8\n".encode()),
                    (b"a\nb\n\xff", 1, b"1: a\n2: b\n", "Ошибка чтения строки 3: InvalidUtf8\n".encode()),
                    (b"x\n" * 256, 0, b"".join(f"{i}: x\n".encode() for i in range(1, 257)), b"")):
                p = subprocess.run(cmd, input=data, capture_output=True, timeout=30, cwd=root)
                assert (p.returncode, p.stdout, p.stderr) == (status, out, err), p
    source = "runs.lsyn"
    flags = ("--list-elements", "1")
    run(cli, "build", *flags, source, "runs")
    for cmd in ((cli, "start", *flags, source), (cli, "start-jit", *flags, source), (root / "runs",)):
        for data, status, out, err in (
                (b"", 0, "", ""),
                ("я\r\nя\n\n\nя".encode(), 0, "2: я\n2: \n1: я\n", ""),
                (b"a\nb\na", 0, "1: a\n1: b\n1: a\n", ""),
                (b"\xff", 1, "", "Ошибка чтения: InvalidUtf8\n"),
                (b"x\n" * 1000, 0, "1000: x\n", ""),
                (b"x\nx\nq\n\xff", 1, "2: x\n", "Ошибка чтения: InvalidUtf8\n")):
            p = subprocess.run(cmd, input=data, capture_output=True, timeout=15, cwd=root)
            assert (p.returncode, p.stdout, p.stderr) == (status, out.encode(), err.encode()), p
    source = "error_lines.lsyn"
    run(cli, "build", source, "error_lines")
    for cmd in ((cli, "start", source), (cli, "start-jit", source), (root / "error_lines",)):
        for data, status, out, err in (
                (b"", 0, "", ""),
                (b"INFO ERROR one\n", 0, "", ""),
                ("ok\r\nERROR сбой\n\nERROR ещё".encode(), 0, "2: ERROR сбой\n4: ERROR ещё\n", ""),
                (b"ERROR one\nERROR two\n\xff", 1, "1: ERROR one\n2: ERROR two\n", "Ошибка чтения строки 3: InvalidUtf8\n")):
            p = subprocess.run(cmd, input=data, capture_output=True, timeout=15, cwd=root)
            assert (p.returncode, p.stdout, p.stderr) == (status, out.encode(), err.encode()), p
    source = "first_error.lsyn"
    run(cli, "build", source, "first_error")
    for cmd in ((cli, "start", source), (cli, "start-jit", source), (root / "first_error",)):
        for data, status, out, err in (
                (b"", 0, "Ошибок нет\n", ""),
                (b"INFO ERROR test\n", 0, "Ошибок нет\n", ""),
                ("INFO ok\r\n\nERROR сбой".encode(), 0, "3: ERROR сбой\n", ""),
                (b"ERROR one\nERROR two\n\xff", 0, "1: ERROR one\n", ""),
                (b"ok\n\xff\nERROR two", 1, "", "Ошибка чтения строки 2: InvalidUtf8\n")):
            p = subprocess.run(cmd, input=data, capture_output=True, timeout=15, cwd=root)
            assert (p.returncode, p.stdout, p.stderr) == (status, out.encode(), err.encode()), p
    source = "number_position.lsyn"
    run(cli, "build", source, "number_position")
    for cmd in ((cli, "start", source), (cli, "start-jit", source), (root / "number_position",)):
        for data, status, out, err in (
                (b"", 0, "Нет числа\n", ""),
                (b"no\n-\n", 0, "Нет числа\n", ""),
                ("данные\r\n\n -42 ".encode(), 0, "3: -42\n", ""),
                (b"0\n1\n\xff", 0, "1: 0\n", ""),
                (b"no\n\xff\n42", 1, "", "Ошибка чтения строки 2: InvalidUtf8\n")):
            p = subprocess.run(cmd, input=data, capture_output=True, timeout=15, cwd=root)
            assert (p.returncode, p.stdout, p.stderr) == (status, out.encode(), err.encode()), p
    source = "resolve.lsyn"
    run(cli, "build", source, "resolve")
    for cmd in ((cli, "start", source), (cli, "start-jit", source), (root / "resolve",)):
        base = "https://example.org/a/b?q"
        assert run(*cmd, base, "../v1", "#page", "?", "//cdn.example.org/x").stdout == (
            "https://example.org/v1\nhttps://example.org/a/b?q#page\n"
            "https://example.org/a/b?\nhttps://cdn.example.org/x\n")
        assert run(*cmd, "relative", "x", status=2).stderr
        assert run(*cmd, base, "x%", status=1).stderr

    source = "first_number.lsyn"
    run(cli, "build", source, "first_number")
    for cmd in ((cli, "start", source), (cli, "start-jit", source), (root / "first_number",)):
        for data, status, out, err in (
                (b"", 0, "Нет числа\n", ""),
                (b"42\n", 0, "Нет числа\n", ""),
                (b"data\nno", 0, "Нет числа\n", ""),
                (b"1\ndata\r\nno\n -42 \n99\n", 0, "-42\n", ""),
                (b"data\n0\n\xff", 0, "0\n", ""),
                (b"\xff\ndata\n42", 1, "", "Ошибка чтения: InvalidUtf8\n"),
                (b"data\n\xff\n42", 1, "", "Ошибка чтения: InvalidUtf8\n")):
            p = subprocess.run(cmd, input=data, capture_output=True, timeout=15, cwd=root)
            assert (p.returncode, p.stdout, p.stderr) == (status, out.encode(), err.encode()), p
    run(cli, "build", "balances.lsyn", "balances")
    for cmd in ((cli, "start", "balances.lsyn"), (cli, "start-jit", "balances.lsyn"), (root / "balances",)):
        assert run(*cmd).stdout == "5 -> 15\n-2 -> 13\n4 -> 17\n"
    for name in ("partition_readings", "optional_count"):
        for mode in ("start", "start-jit"):
            run(cli, mode, name + ".lsyn")
        run(cli, "build", name + ".lsyn", name)
        run(root / name)
    for mode in ([], ["--jit"], ["--both"], ["--aot"]):
        assert "3 passed, 0 failed" in run(cli, "test", *mode, "stats_test.lsyn").stdout
    repl = run(cli, "repl", stdin="val x = 6\nx * 7\n:type x\n:mode jit\nx * 7\n:quit\n")
    assert repl.stdout.splitlines() == ["42", "Int", "42"], repl
    # A list of pending Results must be consumed within the same REPL cell.
    guide = (examples.parent / "README.md").read_text(encoding="utf-8")
    blocks = re.findall(r"^```text\n(.*?)^```", guide, re.M | re.S)
    for name, marker in (("log_fields", "val fields = text.split_n(line,"),
                         ("person", "val person = do -> Option[(Text, Text, Text)]"),
                         ("next_field", "assert iter.next(inout fields)"),
                         ("result_fields", "val fields = text.rsplit_whitespace_n(line,"),
                         ("command_fields", "val fields = text.split_whitespace_n(command,")):
        snippet, = [block for block in blocks if marker in block]
        source = name + ".lsyn"
        with (root / source).open("x", encoding="utf-8") as script:
            script.write(snippet)
        run(cli, "build", source, name)
        expected = ""
        if name == "person":
            output, = [block for block in blocks if block.startswith("Alice, 25, Berlin\n")]
            assert output.splitlines() == ["Alice, 25, Berlin", "Укажите имя, возраст и город",
                                           "Анна, 28, Нижний Новгород"]
            expected = output
        for cmd in ((cli, "start", source), (cli, "start-jit", source), (root / name,)):
            result = run(*cmd)
            assert result.stdout == expected and not result.stderr, result
    numbered, = [block for block in blocks if "reader.find_map_numbered(inout numbered" in block]
    (root / "two_numbers.lsyn").write_text(numbered, encoding="utf-8")
    run(cli, "build", "two_numbers.lsyn", "two_numbers")
    for cmd in ((cli, "start", "two_numbers.lsyn"), (cli, "start-jit", "two_numbers.lsyn"), (root / "two_numbers",)):
        result = run(*cmd, stdin="2026\ndata\nнет\n42\n\n-7\n")
        assert not result.stdout and not result.stderr, result
    search, = [block for block in blocks if "list.find(values, n => n > 3)" in block]
    builtin, = [block for block in blocks if ":help Iterator.next" in block]
    variants, = [block for block in blocks if ":help FileError.InvalidUtf8" in block]
    fields, = [block for block in blocks if ":help Message.payload" in block]
    contract, = [block for block in blocks if ":help last_digit" in block]
    inherited, = [block for block in blocks if ":help Pages.get" in block]
    for mode in ([], ["--jit"]):
        repl = run(cli, "repl", *mode, stdin=search + ":quit\n")
        assert not repl.stderr and repl.stdout.splitlines() == ["Option[Int].Some(value = 5)", "1"], repl
        repl = run(cli, "repl", *mode, stdin=variants + fields + 'Packet("Привет").payload\n:quit\n')
        assert not repl.stderr and repl.stdout.splitlines() == [
            "Some(value: T)", "None", "Err(error: E)", "InvalidUtf8(offset: UInt[64])",
            "payload", "payload: T", "Содержимое пакета.", "payload: Text", "Содержимое пакета.", '"Привет"',
        ], repl
        repl = run(cli, "repl", *mode, stdin=contract + ":quit\n")
        assert not repl.stderr and repl.stdout.splitlines() == [
            "function last_digit(n: Int) -> Int:",
            "    requires n >= 0",
            "    ensures result >= 0 and result < 10",
            "    effects []", "2",
        ], repl
        repl = run(cli, "repl", *mode, stdin=builtin + inherited + ":quit\n")
        assert not repl.stderr and repl.stdout.splitlines() == [
            "interface Input[Item]:",
            "  function next(inout self: Self) -> Option[Item]",
            "function next(self: Self) -> Option[(Item, Self)]",
            "get", "remaining",
            "function get(inout self: Self) -> Option[List[Item]]",
        ], repl
    for mode in ("run", "jit"):
        for args, result in [(("square", "12"), "144"), (("next_byte", "255"), "0"),
                             (("clamp", "18", "0", "10"), "10")]:
            assert run(cli, mode, "numbers.lsyn", *args).stdout.strip() == result
        failure = run(cli, mode, "numbers.lsyn", "clamp", "18", "10", "0", status=1)
        assert "E_PRECONDITION" in failure.stderr, failure

    (root / "values.txt").write_text("12\n\n -4 \n")
    (root / "bad.txt").write_text("12\nошибка\n")
    (root / "a.txt").write_text("abc")
    (root / "b.txt").write_text("Я")
    cases = {
        "labels": [((), "чай\nкофе", 0)],
        "hello": [((), "Привет, Мир!", 0)],
        "powers": [((), "\n".join(f"2 ** {n} = {2 ** n}" for n in range(6)), 0)],
        "readings": [((), "Сумма: 15\nЧетвёртого значения нет", 0)],
        "preview": [((" чай, кофе ,вода,сок", "один", "a,,б"), "чай | кофе | вода\nодин\na |  | б", 0)],
        "tags": [(("  наука ", "", "  ", "код", "🍏"), "наука, код, 🍏", 0),
                 ((), "", 0), ((" один ",), "один", 0)],
        "ranking": [((), "Анна: 10\nИра: 9\nБорис: 9", 0)],
        "bounds": [((), "1 4 3\nАнна\nИра\nБорис", 0)],
        "pipeline": [((), "Сумма квадратов: 25\nПервое: 3\nПустой список", 0)],
        "report": [(("12", "-4"), "Среднее: 8/2", 0), ((), "Нет измерений", 0),
                   (("3", "x"), "Ожидались целые числа", 2)],
        "files": [(("values.txt",), "Среднее: 8/2", 0), (("missing",), "Не удалось прочитать missing", 1),
                  (("bad.txt",), "bad.txt:2: ожидалось целое число", 2), ((), "Укажите один файл", 2)],
        "parallel": [(("a.txt", "b.txt"), '{"left":3,"right":2}', 0),
                     (("missing", "b.txt"), "Ошибка чтения", 1), ((), "Укажите два файла", 2)],
    }
    if sys.argv[3:] == ["1"] and Path("/usr/bin/sort").is_file():
        cases["sort_lines"] = [((), "apple\npear", 0)]
    for name, calls in cases.items():
        source = name + ".lsyn"
        run(cli, "build", source, name)
        for args, expected, code in calls:
            for cmd in ((cli, "start", source), (cli, "start-jit", source), (root / name,)):
                p = run(*cmd, *args, status=code)
                assert p.stdout == expected + "\n" and not p.stderr, p

    source = "save_report.lsyn"
    run(cli, "build", source, "save_report")
    for cmd in ((cli, "start", source), (cli, "start-jit", source), (root / "save_report",)):
        target = root / "отчёт.txt"
        target.write_bytes(b"old")
        p = run(*cmd, target, "Готово")
        assert not p.stdout and not p.stderr and target.read_bytes() == "Готово\n".encode(), p
        p = run(*cmd, root, "ошибка", status=1)
        assert not p.stdout and p.stderr == "Не удалось сохранить отчёт\n", p
        p = run(*cmd, status=2)
        assert not p.stdout and p.stderr == "Укажите путь и текст отчёта\n", p
        assert not list(root.glob(".syntrel-write-*"))

    source = "packet.lsyn"
    run(cli, "build", source, "packet")
    header = b"\x01\x1f\x90\x04\x00"
    for cmd in ((cli, "start", source), (cli, "start-jit", source), (root / "packet",)):
        (root / "packet.bin").write_bytes(header + b"\xff\0ab")
        p = run(*cmd, "packet.bin")
        assert p.stdout == "Порт 8080, байтов данных 4\n" and not p.stderr, p
        for data, msg in [(b"", "Нет версии"), (b"\x02", "Неизвестная версия"),
                          (header[:2], "Нет порта"), (header[:4], "Нет длины"),
                          (header, "Неверная длина данных"), (header + b"extra", "Неверная длина данных")]:
            (root / "packet.bin").write_bytes(data)
            p = run(*cmd, "packet.bin", status=2)
            assert not p.stdout and p.stderr == msg + "\n", p

    # Four outputs from a billion-element source with a one-element list budget.
    source = "lazy_squares.lsyn"
    budget = ("--list-elements", "1")
    run(cli, "build", *budget, source, "lazy_squares")
    for cmd in ((cli, "start", *budget, source), (cli, "start-jit", *budget, source), (root / "lazy_squares",)):
        p = run(*cmd)
        assert p.stdout == "0\n4\n16\n36\n" and not p.stderr, p

    source = "checked_balances.lsyn"
    run(cli, "build", source, "checked_balances")
    for cmd in ((cli, "start", source), (cli, "start-jit", source), (root / "checked_balances",)):
        p = run(*cmd)
        assert not p.stdout and not p.stderr, p
        prefix = "Остаток: 15\nОстаток: 13\n"
        p = run(*cmd, "5", "-2", "4")
        assert p.stdout == prefix + "Остаток: 17\n" and not p.stderr, p
        p = run(*cmd, "5", "-2", "x", "4", "y", status=2)
        assert p.stdout == prefix and p.stderr == "Ожидалось число, получено «x»\n", p

    source = "sum_squares.lsyn"
    budget = ("--list-elements", "1")
    run(cli, "build", *budget, source, "sum_squares")
    for cmd in ((cli, "start", *budget, source), (cli, "start-jit", *budget, source), (root / "sum_squares",)):
        for fields, expected in ((" 3, -4, 5", 50), (",".join(["2"] * 100), 400), ("0", 0)):
            p = run(*cmd, fields)
            assert p.stdout == f"Сумма квадратов: {expected}\n" and not p.stderr, p
        for fields, rejected in (("1, x ,y", "x"), ("1,,3", "")):
            p = run(*cmd, fields, status=2)
            assert not p.stdout and p.stderr == f"Ожидалось число, получено «{rejected}»\n", p

    source = "fields.lsyn"
    run(cli, "build", source, "fields")
    for cmd in ((cli, "start", source), (cli, "start-jit", source), (root / "fields",)):
        p = run(*cmd, " 12,-4, 7")
        assert p.stdout == "Сумма: 15\n" and not p.stderr, p
        for line, index in [("", 1), (",2", 1), ("3,,7", 2), ("3,7,", 3), ("3,я", 2)]:
            p = run(*cmd, line, status=2)
            assert not p.stdout and p.stderr == f"Поле {index}: ожидалось целое число\n", p

    source = "setting.lsyn"
    run(cli, "build", source, "setting")
    for cmd in ((cli, "start", source), (cli, "start-jit", source), (root / "setting",)):
        p = run(*cmd, " url =a=b", "имя=Дима", "пусто=", "ключ= значение ")
        assert p.stdout == "url: a=b\nимя: Дима\nпусто: \nключ:  значение \n" and not p.stderr, p
        for line, message in [("x", "Ожидалось имя=значение"), ("  =42", "Пустое имя")]:
            p = run(*cmd, line, "unused=x", status=2)
            assert not p.stdout and p.stderr == message + "\n", p

    source = "ports.lsyn"
    run(cli, "build", source, "ports")
    for cmd in ((cli, "start", source), (cli, "start-jit", source), (root / "ports",)):
        for name, port in (("http", 80), ("https", 443)):
            p = run(*cmd, name)
            assert p.stdout == f"localhost:{port}\n" and not p.stderr, p
        for args, message in [((), "Укажите сервис"), (("ssh",), "Неизвестный сервис: ssh"),
                              (("http", "https"), "Укажите один сервис")]:
            p = run(*cmd, *args, status=2)
            assert not p.stdout and p.stderr == message + "\n", p

    # A two-element list budget accommodates the distinct keys, not all lines.
    source = "frequencies.lsyn"
    budget = ("--list-elements", "2")
    run(cli, "build", *budget, source, "frequencies")
    stream = "Зима\r\n Лето \nЗима\n" * 50 + "Лето"
    (root / "seasons.txt").write_text(stream)
    for command in ((cli, "start", *budget, source), (cli, "start-jit", *budget, source),
                    (root / "frequencies",)):
        expected = "Зима: 100\nЛето: 51\n"
        assert run(*command, stdin=stream).stdout == expected
        assert run(*command, "seasons.txt").stdout == expected
        assert run(*command, stdin="b\na\n").stdout == "a: 1\nb: 1\n"
        assert run(*command).stdout == ""
        for bad in (b"ok\n\xff\n", b"ok\n" + b"x" * 4097):
            p = subprocess.run(command, input=bad, capture_output=True, cwd=root, timeout=10)
            assert p.returncode == 1 and not p.stdout and p.stderr.decode() == "Ошибка чтения\n", p

    # At the application limit, existing keys still work and the next
    # distinct key fails before the runtime list budget is exceeded.
    run(cli, "build", "--list-elements", "128", source, "bounded")
    keys = "".join(f"k{i:03}\n" for i in range(128))
    for command in ((cli, "start", "--list-elements", "128", source),
                    (cli, "start-jit", "--list-elements", "128", source), (root / "bounded",)):
        ok = run(*command, stdin=keys + " k127 \n")
        assert ok.stdout.startswith("k127: 2\n") and len(ok.stdout.splitlines()) == 128, ok
        failed = run(*command, stdin=keys + "extra\n", status=2)
        assert not failed.stdout and failed.stderr == "Превышен лимит групп: 128\n", failed


    source = "positive.lsyn"
    run(cli, "build", source, "positive")
    for args, content, status, out, err in (
        ((), None, 64, "", "positive FILE\n"),
        (("absent",), None, 1, "", "Ошибка чтения\n"),
        (("reading",), "  42\r\n", 0, "42\n", ""),
        (("reading",), "bad", 2, "", "Ожидалось целое число\n"),
        (("reading",), "-4", 2, "", "Число должно быть положительным\n"),
        (("reading",), "0", 2, "", "Число должно быть положительным\n"),
    ):
        if content is not None:
            (root / "reading").write_text(content)
        for command in ((cli, "start", source), (cli, "start-jit", source), (root / "positive",)):
            result = run(*command, *args, status=status)
            assert result.stdout == out and result.stderr == err, result

    source = "json_tags.lsyn"
    run(cli, "build", "--list-elements", "3", source, "json_tags")
    for args, status, out, err in (
        ((), 64, "", "Укажите JSON-массив строк\n"),
        (('["чай, кофе", "猫", "чай, кофе"]',), 0, "чай, кофе | 猫 | чай, кофе\n", ""),
        (("[]",), 0, "\n", ""),
        (('["猫", 42]',), 2, "", "Ошибка формата на смещении 8 байт\n"),
        (('["a", "b", "c", "d"]',), 2, "", "Допустимо не более 3 тегов\n"),
    ):
        for command in ((cli, "start", "--list-elements", "3", source),
                        (cli, "start-jit", "--list-elements", "3", source), (root / "json_tags",)):
            result = run(*command, *args, status=status)
            assert result.stdout == out and result.stderr == err, result

    source = "json_names.lsyn"
    run(cli, "build", source, "json_names")
    for raw, status, out, err in (
        ('{"users":[{"name":"Ира","id":1},{"name":"Лев"}]}', 0, "Ира, Лев\n", ""),
        ('{"users":[]}', 0, "\n", ""),
        ('{"users":[{"name":"Ира"},{"name":null}]}', 2, "", "Поле name должно быть строкой\n"),
        ('{"users":[{}]}', 2, "", "Нет поля name\n"),
        ('{"users":{}}', 2, "", "Поле users должно быть массивом\n"),
        ('{"users":[],"users":[]}', 2, "", "Ошибка разбора JSON\n"),
    ):
        for command in ((cli, "start", source), (cli, "start-jit", source), (root / "json_names",)):
            result = run(*command, raw, status=status)
            assert result.stdout == out and result.stderr == err, result

    source = "json_groups.lsyn"
    run(cli, "build", source, "json_groups")
    for command in ((cli, "start", source), (cli, "start-jit", source), (root / "json_groups",)):
        result = run(*command)
        assert (result.stdout, result.stderr) == ("A 5\nB 4\n", ""), result

    source = "json_lines.lsyn"
    run(cli, "build", source, "json_lines")
    records, warnings = [], []
    total = 0
    for i in range(1, 501):
        if i % 11 == 0:
            records.append(("", "{}", "{", '{"value":false}', "null")[i % 5])
            warnings.append(f"Пропущена строка {i}\n")
        else:
            amount = (i - 233) ** 3
            records.append('{"name":"雪","value":' + str(amount) + '}')
            total += amount
    for command in ((cli, "start", source), (cli, "start-jit", source), (root / "json_lines",)):
        result = run(*command, stdin="\r\n".join(records))
        assert (result.stdout, result.stderr) == (f"{total}\n", "".join(warnings)), result
        result = run(*command)
        assert (result.stdout, result.stderr) == ("0\n", ""), result

    source = "records.lsyn"
    run(cli, "build", source, "records")
    for command in ((cli, "start", source), (cli, "start-jit", source), (root / "records",)):
        for data, expected in [("", ""), ("\0", "0\n"), ("Я\0\0xyz", "2\n0\n3\n"),
                               ("x" * 70000 + "\0", "70000\n")]:
            output = run(*command, stdin=data)
            assert output.stdout == expected and not output.stderr, output

    source = "measurement.lsyn"
    run(cli, "build", source, "measurement")
    for command in ((cli, "start", source), (cli, "start-jit", source), (root / "measurement",)):
        result = run(*command)
        assert result.stdout == "42 -12.5\n" and not result.stderr, result

    source = "frames.lsyn"
    run(cli, "build", source, "frames")
    for command in ((cli, "start", source), (cli, "start-jit", source), (root / "frames",)):
        lines = run(*command)
        assert lines.stdout == "one\ntwo\nЯ\n" and not lines.stderr, lines

    source = "json_users.lsyn"
    run(cli, "build", source, "json_users")
    for raw, status, out, err in (
        ('{"users":[{"user_id":7,"name":"Ира"},{"user_id":8,"name":"Лев","email":"lev@example.org"}]}',
         0, "7. Ира — нет почты\n8. Лев — lev@example.org\n", ""),
        ('{"users":[{"user_id":0,"name":"x"}]}', 2, "", "Смещение 10. Идентификатор должен быть положительным\n"),
        ('{"users":[{"user_id":256,"name":"x"}]}', 2, "", "Смещение 21. Число вне диапазона\n"),
        ('{"users":[{"user_id":1}]}', 2, "", "В объекте со смещением 10 нет поля name\n"),
    ):
        for command in ((cli, "start", source), (cli, "start-jit", source), (root / "json_users",)):
            result = run(*command, raw, status=status)
            assert result.stdout == out and result.stderr == err, result
            path = root / "команда.json"
            path.write_bytes(raw.encode())
            result = run(*command, "--file", path.name, status=status)
            assert result.stdout == out and result.stderr == err, result

    for command in ((cli, "start", source), (cli, "start-jit", source), (root / "json_users",)):
        for data, message in ((b"x\xff", "Ошибка UTF-8 в байте 1"),
                              (b"{", "Проверьте синтаксис JSON и ограничения документа")):
            path.write_bytes(data)
            result = run(*command, "--file", path.name, status=2)
            assert not result.stdout and result.stderr == message + "\n", result
        large = [b'{"users":[]}'.ljust(65536)]
        for prefix in (b"1", b"0.", b"1e+"):
            large.append((b'{"users":[],"ignored":' + prefix).ljust(65535, b"7") + b"}")
        template = b'{"users":[],"ignored":"%s"}'
        for part in (b"a", br"\n", br"\u0041", br"\ud83d\udca1"):
            value = part * ((65536 - len(template) + 2) // len(part))
            large.append((template % value).ljust(65536))
        for document in large:
            path.write_bytes(document)
            result = run(*command, "--file", path.name)
            assert not result.stdout and not result.stderr, result
        path.write_bytes(b"\xff" * 65537)
        result = run(*command, "--file", path.name, status=1)
        assert not result.stdout and result.stderr == "Размер файла превышает 65536 байт\n", result
        result = run(*command, "--file", "missing.json", status=1)
        assert not result.stdout and result.stderr == "Не удалось прочитать файл\n", result

    recovery = "recover_input.lsyn"
    run(cli, "build", recovery, "recover_input")
    for command in ([cli, "start", recovery], [cli, "start-jit", recovery], [root / "recover_input"]):
        for prefix, suffix in [(b"abc", b""), (b"", b"\xfftail"), (b"a"*4095, b"\xf0\x9fX\0tail"),
                               ("🌳".encode(), b"\xf0\x9f")]:
            payload = prefix + suffix
            result = subprocess.run(command, input=payload, capture_output=True, timeout=30, cwd=root)
            error = f"Invalid UTF-8 at byte {len(prefix)}\n".encode() if suffix else b""
            assert (result.returncode, result.stdout, result.stderr) == (2 if suffix else 0, payload, error), result
