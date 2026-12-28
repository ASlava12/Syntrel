# Демонстрационные программы Syntax 1.0

[KV](kv/README.md) хранит текстовые пары ключ–значение в журнале. [Edge](edge/README.md) обслуживает несколько доменов через HTTP.

[Телеметрия](protocol/README.md) показывает, как сгенерировать структуру сообщения и обмениваться бинарными данными по частям.

[Каталог протоколов](protocol/standards/README.md) связывает примеры ARP, RTP, NTPv4, DNS, SOCKS5, WebSocket и HTTP/1.1 с разделами стандартов и проверками.

## Работающие исходники (прототип C++)

В отличие от остальных проектных примеров, [working/factorial.lsyn](working/factorial.lsyn), [working/gcd.lsyn](working/gcd.lsyn), [working/fixed_add.lsyn](working/fixed_add.lsyn), [working/divmod.lsyn](working/divmod.lsyn), [working/geometry.lsyn](working/geometry.lsyn), [working/division.lsyn](working/division.lsyn), [working/result.lsyn](working/result.lsyn), [working/generic_functions.lsyn](working/generic_functions.lsyn), [working/interfaces.lsyn](working/interfaces.lsyn), [working/generic_interfaces.lsyn](working/generic_interfaces.lsyn) и [working/contracts.lsyn](working/contracts.lsyn) уже выполняются через C++ frontend → HIR → MIR. После [сборки](../docs/implementation.md):

~~~sh
build/compiler/syntrel run examples/working/factorial.lsyn factorial 30
# 265252859812191058636308480000000
build/compiler/syntrel run examples/working/gcd.lsyn gcd -987654321000000000000000 123456789000000000000000
# 9000000000000000
build/compiler/syntrel run examples/working/fixed_add.lsyn add 20 22
# 42
build/compiler/syntrel jit examples/working/divmod.lsyn verify -17 5
# (-4, 3, true)
build/compiler/syntrel jit examples/working/divmod.lsyn reverse '(12, -34)'
# (-34, 12)
build/compiler/syntrel jit examples/working/geometry.lsyn geometry 17 5 10 -3
# record(area = 85, origin = Point(x = 10, y = -3), perimeter = 44)
build/compiler/syntrel jit examples/working/division.lsyn classify 17 5
# record(result = Division.Remainder(quotient = 3, remainder = 2), successful = true)
build/compiler/syntrel jit examples/working/division.lsyn classify 20 0
# record(result = Division.ZeroDivisor, successful = false)
build/compiler/syntrel jit examples/working/result.lsyn percentage 1 4
# Result[Int, ArithmeticError].Ok(value = 25)
build/compiler/syntrel jit examples/working/result.lsyn percentage 1 0
# Result[Int, ArithmeticError].Err(error = ArithmeticError.ZeroDivisor)
build/compiler/syntrel run examples/working/generic_functions.lsyn report 42 true
# Result[Pair[Bool, Int], Rejection].Ok(value = Pair[Bool, Int](first = true, second = 42))
build/compiler/syntrel jit examples/working/generic_functions.lsyn preview 42 false
# (Option[Int].None, true)
build/compiler/syntrel jit examples/working/interfaces.lsyn analyze 3 4 2
# record(original = 12, scaled = 48, square = 9)
build/compiler/syntrel jit examples/working/interfaces.lsyn unit_area
# 1
build/compiler/syntrel jit examples/working/generic_interfaces.lsyn report 42 true
# record(original = 42, selected = true, tagged = (42, true))
build/compiler/syntrel jit examples/working/contracts.lsyn checked_area 7 6
# 42
build/compiler/syntrel jit examples/working/arrays.lsyn summarize 'Array(7,-2,100000000000000000000)'
# record(first = 7, last = 100000000000000000000, size = 3, total = 100000000000000000005)
build/compiler/syntrel jit examples/working/ergonomics.lsyn calculate 42
# 59
build/compiler/syntrel jit examples/working/ergonomics.lsyn advance 255
# 0
build/compiler/syntrel run examples/working/ergonomics.lsyn choose '(42, 7)' 42
# 7
~~~

factorial рассчитан на неотрицательный аргумент. gcd работает с произвольными знаковыми целыми. divmod возвращает частное, остаток и проверку равенства; reverse демонстрирует типизированный кортеж как один аргумент. geometry демонстрирует структуры и записи, division — именованные варианты суммы и исчерпывающий match. result использует generic типы и распространение ошибок через ?, generic_functions — вывод параметров типов и вызовы обобщённых функций, interfaces — явные/структурные интерфейсные ограничения, методы и наследование контрактов; generic_interfaces — generic owner groups и вывод параметров из интерфейсных сигнатур; contracts — проверяемые requires/ensures/assert. Пока CLI стенда принимает имя функции со скалярными, составными или enum аргументами, выводит значение и использует MIR-интерпретатор для run; не реализованы публичная точка входа @entry и список аргументов std. Для исполнения машинным кодом без промежуточных файлов замените run на jit (LLVM ORC). fixed_add также выдаёт нативный объект через emit-object, проверен его запуск после связывания с C-драйвером. Произвольный Int и составные типы поддержаны машинным кодом; emit-object и связывание с отдельным liblang_bigint_runtime.a. Native host ABI и инструкции связывания описаны в [реализации](../docs/implementation.md).

Ниже — проектные примеры полной Syntax 1.0, которые пока не следует путать с работающими исходниками.

## telemetry_report — рабочая версия

[Запускаемая утилита](working/telemetry_report.lsyn) читает два файла последовательно. Каждая непустая строка содержит одно целое число. Флаг `--json` ставится после путей. Пример запуска из корня проекта приведён ниже.

```sh
work=$(mktemp -d)
printf '12\n-4\n7\n' > "$work/left"
printf '20\n' > "$work/right"
build/compiler/syntrel start-jit examples/working/telemetry_report.lsyn "$work/left" "$work/right" --json
```

```json
{"count":4,"total":35,"minimum":-4,"maximum":20,"mean":{"numerator":35,"denominator":4},"sequence":4}
```

## telemetry_report — комплексный пример целевого языка

[Исходник](telemetry_report.lsyn) демонстрирует обработку двух текстовых файлов с целочисленными измерениями, конкурентное чтение, типизированные ошибки, конвейеры, обобщённые структуры, Option/Result, @entry, контракты, явные права доступа, политику загрузки и JSON-сериализацию. Оба исследовательских парсера приняли исходник; это проверка синтаксиса, не выполнения. Имена библиотечных API и атрибутов в этом примере проектные. Среднее вычисляет Option[Mean] без предусловия пустого набора. Группа задач ограничена только чтением; ранний Err отменяет оставшиеся задачи и дожидается завершения согласно целевому контракту. Рефлексия вынесена в отдельные примеры спецификации, чтобы не усложнять приложение неиспользуемым вычислением.

Предполагаемый запуск: `lang run examples/telemetry_report.lsyn -- first.txt second.txt --json`. Например, для файлов с измерениями `12, -4, 7` и `20` (по одному числу на строку) итог: count=4, total=35, minimum=-4, maximum=20, mean=Mean(numerator=35, denominator=4), sequence=4. При ошибке чтения или разбора возвращается соответствующий вариант ReportError. Без `--json` выводится текстовый отчёт.

## number_stats

[Исходник](number_stats.lsyn) — пример консольной программы в спроектированном языке. Она получает произвольное количество десятичных целых чисел из аргументов, рассчитывает количество, сумму, минимум, максимум и точное среднее. Среднее выводится как несокращённое рациональное отношение суммы к количеству, не как округлённая плавающая точка: это сохраняет точность при произвольной разрядности Int.

### Интерфейс программы

После появления компилятора и CLI (названия команд и расширение пока условные) можно будет запускать примерно так:

~~~sh
lang run examples/number_stats.lsyn -- 12 -4 7 20
~~~

Или после AOT-сборки:

~~~sh
./number_stats 12 -4 7 20
~~~

**Ожидаемый вывод stdout:**

~~~text
Count: 4
Sum: 35
Min: -4
Max: 20
Mean (exact): 35/4
~~~

Ожидаемый exit status — 0.

Ошибочные входы:

| Вход | Ожидаемый stderr | Exit status |
|---|---|---:|
| Нет аргументов | Usage: number_stats &lt;integer&gt; [&lt;integer&gt;...] | 2 |
| 10 abc 20 | Invalid integer: abc | 2 |
| 7 | (stderr пуст, stdout отображает статистику одного числа, отношение 7/1) | 0 |

На ошибочном входе частичные результаты не печатаются. Отрицательные числа передаются как обычные аргументы; разделитель -- отделяет параметры инструментария от аргументов программы. Стандартный API в этом примере — **проектный**:

- @entry — явная точка входа; компилятор передаёт List[Text] аргументов без имени исполняемого файла;
- numbers.parse_int(text) — проверяемый разбор целого произвольной точности, Result[Int, ParseError]; полный аргумент должен быть числом;
- print — вывод строки с переводом строки в stdout; io.stderr — в stderr;
- ExitStatus(0) / ExitStatus(2) — типизированные статусы нормального завершения точки входа; return не обходит освобождение ресурсов;
- стандартные collection/ordering операции is_empty, индекс, срез, min, max.

Пример иллюстрирует именно синтаксис: val/var, функции, структуры, типы-суммы, строго типизированное распространение ошибок, match, срезы, интерполяцию и необязательную явную точку входа @entry. Простые скрипты могут по-прежнему обходиться без main. Исполнение ещё недоступно: в проекте нет реализации компилятора и std. Ожидаемые значения определены алгоритмом, не результатом запуска файла. [Машиночитаемые ожидаемые результаты](number_stats.cases.json) включают также число длиннее 128 бит и подходят как будущие интеграционные тесты.

Проверить структуру исходника (без исполнения):

~~~sh
./research/final_syntax/run-check.sh examples/number_stats.lsyn
~~~

## text_stats

[Исходник](text_stats.lsyn) — второй сквозной пример: получает один путь из CLI, читает текст через область ресурса, вычисляет количество строк и слов, выводит результат либо типизированную ошибку.

После реализации frontend/std возможный запуск:

~~~sh
lang run examples/text_stats.lsyn -- sample.txt
~~~

Для файла с содержимым:

~~~text
hello world
language design
~~~

ожидаемый вывод:

~~~text
Lines: 2
Words: 4
~~~

Код завершения 0; при неправильном количестве аргументов или ошибке ввода-вывода — 2 и диагностическое сообщение в stderr. Ошибка конкретной стадии преобразуется посредством result.map_error, весь результат функции prepare обрабатывается одним match в @entry. Значимый with возвращает Text только после завершения области ресурса, без дополнительной изменяемой переменной. Для многострочной цепочки сохраняются обязательные круглые скобки.

Проектные API: files.open_text возвращает Result[Reader, FileError], Reader.read_all возвращает Result[Text, FileError], text.lines перечисляет логические строки (без фиктивной пустой строки после конечного LF; пустой файл даёт ноль строк), text.words — непустые части, разделённые Unicode-пробельными символами, List.size возвращает количество элементов. Точные контракты кодировок, ошибок закрытия Reader и файловых систем ещё требуют спецификации std. В [ожидаемых fixtures](text_stats.cases.json) сообщения ОС считаются платформозависимыми, поэтому для ошибки открытия проверяется префикс. Это не результаты выполнения: текущий валидатор проверяет только синтаксис исходника.

## batch_sum

[Исходник](batch_sum.lsyn) — пример независимых групп аргументов с локальной обработкой ошибок. Каждый аргумент — список целых чисел, разделённых запятыми. Ошибка одной группы не мешает обработке остальных:

~~~sh
lang run examples/batch_sum.lsyn -- 1,2 "bad,9" 5,-2
~~~

Ожидаемый stdout:

~~~text
Group 1: 3
Group 3: 3
~~~

Ожидаемый stderr: Group 2: invalid integer bad. Итоговый exit status 2, хотя остальные группы успешно посчитаны.

Внутри for используется do -> Result[Int, GroupError]: — явно локальная граница Result. И ? при ошибке разбора отдельного числа, и явный return Err для пустой группы завершают только блок, не main и не внешний цикл. Обработка результата match выполняется отдельно; итоговая переменная status сохраняет факт любой ошибки. Способ обработки отдельной стадии — result.map_error((_) => ...): discard-параметр показывает, что исходный payload ошибки разбора намеренно заменяется сообщением о конкретном входном фрагменте.

Проектный API text.split сохраняет пустые фрагменты между разделителями; numbers.parse_int проверяет полный фрагмент (десятичные целые, необязательный знак). [Ожидаемые fixtures](batch_sum.cases.json) включают пустые группы, пропущенные фрагменты, ошибочную и успешные группы, числа более 128 бит. Это проверяемые ожидания алгоритма, а не результат несуществующего runtime.
