# Справочник по возможностям Syntrel

[Начало работы](../README.md) · [Первый проект](tutorial/first-project.md) · [Учебник](tutorial/README.md)

Команды с путями к файлам выполняются из корня репозитория. Подробные заметки об отдельных возможностях привязаны к решениям о реализации.

## Установка и диагностика

[Сборка и тестирование на Linux](implementation.md#нативная-проверка-linux-aarch64-adr-316) · [Установка и перенос SDK](implementation.md#переносимый-sdk-adr-216) · [SDK для Linux без системной LLVM](implementation.md#упаковка-sdk-для-linux-adr-326) · [Повторная упаковка SDK на macOS](implementation.md#повторное-использование-библиотек-sdk-adr-273) · [Управляемое обновление и откат SDK](implementation.md#управляемое-обновление-sdk-adr-274) · [Сборка примера обработки журналов](implementation.md#запуск-пилота). На Linux с пакетами dpkg и на macOS с Homebrew упаковщик включает библиотеки LLVM. Для нативной линковки нужны инструменты разработчика Apple.

Команда [`syntrel --version --json`](implementation.md#версии-интерфейсов-и-манифест-sdk-adr-327) показывает версию компилятора, фактически загруженную LLVM, версии ABI и форматов, контрольные суммы установочных заголовков и встроенных модулей. Для проверки комплекта без запуска компилятора используйте `python3 compiler/package-sdk.py --verify /path/to/sdk`.

[Диагностика вызовов](implementation.md#цепочка-вызовов-при-ошибке-adr-222) — укажите `--trace` перед именем файла при запуске или сборке, чтобы увидеть до 32 мест вызова при ошибке. В `build --session` команды [`:trace on` и `:trace off`](implementation.md#трассировка-в-сессии-сборки-adr-325) включают и отключают вывод мест вызова и сразу пересобирают программу. Опция также доступна в `repl --trace`, [`build-component --trace` и `build-bundle --trace`](implementation.md#трассировка-динамических-компонентов-adr-223).

[Проверка устойчивости компилятора](implementation.md#устойчивость-интерактивного-разбора-adr-318) включает ввод по частям в REPL и отдельную сборку с libFuzzer, ASan и UBSan.

## Программы и ресурсы

[Разбор журналов CTest](../examples/working/ctest_summary.lsyn) использует ленивое разбиение текста на поля и выдаёт JSON. [Пример запуска](tutorial/README.md#как-разбить-строку-на-поля) · [Замеры времени и памяти](benchmarks.md#журналы-ctest-adr-317)

[Подсчёт частот по строкам файла или stdin](tutorial/examples/frequencies.lsyn) использует [потоковую свёртку по ключу](implementation.md#потоковая-свёртка-по-ключу-adr-277) и устойчивую сортировку.

[Пример input_summary](../examples/working/input_summary.lsyn) применяет одну функцию к строкам в памяти и к stdin через [Input и reader.try_fold](implementation.md#изменяемые-источники-данных-adr-229). [Блок чтения](implementation.md#результат-блока-чтения-и-нумерации-adr-238) закрывает stdin-читатель до обработки результата. Команда `printf 'ok\na🌳猫\n' | syntrel start examples/working/input_summary.lsyn` выведет `Longest line: 3 Unicode scalars`.

[Пример с показаниями датчиков](../examples/working/specialized_errors.lsyn) показывает [вывод разных типов ошибок для одного обобщённого метода](implementation.md#вывод-ошибок-при-специализации-adr-249).

[Утилита чтения заметки](../examples/working/inferred_errors.lsyn) использует [вывод ошибок именованных функций](implementation.md#вывод-ошибок-именованных-функций-adr-246). Запуск из корня проекта доступен командой `build/compiler/syntrel start examples/working/inferred_errors.lsyn README.md`.

[Пример task_errors](../examples/working/task_errors.lsyn) показывает, как две задачи с тремя возможными типами ошибок [передают причины в объявленное перечисление](implementation.md#объединение-ошибок-задач-adr-245) через `join(...)?`.

[Пример copy_stdin](../examples/working/copy_stdin.lsyn) копирует двоичный поток блоками по 64 КиБ. Компилятор [выводит общий тип ошибок чтения и записи](implementation.md#вывод-объединения-ошибок-скрипта-и-repl-adr-244) по двум операторам `?`.

[Пример heterogeneous_errors](../examples/working/heterogeneous_errors.lsyn) показывает [сбор разных типов ошибок](implementation.md#сбор-разнородных-ошибок-adr-243) записи, сброса буфера и закрытия журнала в одном списке.

[Пример fallible_context](../examples/working/fallible_context.lsyn) показывает [сохранение ошибок записи и закрытия](implementation.md#ошибки-завершения-контекста-adr-242). У двух вложенных контекстов ошибки закрытия добавляются к общей ошибке операции в порядке завершения.

[Пример resource](../examples/working/resource.lsyn) показывает [обязательное завершение ресурса](implementation.md#обязательное-завершение-ресурса-adr-241). Если удалить блок with и оставить созданную запись без владельца, компилятор сообщит об ошибке E_RESOURCE.

[Пример noncopyable](../examples/working/noncopyable.lsyn) передаёт билет через обобщённую функцию и Option в блок with. Атрибут [@noncopyable](implementation.md#некопируемые-структуры-adr-240) исключает неявное копирование билета.

[Пример context](../examples/working/context.lsyn) показывает [пользовательский блок with](implementation.md#пользовательские-контексты-with-adr-236). При раннем возврате сначала выполняется отложенное действие тела, затем завершается контекст. В этом же примере [блок со значением](implementation.md#значение-пользовательского-блока-with-adr-237) вычисляет расстояние между двумя числами. Функция handoff показывает [передачу контекста через take](implementation.md#передача-именованного-значения-в-with-adr-239).

[Утилита checked_feed](../examples/working/checked_feed.lsyn) проверяет заголовок `# ready` и [возвращает читатель внутри Result](implementation.md#условная-передача-читателя-adr-235). Запускать можно командой `syntrel start examples/working/checked_feed.lsyn feed.txt`.

[Утилита select_feed](../examples/working/select_feed.lsyn) читает новый файл после заголовка `# ready` или выбирает резервный файл. Пример показывает [возврат вложенного читателя](implementation.md#возврат-вложенного-читателя-adr-234). Запускать можно командой `syntrel start examples/working/select_feed.lsyn candidate.txt backup.txt`.

[Утилита line_window](../examples/working/line_window.lsyn) выбирает файл или stdin в функции [open_lines с передачей владения](implementation.md#передача-владения-читателем-при-возврате-adr-233) и читает строки с помощью [reader.window](implementation.md#чтение-диапазона-из-input-и-частичный-вывод-типов-adr-230). Например, `syntrel start examples/working/line_window.lsyn 5 10 data.txt` пропустит первые пять строк и выведет до десяти следующих.

[Пример numbered_rows](../examples/working/numbered_rows.lsyn) передаёт [нумерованный источник в функцию](implementation.md#передача-нумерованного-источника-в-функцию-adr-232) и продолжает нумерацию в цикле. Команда `printf '\nname\nAda\n\nLinus\n' | syntrel start examples/working/numbered_rows.lsyn` найдёт заголовок на строке 2 и выведет записи с номерами 3 и 5.

[Чтение таблицы из stdin](../examples/working/table_rows.lsyn) показывает, как [передать поток в функцию](implementation.md#заимствование-читателя-функцией-adr-226) через `read_header(inout rows)` и продолжить обработку в `for`. [Сравнение файлов](../examples/working/compare_lines.lsyn) использует два одновременно открытых читателя. [Правила владения потоком](implementation.md#пошаговое-чтение-потоков-adr-224).

**Реализация начата; [факториал](../examples/working/factorial.lsyn), [кортеж с частным и остатком](../examples/working/divmod.lsyn), [геометрия со структурами и записями](../examples/working/geometry.lsyn), [деление с enum и match](../examples/working/division.lsyn), [типизированные ошибки, generic типы, Option/Result и ?](../examples/working/result.lsyn), [обобщённые функции](../examples/working/generic_functions.lsyn), [методы и интерфейсы](../examples/working/interfaces.lsyn), [параметрические интерфейсы](../examples/working/generic_interfaces.lsyn), [функциональные контракты](../examples/working/contracts.lsyn), [проверяемые типы и инварианты](../examples/working/refinements.lsyn), [проверяемые преобразования](../examples/working/conversions.lsyn), [fallible конструкторы](../examples/working/checked_construction.lsyn), [Unicode Text/Bytes](../examples/working/text_bytes.lsyn), [Char, индексирование и срезы](../examples/working/sequences.lsyn), [фиксированные массивы](../examples/working/arrays.lsyn), [новые формы конвейеров и образцов](../examples/working/ergonomics.lsyn) и [изменяемые массивы](../examples/working/indexed_updates.lsyn) уже выполняются интерпретатором, JIT и AOT.** [Текущее состояние C++ семантического ядра и инструкции сборки](implementation.md). [Динамические списки](../examples/working/lists.lsyn) также работают во всех трёх режимах, с типизированным `List[T]` runtime и проверяемым ABI. [Цикл for](../examples/working/iteration.lsyn) обходит List, Array, Text и Bytes, включая деструктурирование и контроль Result. [enumerate](../examples/working/enumerate.lsyn) нумерует элементы цикла с заданного номера. [Сохранённую нумерацию](../examples/working/enumerated_values.lsyn) можно вернуть из функции и использовать повторно. [Пошаговый обход](../examples/working/cursors.lsyn) позволяет продолжить цикл с позиции, полученной из next(). [Пользовательские итераторы и ленивый range](../examples/working/iterators.lsyn) используют обычные обобщённые интерфейсы, без отдельного синтаксиса. [Временные заимствования и inout](../examples/working/access.lsyn) проверяют логические места, инварианты и порядок вычислений во всех трёх режимах. [Defer и завершение областей](../examples/working/deferred_cleanup.lsyn) работают при обычном и раннем выходе. [Явный take](../examples/working/ownership.lsyn) проверяет перемещения и повторную инициализацию, с физической передачей владения при доказанном последнем использовании. [Неизменяемый Shared[T]](../examples/working/shared.lsyn) сохраняет явную идентичность и позволяет получить независимый снимок значения, без tracing GC. [Проверяемые эффекты](../examples/working/effects.lsyn) выводятся транзитивно, а явная верхняя граница проверяется компилятором; команда effects показывает итоговый контракт. [Функции первого класса](../examples/working/callables.lsyn) уже поддерживают типизированные ссылки, generic-комбинаторы, динамический выбор и косвенные вызовы во всех трёх режимах. [Замыкания и лямбды](../examples/working/closures.lsyn) поддерживают безопасные снимки захватов, возвращаемые функции и непосредственные стадии конвейера без обязательного выделения среды. [Явная точка входа](../examples/working/entry.lsyn) поддерживает запуск через start/start-jit, аргументы ОС и переносимый ExitStatus; emit-entry создаёт объект с packed ABI. [Консольное CLI-приложение](../examples/working/console.lsyn) уже печатает аргументы ОС с типизированными ошибками записи, общим runtime и проверяемым эффектом io в interpreter/JIT/AOT. [Текстовая CLI-утилита](../examples/working/text_cli.lsyn) выбирает режим, обращается с Unicode, выводит результат и возвращает ExitStatus. **Самостоятельный AOT:** `syntrel build examples/working/text_cli.lsyn ./text-tool` создаёт обычный исполняемый файл без LLVM в runtime. [Корневой скрипт](../examples/working/script.lsyn) работает без объявления @entry и выводит единую границу Result для постфиксного ?. [Форматированные строки](../examples/working/formatted_text.lsyn) вычисляют поля как обычные выражения и форматируют Text, Char, Bool и целые числа. Syntax 1.0 остаётся целевой спецификацией; полноценный компилятор развивается по этапам.

Цель — исследовать, можно ли совместить читаемость Python, композицию Bash, безопасность Rust и низкоуровневый контроль без обязательного сборщика мусора и без постоянной борьбы с аннотациями времени жизни.

## REPL и потоки данных

`build/compiler/syntrel repl` запускает интерактивный интерпретатор с сохранением привязок и объявлений. Команда [`:type выражение`](tutorial/README.md#как-узнать-тип-без-запуска) показывает тип без выполнения кода. Команда [`:effects выражение`](tutorial/README.md#какие-эффекты-возможны) показывает возможные эффекты вызова. [Импорты и справка REPL](implementation.md#импорты-и-справка-repl-adr-187) доступны через `from std import list`, `:help list` и `:help list.map`. [Использование REPL](implementation.md#интерактивный-интерпретатор-adr-146)

[Автодополнение](implementation.md#автодополнение-repl-adr-190) работает по Tab в терминале с libedit. Команда `:complete префикс` доступна во всех сборках. [Предыдущая оценка после ADR 190](readiness-190.md).

[Обычный запуск](implementation.md#запуск-без-настройки-ресурсов-adr-333) не требует расчёта числа шагов. Попробуйте `build/compiler/syntrel start-jit examples/working/million_sum.lsyn`. Справка открывается через `syntrel --help`, синтаксис команды через `syntrel --help build`, все параметры через `syntrel --help all`.

[Лимиты списков, Text и Bytes](implementation.md#лимиты-списков-и-двоичных-данных-adr-192) настраиваются при запуске и сборке. При [запуске функций и тестов](implementation.md#локальные-вычисления-и-тесты-adr-334) действуют те же настройки, что и у приложений. В REPL команда `:limits` показывает текущие значения, `:limits list-elements 100` ограничивает длину списка, а `:limits list-elements off` снимает этот предел.

[Пример подсчёта строк и байтов](../examples/working/wc.lsyn) использует `Bytes.count_byte(10)`. Запуск — `build/compiler/syntrel start examples/working/wc.lsyn README.md`. [Сравнение с системной wc](benchmarks.md#подсчёт-строк-и-байтов).

[Ограничение размера файла](tutorial/README.md#как-ограничить-размер-файла) через `files.read_text(path, max_bytes = 65536)` и `files.read_bytes` позволяет обработать `FileError.TooLarge` до разбора содержимого. При чтении целиком нужна память под весь файл. Для больших журналов используйте `files.lines(path)` или `files.chunks(path)`.

[Потоковое чтение файлов](implementation.md#потоковое-чтение-файлов-adr-195) доступно через `files.lines(path)` и `files.chunks(path)`. [Размер блока](implementation.md#автоматический-размер-блока-adr-336) выбирается автоматически.

Какой элемент вернёт `get(0)`? Для `Text` это первое скалярное значение
Unicode, для `Bytes` — первый байт. Сравните результаты [функции
`first`](../examples/working/sequences.lsyn) на трёх входах.

```sh
syntrel run examples/working/sequences.lsyn first 'A'
syntrel run examples/working/sequences.lsyn first '🌲'
syntrel run examples/working/sequences.lsyn first ''
```

У `A` код первого байта равен 65. Для `🌲` первое скалярное значение
содержит сам символ, а первый из четырёх байтов UTF-8 равен 240.
На пустой строке оба поля содержат `None`. Если существование элемента
гарантировано, его можно прочитать через `text[0]`. Выход за границы
при таком обращении вызывает ошибку.

[Чтение UTF-8](implementation.md#потоковое-чтение-utf-8-adr-196) через `files.text_chunks(path)` возвращает блоки из целых скалярных значений Unicode. Запустите [пример](../examples/working/utf8_check.lsyn) командой `build/compiler/syntrel start examples/working/utf8_check.lsyn README.md`.

[Стандартный ввод](implementation.md#стандартный-ввод-и-конвейеры-ос-adr-197) читается блоками через `stdin.chunks()` и `stdin.text_chunks()`. Пример конвейера — `printf 'hello\n' | build/compiler/syntrel start examples/working/wc.lsyn`.

[Фильтр с таймаутом](../examples/working/timed_filter.lsyn) использует `stdin.chunks(timeout_ms = 1000)` и обрабатывает [FileError.TimedOut](implementation.md#таймаут-стандартного-ввода-adr-200).

[Нумератор строк](../examples/working/number_lines.lsyn) читает UTF-8 через `files.lines(path)` и `stdin.lines()`. [Правила построчного чтения](implementation.md#построчное-чтение-utf-8-adr-201)

Для потоков с ограниченным размером записи доступны [stdin.lines(max_bytes = 8192) и files.lines(path, max_bytes = 8192)](implementation.md#ограничение-длины-входной-строки-adr-205).

[Экранированные строки JSON](tutorial/README.md#как-читать-экранированные-строки-json) поддерживают пары суррогатов Unicode и проверку ошибок с байтовыми смещениями.

## Байты и JSON

Для [CRC-32 по частям](tutorial/README.md#как-вычислить-контрольную-сумму-по-частям) выполните `syntrel find --example crc32`. [Профиль Ethernet II](../examples/protocol/standards/README.md#пример-ethernet-с-vlan-и-qinq) показывает, как собрать кадр с дополнением, разобрать стек тегов и проверить FCS. Для [разбора ARP, IPv4 и IPv6](../examples/protocol/standards/lan.lsyn) используйте `lan.decode(data)` в каталоге примеров протоколов.

[Пропуск последовательности байтов](tutorial/README.md#как-пропустить-пробелы-в-байтах) через `Bytes.skip_any` используется в парсере JSON для пропуска пробелов и чтения последовательностей цифр.

[Чтение файла JSON в структуру](tutorial/README.md#как-прочитать-json-сразу-в-структуру) через `json.read_file` показано на примере списка пользователей. Для записи есть `json.write_file`. [Построчное чтение JSON Lines](tutorial/README.md#как-читать-json-lines) через `json.read_line` подходит для журналов.

[Чтение JSON из Bytes](tutorial/README.md#как-отличить-ошибку-utf-8-от-ошибки-json) через `json.decode_bytes` позволяет отдельно обработать ошибку кодировки и ошибку разбора документа.

[Обработка журнала размером 2 ГиБ](implementation.md#как-обработать-журнал-размером-2-гиб) показана на примере построчного чтения без дополнительных параметров.

[Пилотный анализатор JSON Lines](../examples/working/log_summary.lsyn) считает записи по уровням из файла или stdin. [Формат записей, запуск и сравнение с Python](implementation.md#сводка-журналов-json-lines-adr-202).

При чтении из канала анализатор принимает [--timeout-ms 500](implementation.md#настраиваемый-таймаут-stdin-adr-206). Если очередная строка не поступила вовремя, он сообщает её номер и возвращает код 124.

Для выходного канала с одним писателем [--output-timeout-ms 500](implementation.md#ограничение-ожидания-вывода-adr-207) ограничивает ожидание отправки данных в stdout и stderr. Флаг указывается перед исходным файлом в `start`, `start-jit`, `build` или перед именем каталога в `build-bundle`.

[Общий дедлайн](implementation.md#дедлайн-выполнения-программы-adr-208) задаётся через `--wall-ms 5000` перед исходником в `start`, `start-jit`, `build` или перед каталогом в `build-bundle`. При истечении срока процесс принудительно завершается с кодом 124 без очистки средствами языка. Уже выполненные записи сохраняются.

При [записи файла](implementation.md#сохранность-файла-при-прерывании-записи-adr-209) нехватка места и исчерпание дисковой квоты возвращают `FileError.NoSpace`. Прежняя версия файла сохраняется до успешной замены.

Если запись уже опубликована, но временный каталог убрать не удалось, [FileError.PublishedWithCleanupError](implementation.md#проверка-временных-файлов-и-ошибки-очистки-adr-210) позволяет сообщить о проблеме без повторной записи.

Метод [Bytes.find_any](implementation.md#поиск-байтов-в-наборе-adr-203) ищет первое совпадение с любым байтом набора. [Измерения на JSON Lines](benchmarks.md#поиск-разделителей-json).

[Двоичный фильтр](../examples/working/byte_filter.lsyn) копирует байты из stdin в stdout и сообщает их количество в stderr. [Правила вывода и общий лимит](implementation.md#раздельный-и-двоичный-вывод-adr-198)

## Модули и пакеты

Для [интерактивного LLVM JIT](implementation.md#llvm-jit-в-repl-adr-188) запустите `build/compiler/syntrel repl --jit`. Команды `:mode interpret` и `:mode jit` переключают режим с сохранением значений. Команда `:stats` показывает использование машинного кода и объём кеша. Для значений переменной длины JIT выделяет [буфер по фактическому размеру результата](implementation.md#точный-размер-результата-jit-adr-193).

Запуск с [локальными модулями](implementation.md#локальные-модули-и-перезагрузка-repl-adr-189) через `build/compiler/syntrel repl --root examples/working --jit` позволяет выполнить `from text_tools.stats import count_scalars`. Команда `:modules` показывает зависимости, а `:reload` применяет совместимые изменения с диска.

Многомодульные приложения используют локальные импорты и собираются в самостоятельные бинарники. [Пример с аргументами командной строки](../examples/working/module_demo.lsyn)

`build/compiler/syntrel lock --check examples/packages/monitor/package.nlpkg` [сверяет версии и исходники зависимостей](implementation.md#диапазоны-версий-и-фиксация-локальных-зависимостей-adr-261) с файлом фиксации. Команда `build/compiler/syntrel start --package examples/packages/monitor/package.nlpkg --locked examples/packages/monitor/main.lsyn` запускает пример с обязательной проверкой зависимостей.

[Размер локального проекта](implementation.md#загрузка-пакетов-и-выбор-версий-adr-342) заранее задавать не требуется. С манифестом и без него компилятор читает исходники по мере необходимости. Для воспроизводимого выбора версий сохраните файл `.lock` вместе с проектом и используйте `--locked` при сборке.

`build/compiler/syntrel start --package examples/packages/compare/package.nlpkg examples/packages/compare/main.lsyn` запускает [две версии одной библиотеки](implementation.md#изоляция-версий-пакетов-и-одноимённых-модулей-adr-260) в одной программе. Пример показывает, как изменилась обработка показания 101.

`build/compiler/syntrel start --package examples/packages/catalog/package.nlpkg --locked examples/packages/catalog/main.lsyn` запускает [пример выбора общей версии](implementation.md#выбор-версий-из-локального-каталога-adr-262) для магазина и склада. Обе стороны используют один тип `Quote`.

`build/compiler/syntrel start --package examples/packages/preview/package.nlpkg --locked examples/packages/preview/main.lsyn` [сравнивает тарифы стабильной и предварительной версий библиотеки](implementation.md#предварительные-версии-пакетов-adr-263) в одной программе.

`syntrel fetch package.nlpkg` [получает исходники Git-зависимостей](implementation.md#зависимости-из-git-по-коммиту-adr-264) для указанных коммитов. После этого `syntrel lock package.nlpkg` фиксирует версии и контрольные суммы. Сборка с `--package package.nlpkg --locked` работает без сети и установленного Git.

[Загрузка больших зависимостей](implementation.md#потоковая-загрузка-исходников-из-git-adr-343) выполняется автоматически. Во время обновления старый `.sources` остаётся доступен, пока формируется новый. Для временных объектов Git, загружаемых исходников и нового снимка нужно свободное место на диске.

Для [закрытого Git-репозитория](implementation.md#закрытые-git-репозитории-по-https-adr-265) укажите `syntrel fetch --credential-helper https://git.example.org/team/tools.git /opt/team/bin/git-reader package.nlpkg`. Помощник выбирается по точному URL. Файл сертификатов для этого запуска можно задать через `--ca-file`.

[Реестр пакетов](implementation.md#реестр-пакетов-с-индексом-в-git-adr-266) позволяет задать один Git-индекс в корневом манифесте и подключать пакеты по имени и диапазону версий через `dependency tools ^1.0.0 registry`.

Для [подготовки выпуска](implementation.md#подготовка-выпуска-и-проверка-индекса-adr-267) используйте `syntrel registry-add registry.nlindex <git+https-url#commit>`. Перед добавлением нового выпуска компилятор [проверит его модули и зависимости](implementation.md#проверка-выпуска-с-зависимостями-adr-268). Для [проверки генерации машинного кода](implementation.md#нативная-проверка-библиотек-перед-публикацией-adr-269) на нескольких платформах повторите `--target <triple>` перед именем индекса. Команда `syntrel check-registry previous.nlindex registry.nlindex` проверяет без сети, что все прежние выпуски остались на своих адресах и коммитах.

Параметр [`registry-add --client example.lsyn`](implementation.md#сборка-клиентских-примеров-перед-публикацией-adr-270) проверяет специализации обобщённых функций на локальной программе. По умолчанию программа линкуется во временном каталоге без запуска.

## Совместимость и кеш

`build/compiler/syntrel check-release examples/api/v1/package.nlpkg examples/api/v2/package.nlpkg --client batch examples/api/client.lsyn` [проверяет повышение версии пакета](implementation.md#проверка-версии-выпуска-пакета-adr-258) с учётом публичных модулей, специализаций и двоичных контрактов компонентов.

`build/compiler/syntrel check-api examples/api/v1/sensor.lsyn examples/api/v2/sensor.lsyn` [сравнивает публичные контракты](implementation.md#сравнение-публичных-контрактов-модулей-adr-252) двух версий модуля. В этом примере компилятор обнаруживает новый тип ошибки при неизменной записи `Result[Int]` и возвращает код 3. Код 4 обозначает необходимость дополнительной проверки.

При изменении поля `module` проверьте, как пользователи создают структуру. Например, если `step` идёт первым, а закрытый кэш имеет значение по умолчанию, вызов `Counter(2)` задаёт шаг. Перенос кэша перед `step` ломает этот вызов. Вызов `Counter(step = 2)` продолжает работать. [Правила сравнения](implementation.md#совместимость-закрытых-полей-adr-854) учитывают оба способа.

Если клиенту важен только шаг, используйте `case Counter(step = x, *_):`. Такой образец допускает новые поля. Вариант `case Counter(step = x):` требует точного набора полей, поэтому даже добавление первого закрытого поля с начальным значением нарушит совместимость. [Правила для образцов и значений функций](implementation.md#совместимость-образцов-и-значений-функций-adr-855).

`build/compiler/syntrel check-api examples/api/v1/batch.lsyn examples/api/v2/batch.lsyn --client examples/api/client.lsyn` [проверяет один клиент с двумя версиями библиотеки](implementation.md#сравнение-специализаций-по-коду-клиента-adr-253). В этом примере клиент компилируется с обеими версиями, но изменился выведенный тип ошибки для двух специализаций функции first. Команда возвращает код 3.

Чтобы [проверить несколько приложений](implementation.md#проверка-нескольких-клиентов-и-общих-модулей-adr-254), добавьте к предыдущей команде `--client examples/api/status_client.lsyn`. Компилятор проверит оба приложения, включая случай, когда один клиент перестал компилироваться.

`build/compiler/syntrel check --session <файл>` сохраняет результаты проверки отдельных функций до завершения сессии. Повторный запуск проверки доступен по Enter. [Инкрементальная проверка модулей](implementation.md#инкрементальная-проверка-модулей-adr-148)

`build/compiler/syntrel build --session <файл> <бинарник>` [пропускает построение LLVM IR и генерацию машинного кода](implementation.md#проверка-функций-до-llvm-adr-170) для функций с неизменившимися зависимостями в пределах одной сессии. Отчёт показывает, сколько функций пришлось сгенерировать заново. Если бинарник и отслеживаемые зависимости линковки сохранились, [повторная сборка пропускает линковку](implementation.md#пропуск-повторной-линковки-adr-168).

В `check --session` и `build --session` [--cache-bytes N](implementation.md#бюджет-кеша-сессии-adr-211) задаёт общий предел кеша в памяти. По умолчанию доступны 8 МиБ. При `--cache-bytes 0` каждый запрос выполняется заново, включая линковку при сборке.

Команда [`:resources`](implementation.md#ресурсы-сессии-и-отчёты-линковщика-adr-215) в обеих сессиях выводит одну строку JSON с размером кеша, текущей и пиковой памятью процесса и данными последней линковки. Команда не запускает сборку. При использовании Mach-O LLD сессия может передавать через каналы и архив, и отчёт зависимостей.

В сессии сборки машинный код и сведения о линковке занимают до половины бюджета. [Свободное место](implementation.md#общий-бюджет-кеша-сборки-adr-213) доступно для повторного использования результатов семантического анализа.

Если объектный код не помещается целиком, сессия [сохраняет часть функций](implementation.md#частичное-кеширование-функций-adr-212). На платформах с отчётом зависимостей линковщика повтор без правок может обойтись без генерации кода даже при частичном кеше.

Команда `build` по умолчанию оптимизирует весь достижимый код при `-O2`. Для сборки без проходов оптимизатора укажите `build -O0`. В работающей сессии `build --session` команды [`:opt -O0` и `:opt -O2`](implementation.md#смена-оптимизации-в-сессии-сборки-adr-324) сразу запускают пересборку с новым уровнем. Для `build --session` на macOS с LLD 23 и Linux с memfd доступна [линковка без записи временного архива](implementation.md#инкрементальная-сборка-без-записи-архива-adr-173).

`build/compiler/syntrel check-api examples/api/v1/sensor.lsyn examples/api/v2/sensor.lsyn --component read_count` [сравнивает контракты component v1 по исходникам](implementation.md#сравнение-контрактов-загружаемых-компонентов-adr-256). Для этого примера команда возвращает код 3 из-за изменения типа ошибки.

`build-component` собирает выбранную функцию и её достижимые зависимости в загружаемую библиотеку. [`check-component`](implementation.md#проверка-готового-компонента-без-загрузки-adr-257) сверяет её контракт с ожидаемой функцией без загрузки библиотеки. `run-component` вызывает её через проверяемый ABI. [Пример и политики выгрузки](implementation.md#загружаемые-aot-компоненты-adr-150)

[Калькулятор для Linux](../examples/portable/README.md#дробные-числа-на-linux) показывает кросс-сборку с Float для роутера MIPS32r2 без аппаратного FPU. Тот же исходник собирается для [Windows](../examples/portable/README.md#дробные-числа-на-windows), [Android](../examples/portable/README.md#дробные-числа-на-android) и [OpenBSD](../examples/portable/README.md#приложения-для-openbsd-x64).

Для [чисел, логических значений, строк и байтов](../examples/portable/README.md#типы-мобильных-функций) обе мобильные сборки автоматически создают типизированный вызов. Например, `MathCore.evaluate(20, 22)` в Kotlin и `MathCore_evaluate(20, 22)` в Swift возвращают объект с полями `status`, `value` и `site`. [Разбор кадра WebSocket](../examples/portable/README.md#своя-функция) принимает массив байтов и возвращает код разбора и полезную нагрузку.

[Списки и массивы](../examples/portable/README.md#списки-и-массивы) можно передавать напрямую из Kotlin и Swift. Например, для `List[Int[32]]` подойдут `IntArray` и `[NSNumber]` соответственно. У фиксированного массива проверяется точное число элементов. В [примере с матрицей](../examples/portable/README.md#вложенные-коллекции) показано, как передавать вложенные коллекции и читать результат.

[Структуры, записи и кортежи](../examples/portable/README.md#структуры-записи-и-кортежи) передаются по полям. Например, функция `inspect` возвращает исходные байты в `field_binary`, их количество в `field_bytes`, а число скалярных значений Unicode в `field_scalars`.

В [списке структур](../examples/portable/README.md#списки-структур) каждому элементу соответствует объект. Например, для `List[Sample]` библиотека SamplesCore создаёт `SamplesCore.Item` в Kotlin и `SamplesCoreItem` в Swift. В [примере со станциями](../examples/portable/README.md#коллекции-внутри-элементов) у каждого объекта есть собственный список показаний и фиксированный массив границ.

Для [Result и Option на мобильных платформах](../examples/portable/README.md#result-и-option-на-мобильных-платформах) проверяйте сначала статус выполнения, затем ветку результата. Например, при неверной кодировке функция `decode` успешно возвращает `Err` с позицией повреждённой последовательности.

Команда `syntrel build-aar examples/working/fixed_add.lsyn add MathCore.aar` собирает библиотеку для Android API 24 и выше. [Пример Kotlin](../examples/portable/README.md#приложение-android-на-kotlin) показывает подключение AAR через Gradle и обработку переполнения.

Команда `syntrel build-xcframework examples/working/fixed_add.lsyn add MathCore.xcframework` собирает библиотеку для iOS. [Пример SwiftUI](../examples/portable/README.md#приложение-ios-на-swiftui) показывает подключение к Xcode и обработку ошибок.

## Язык и библиотека

`build-bundle` собирает переносимый каталог с нативным `run` и библиотеками профилей. `run <профиль>` открывает одну выбранную библиотеку и передаёт ей аргументы. [Пример сборки и запуска](implementation.md#пакет-с-выбором-профиля-при-запуске-adr-151)

`build-bundle --wall-ms 5000 --output-timeout-ms 500` задаёт общий дедлайн и время ожидания вывода для каждого запуска профиля. [Пример с двумя профилями и лимитами](implementation.md#лимиты-выполнения-пакетов-профилей-adr-322)

`build-bundle --cpu-specialized` добавляет к пакету специализированные варианты. Диспетчер выбирает вариант при запуске, а `run --portable` явно выбирает базовый. [Специализация под CPU](implementation.md#выбор-специализации-под-cpu-adr-152)

`Float[32]` и `Float[64]` доступны в интерпретаторе, JIT и AOT. [Среднее двух аргументов и деление](../examples/working/floating.lsyn) · [Числовая семантика](implementation.md#строгая-арифметика-float-adr-153)

`Text.parse_float::[Float[64]]()`, `Float.to_text()` и f-строки позволяют принимать и печатать дробные числа. [CLI-утилита среднего](../examples/working/average_cli.lsyn) · [Правила разбора и форматирования](implementation.md#преобразование-float-и-text-adr-154)

Функции `files.read_text`, `files.read_bytes`, `files.write_text` и `files.write_bytes` читают и записывают файлы с типизированными ошибками. При записи параметр [`sync_data = true`](tutorial/README.md#как-проверить-запись-перед-заменой-файла) запрашивает синхронизацию данных до замены прежнего файла. [CLI-утилита копирования](../examples/working/file_copy.lsyn) · [Правила файлового ввода-вывода](implementation.md#чтение-и-запись-файлов-adr-155)

[Запуск внешней программы](tutorial/README.md#как-запустить-внешнюю-программу) через `process.capture(path)` возвращает статус и раздельные потоки stdout и stderr. Аргументы, ввод и таймаут задаются по желанию. [Утилита записи логов](../examples/working/capture_log.lsyn) · [Правила запуска](implementation.md#запуск-внешних-программ-adr-156)

Аргумент `stdin` принимает байты, включая `stdout` предыдущего вызова. [Конвейер из двух внешних программ](../examples/working/process_pipeline.lsyn) · [Пример запуска](implementation.md#двоичный-ввод-внешней-программы-adr-157)

Для больших потоков `process.pipeline` соединяет программы каналами ОС. Оба вызова работают и в [статических Linux-приложениях](../examples/portable/README.md#дочерние-процессы-на-linux). [Подсчёт байтов через wc](../examples/working/stream_count.lsyn) · [Статусы, ошибки и лимиты](implementation.md#потоковые-конвейеры-процессов-adr-158)

[Суммы по строкам](../examples/working/row_totals.lsyn) пропускают пустые поля через `iter.filter_map` и сообщают номера строк с неверными числами. [Пример запуска](tutorial/README.md#как-пропустить-пустые-поля-и-сохранить-ошибки)

[Статистика по числам из файлов](../examples/working/file_stats.lsyn) использует первые модули стандартной библиотеки на самом языке. [Импорт, обход строк и разбор целых чисел](implementation.md#исходные-модули-стандартной-библиотеки-adr-159)

Флаг `--json` у [file_stats](../examples/working/file_stats.lsyn) включает вывод отчёта через `std.json`. [Сериализация структур и настройка имён полей](implementation.md#генерация-json-для-структур-adr-160)

Структуры поддерживают [значения полей по умолчанию](implementation.md#значения-полей-по-умолчанию-adr-161). В [file_stats](../examples/working/file_stats.lsyn) вызов `Stats()` создаёт новый аккумулятор с нулевыми счётчиками.

`component-session` с параметром `declared` использует [политику загрузки из @load](implementation.md#политика-загрузки-компонента-в-исходном-коде-adr-162). [Пример с выгрузкой после простоя](../examples/working/text_tools/stats.lsyn)

[Рабочий пример отчёта по двум файлам](../examples/working/telemetry_report.lsyn) [разбирает аргументы через `match args`](implementation.md#образцы-последовательностей-adr-176), [читает файлы параллельно](implementation.md#параллельное-чтение-файлов-adr-165) и вычисляет минимум и максимум через присваивание `match` полям структуры. [Запуск и правила присваивания](implementation.md#присваивание-match-полям-и-элементам-коллекций-adr-163)

[Обработка ошибок конвейера](../examples/working/result_pipeline.lsyn) показывает, как [обработать ошибку внутри `do -> Result`](implementation.md#локальный-возврат-из-do-adr-180) и перейти к следующему аргументу. [Комбинаторы Result](implementation.md#локальная-обработка-ошибок-конвейера-adr-164)

[Сумма квадратов положительных чисел](../examples/working/list_pipeline.lsyn) показывает, как разобрать аргументы командной строки и обработать список через [`std.list`](implementation.md#конвейеры-над-списками-adr-181).

[Накопительная сумма](../examples/working/running_total.lsyn) сохраняет исходные числа и обновляет итоги через [индексное присваивание списку](implementation.md#индексная-запись-и-конкатенация-списков-adr-184).

[Подсчёт частот](../examples/working/frequencies.lsyn) использует [frequencies из std.collections](implementation.md#поиск-примеров-по-задаче-adr-806) и выводит слова в порядке ключей. Для подсчёта по вычисляемому ключу есть frequencies_by. Функции unique и unique_by удаляют повторы и сохраняют порядок первых появлений. Выполните `syntrel find --example std.collections.unique_by`, чтобы получить готовый пример.

Если нужны сами элементы, [сгруппируйте их по ключу](tutorial/README.md#как-сгруппировать-элементы-по-ключу) с помощью `group_by`. Функция `group_by_bounded` позволяет ограничить число разных ключей.

[Коды HTTP](../examples/working/status_codes.lsyn) используют [литерал словаря](implementation.md#литералы-словарей-adr-186) с выводом типов ключей и значений.

[Плейлист с восстановлением](../examples/working/playlist.lsyn) показывает, как сохранить список перед редактированием. [Копирование при записи](implementation.md#копирование-списка-при-записи-adr-183) сохраняет прежнее содержимое для повторных откатов.

[Средний балл](../examples/working/scores.lsyn) показывает [вычисление значений через `do` и `if/elif/else`](implementation.md#блоки-if-и-do-со-значением-adr-179).

[Дни недели](../examples/working/week.lsyn) демонстрируют [вложенный разбор аргументов и срезы массива](implementation.md#вложенные-образцы-и-срезы-массивов-adr-178).

[Объединение аргументов](../examples/working/join_args.lsyn) показывает обход [заимствованного остатка `*rest`](implementation.md#заимствованный-остаток-последовательности-adr-177) без промежуточного списка.

[Размеры двух файлов](../examples/working/file_sizes.lsyn) показывают, как вычислять выражения и обрабатывать ошибки внутри `spawn`. [Правила для задач](implementation.md#выражения-в-задачах-adr-174)

[Параллельный подсчёт простых чисел](../examples/working/parallel_primes.lsyn) запускает две пользовательские функции через `tasks.scope`. [Запуск и правила передачи данных](implementation.md#вычислительные-задачи-adr-166)

[Вывод заметки с необязательной подписью](../examples/working/show_note.lsyn) показывает [отдельную обработку ошибок каждой задачи](implementation.md#ошибки-отдельных-задач-adr-171) в одной группе чтения файлов.

> **Простые задачи должны решаться просто, сложные — выразительно, а низкоуровневые — контролируемо. Во всех случаях язык должен оставаться безопасным, предсказуемым и объяснимым.**

Сначала проектируется формальное семантическое ядро. Внешняя форма спроектирована в [Syntax 1.0](syntax.md): значимые отступы, function, val/var, тип после имени, словесная логика, квадратные generics, postfix ? и необязательный атрибут @entry для явной точки входа. Целевая грамматика проверяется на конечном корпусе примеров; компилятор и формальная семантика ещё разрабатываются.

## Документация

| Документ | Назначение |
|---|---|
| [Vision](vision.md) | Философия и границы проекта |
| [Requirements](requirements.md) | Свод согласованных требований с уточнениями по итогам исследования |
| [Language Specification](language-specification.md) | Каркас нормативной семантики |
| [Syntax 1.0](syntax.md) | Итоговая внешняя грамматика и примеры |
| [Syntax Coverage](syntax-coverage.md) | Связь с требованиями и воспроизводимость проверки |
| [Аудит Syntax 1.0](research/syntax-validation-audit.md), [итерация 2](research/syntax-audit-round2.md), [итерация 3](research/syntax-audit-round3.md), [итерация 4](research/syntax-audit-round4.md), [итерация 5](research/syntax-audit-round5.md), [итерация 6](research/syntax-audit-round6.md), [итерация 7](research/syntax-audit-round7.md), [итерация 8](research/syntax-audit-round8.md), [итерация 9](research/syntax-audit-round9.md), [итерация 10](research/syntax-audit-round10.md), [итерация 11](research/syntax-audit-round11.md), [итерация 12](research/syntax-audit-round12.md), [итерация 13](research/syntax-audit-round13.md), [итерация 14](research/syntax-audit-round14.md), [итерация 15](research/syntax-audit-round15.md), [итерация 16](research/syntax-audit-round16.md), [итерация 17](research/syntax-audit-round17.md), [итерация 18](research/syntax-audit-round18.md), [итерация 19](research/syntax-audit-round19.md), [итерация 20](research/syntax-audit-round20.md), [итерация 21](research/syntax-audit-round21.md), [итерация 22](research/syntax-audit-round22.md), [итерация 23](research/syntax-audit-round23.md), [итерация 24](research/syntax-audit-round24.md), [итерация 25](research/syntax-audit-round25.md), [итерация 26](research/syntax-audit-round26.md), [итерация 27](research/syntax-audit-round27.md), [итерация 28](research/syntax-audit-round28.md), [итерация 29](research/syntax-audit-round29.md), [итерация 30](research/syntax-audit-round30.md), [итерация 31](research/syntax-audit-round31.md), [итерация 32](research/syntax-audit-round32.md), [итерация 33](research/syntax-audit-round33.md), [итерация 34](research/syntax-audit-round34.md), [итерация 35](research/syntax-audit-round35.md), [итерация 36](research/syntax-audit-round36.md), [итерация 37](research/syntax-audit-round37.md), [итерация 38](research/syntax-audit-round38.md), [итерация 39](research/syntax-audit-round39.md), [итерация 40](research/syntax-audit-round40.md), [итерация 41](research/syntax-audit-round41.md), [итерация 42](research/syntax-audit-round42.md), [итерация 43](research/syntax-audit-round43.md), [итерация 44](research/syntax-audit-round44.md), [итерация 45](research/syntax-audit-round45.md), [итерация 46](research/syntax-audit-round46.md), [итерация 47](research/syntax-audit-round47.md), [итерация 48](research/syntax-audit-round48.md), [итерация 49](research/syntax-audit-round49.md), [итерация 50](research/syntax-audit-round50.md), [итерация 51](research/syntax-audit-round51.md), [итерация 52](research/syntax-audit-round52.md), [итерация 53](research/syntax-audit-round53.md), [итерация 54](research/syntax-audit-round54.md), [итерация 55](research/syntax-audit-round55.md), [итерация 56](research/syntax-audit-round56.md) | Проверка против исследованных жалоб, контрпримеры и единый стиль имён |
| [Примеры](../examples/README.md) | Демонстрационные консольные программы с аргументами и ожидаемыми результатами |
| [Type System](type-system.md) | Типы, арифметика, generics, контракты |
| [Memory Model](memory-model.md) | Владение, размещение и освобождение ресурсов |
| [Execution Model](execution-model.md) | Вычисления, ошибки, конкурентность и жизненный цикл кода |
| [Compiler Architecture](compiler-architecture.md) | IR, LLVM, инкрементальность, кеш, инструментарий |
| [Research](research.md) | Методология, реестр свидетельств и результаты первого этапа |
| [ADR](adr.md) | Реестр принятых решений и их последствий |
| [Roadmap](../ROADMAP.md) | Этапы разработки и критерии готовности |
| [Benchmarks](benchmarks.md) | Метрики и сценарии проверки |
| [Open Questions](open-questions.md) | Нерешённые вопросы и исследовательские риски |

## Проверка синтаксического дизайна

~~~sh
./research/final_syntax/run-check.sh
~~~

Проверяет примеры и отрицательные случаи на EBNF с временной зависимостью, без LLVM, установки в компилятор и постоянного кеша. Это не выполнение программ языка и не верификация семантики. Полная проверка за одну временную установку зависимости: ./research/final_syntax/run-check.sh --all. Отдельные диагностические проверки:

~~~sh
./research/final_syntax/run-check.sh --audit
./research/final_syntax/run-check.sh --stress
./research/final_syntax/run-check.sh --layout
./research/final_syntax/run-check.sh --unicode
./research/final_syntax/run-check.sh --types
./research/final_syntax/run-check.sh --attributes
./research/final_syntax/run-check.sh --coverage
./research/final_syntax/run-check.sh --parser-audit
./research/final_syntax/run-check.sh --ergonomics
./research/final_syntax/run-check.sh --control
./research/final_syntax/run-check.sh --scope
./research/final_syntax/run-check.sh --patterns
./research/final_syntax/run-check.sh --diagnostics
./research/final_syntax/run-check.sh --format
./research/final_syntax/run-check.sh --assignments
./research/final_syntax/run-check.sh --pipelines
./research/final_syntax/run-check.sh --literals
./research/final_syntax/run-check.sh --composition
./research/final_syntax/run-check.sh --format-identity
./research/final_syntax/run-check.sh --documentation
./research/final_syntax/run-check.sh --coordinates
./research/final_syntax/run-check.sh --repl-audit
./research/final_syntax/run-check.sh --repl-status examples/number_stats.lsyn
./research/final_syntax/run-check.sh --lint-names examples/number_stats.lsyn
./research/final_syntax/run-check.sh --doc-map examples/number_stats.lsyn
./research/final_syntax/run-check.sh --scope-map examples/number_stats.lsyn
~~~

Контекстные стресс-тесты проверяют одни и те же выражения в нескольких областях вычисления; линтер не меняет идентификаторы и не делает стиль ошибкой синтаксиса. Затенение не предупреждение; информационный отчёт по запросу: ./research/final_syntax/run-check.sh --lint-names --show-shadowing <file>. Профиль Unicode зафиксирован в компактной таблице официальных данных; для сравнения хостов можно запустить PYTHON=python3.12 ./research/final_syntax/run-check.sh --unicode. В обычном запуске не загружаются исходные UCD-файлы. Для быстрой исследовательской проверки явных файлов: ./research/final_syntax/run-check.sh --engine deterministic examples/number_stats.lsyn; по умолчанию сохраняется независимый Earley-эталон. Проверка --repl-status сообщает структурное состояние перед интерактивным выполнением и формы ожидаемых токенов языка при ошибке разбора (JSON, программы не запускаются). --scope-map выводит лексические группы деклараций, sites всех альтернатив, связи, области и отложенные рёбра внешнего поиска (информационный JSON, не HIR resolver). Полная проверка включает более длительный дифференциальный и воспроизводимый генеративный аудит комбинаций и одношаговых изменений.

## Правила работы

- Утверждённые требования меняются только после согласования; гипотезы проверяются экспериментами.
- Документы не являются завершённой формальной спецификацией: неформализованные положения не выдаются за доказанные гарантии.
- Не вводить новый механизм языка без обоснования, если существующие примитивы или библиотека решают ту же задачу.
- Безопасность, корректность и предсказуемость предшествуют оптимизациям.
- Лимиты кеша, минимизация дисковых записей и работающая базовая инкрементальность — требования первого прототипа.
- Сложность раскрывается постепенно: простая программа без обязательного проекта, сложные механизмы доступны по необходимости, без изменения семантики.
