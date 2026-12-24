# Syntrel — исследовательский язык программирования на LLVM

**Syntrel.** Simple by design. Safe by construction. Имя выбрано 24 декабря 2026 г. ([ADR 352](docs/adr.md)): *Syn* — syntax, *trel* — trust и reliability. Команды и каталоги установки пока используют техническое имя `new-lang`; перенос имени на инструменты решается отдельно.

[![CI](https://github.com/ASlava12/Syntrel/actions/workflows/ci.yml/badge.svg)](https://github.com/ASlava12/Syntrel/actions/workflows/ci.yml)

Сборка и тесты в CI ([ADR 353](docs/adr.md)): Release собирается на каждый push в `main` и на PR, тесты сообщают результат, но не блокируют сборку. Выпуск собирается по тегу `vX.Y.Z` или `vX.Y.Z-rc.N`; у стабильного тега тесты обязательны, у rc — рекомендательные.

**[Учебник языка на русском](docs/tutorial/README.md)** · [Примеры учебника](docs/tutorial/examples/) · [Упражнения с решениями](docs/tutorial/exercises.md)

`new-lang test docs/tutorial/examples/stats_test.lang` запускает [три проверки статистики](docs/tutorial/README.md#9-автоматические-тесты). Добавьте [`--both`](docs/implementation.md#проверка-тестов-в-двух-режимах-adr-272) перед именем файла для сравнения интерпретатора с LLVM JIT. Для запуска каждого теста в отдельном нативном процессе выберите [`--aot`](docs/implementation.md#нативный-запуск-тестов-adr-275). [Правила запуска тестов](docs/implementation.md#тестовые-функции-и-проверка-выпуска-adr-271)

Работающий исследовательский прототип. [Изменения в 0.3.0](CHANGELOG.md) · [Сборка и проверка архива SDK](docs/implementation.md#архивы-sdk-и-переход-на-030-adr-328) · [Оценка готовности и полный ROADMAP после ADR 245](ROADMAP.md) · [Исходные требования](docs/requirements.md)

[Сборка и тестирование на Linux](docs/implementation.md#нативная-проверка-linux-aarch64-adr-316) · [Установка и перенос SDK](docs/implementation.md#переносимый-sdk-adr-216) · [SDK для Linux без системной LLVM](docs/implementation.md#упаковка-sdk-для-linux-adr-326) · [Повторная упаковка SDK на macOS](docs/implementation.md#повторное-использование-библиотек-sdk-adr-273) · [Управляемое обновление и откат SDK](docs/implementation.md#управляемое-обновление-sdk-adr-274) · [Сборка примера обработки журналов](docs/implementation.md#запуск-пилота). На Linux с пакетами dpkg и на macOS с Homebrew упаковщик включает библиотеки LLVM. Для нативной линковки нужны инструменты разработчика Apple.

Команда [`new-lang --version --json`](docs/implementation.md#версии-интерфейсов-и-манифест-sdk-adr-327) показывает версию компилятора, фактически загруженную LLVM, версии ABI и форматов, контрольные суммы установочных заголовков и встроенных модулей. Для проверки комплекта без запуска компилятора используйте `python3 compiler/package-sdk.py --verify /path/to/sdk`.

[Диагностика вызовов](docs/implementation.md#цепочка-вызовов-при-ошибке-adr-222) — укажите `--trace` перед именем файла при запуске или сборке, чтобы увидеть до 32 мест вызова при ошибке. В `build --session` команды [`:trace on` и `:trace off`](docs/implementation.md#трассировка-в-сессии-сборки-adr-325) включают и отключают вывод мест вызова и сразу пересобирают программу. Опция также доступна в `repl --trace`, [`build-component --trace` и `build-bundle --trace`](docs/implementation.md#трассировка-динамических-компонентов-adr-223).

[Проверка устойчивости компилятора](docs/implementation.md#устойчивость-интерактивного-разбора-adr-318) включает ввод по частям в REPL и отдельную сборку с libFuzzer, ASan и UBSan.

[Разбор журналов CTest](examples/working/ctest_summary.lang) использует ленивое разбиение текста на поля и выдаёт JSON. [Пример запуска](docs/tutorial/README.md#как-разбить-строку-на-поля) · [Замеры времени и памяти](docs/benchmarks.md#журналы-ctest-adr-317)

[Подсчёт частот по строкам файла или stdin](docs/tutorial/examples/frequencies.lang) использует [потоковую свёртку по ключу](docs/implementation.md#потоковая-свёртка-по-ключу-adr-277) и устойчивую сортировку.

[Пример input_summary](examples/working/input_summary.lang) применяет одну функцию к строкам в памяти и к stdin через [Input и reader.try_fold](docs/implementation.md#изменяемые-источники-данных-adr-229). [Блок чтения](docs/implementation.md#результат-блока-чтения-и-нумерации-adr-238) закрывает stdin-читатель до обработки результата. Команда `printf 'ok\na🌳猫\n' | new-lang start examples/working/input_summary.lang` выведет `Longest line: 3 Unicode scalars`.

[Пример с показаниями датчиков](examples/working/specialized_errors.lang) показывает [вывод разных типов ошибок для одного обобщённого метода](docs/implementation.md#вывод-ошибок-при-специализации-adr-249).

[Утилита чтения заметки](examples/working/inferred_errors.lang) использует [вывод ошибок именованных функций](docs/implementation.md#вывод-ошибок-именованных-функций-adr-246). Запуск из корня проекта доступен командой `build/compiler/new-lang start examples/working/inferred_errors.lang README.md`.

[Пример task_errors](examples/working/task_errors.lang) показывает, как две задачи с тремя возможными типами ошибок [передают причины в объявленное перечисление](docs/implementation.md#объединение-ошибок-задач-adr-245) через `join(...)?`.

[Пример copy_stdin](examples/working/copy_stdin.lang) копирует двоичный поток блоками по 64 КиБ. Компилятор [выводит общий тип ошибок чтения и записи](docs/implementation.md#вывод-объединения-ошибок-скрипта-и-repl-adr-244) по двум операторам `?`.

[Пример heterogeneous_errors](examples/working/heterogeneous_errors.lang) показывает [сбор разных типов ошибок](docs/implementation.md#сбор-разнородных-ошибок-adr-243) записи, сброса буфера и закрытия журнала в одном списке.

[Пример fallible_context](examples/working/fallible_context.lang) показывает [сохранение ошибок записи и закрытия](docs/implementation.md#ошибки-завершения-контекста-adr-242). У двух вложенных контекстов ошибки закрытия добавляются к общей ошибке операции в порядке завершения.

[Пример resource](examples/working/resource.lang) показывает [обязательное завершение ресурса](docs/implementation.md#обязательное-завершение-ресурса-adr-241). Если удалить блок with и оставить созданную запись без владельца, компилятор сообщит об ошибке E_RESOURCE.

[Пример noncopyable](examples/working/noncopyable.lang) передаёт билет через обобщённую функцию и Option в блок with. Атрибут [@noncopyable](docs/implementation.md#некопируемые-структуры-adr-240) исключает неявное копирование билета.

[Пример context](examples/working/context.lang) показывает [пользовательский блок with](docs/implementation.md#пользовательские-контексты-with-adr-236). При раннем возврате сначала выполняется отложенное действие тела, затем завершается контекст. В этом же примере [блок со значением](docs/implementation.md#значение-пользовательского-блока-with-adr-237) вычисляет расстояние между двумя числами. Функция handoff показывает [передачу контекста через take](docs/implementation.md#передача-именованного-значения-в-with-adr-239).

[Утилита checked_feed](examples/working/checked_feed.lang) проверяет заголовок `# ready` и [возвращает читатель внутри Result](docs/implementation.md#условная-передача-читателя-adr-235). Запускать можно командой `new-lang start examples/working/checked_feed.lang feed.txt`.

[Утилита select_feed](examples/working/select_feed.lang) читает новый файл после заголовка `# ready` или выбирает резервный файл. Пример показывает [возврат вложенного читателя](docs/implementation.md#возврат-вложенного-читателя-adr-234). Запускать можно командой `new-lang start examples/working/select_feed.lang candidate.txt backup.txt`.

[Утилита line_window](examples/working/line_window.lang) выбирает файл или stdin в функции [open_lines с передачей владения](docs/implementation.md#передача-владения-читателем-при-возврате-adr-233) и читает строки с помощью [reader.window](docs/implementation.md#чтение-диапазона-из-input-и-частичный-вывод-типов-adr-230). Например, `new-lang start examples/working/line_window.lang 5 10 data.txt` пропустит первые пять строк и выведет до десяти следующих.

[Пример numbered_rows](examples/working/numbered_rows.lang) передаёт [нумерованный источник в функцию](docs/implementation.md#передача-нумерованного-источника-в-функцию-adr-232) и продолжает нумерацию в цикле. Команда `printf '\nname\nAda\n\nLinus\n' | new-lang start examples/working/numbered_rows.lang` найдёт заголовок на строке 2 и выведет записи с номерами 3 и 5.

[Чтение таблицы из stdin](examples/working/table_rows.lang) показывает, как [передать поток в функцию](docs/implementation.md#заимствование-читателя-функцией-adr-226) через `read_header(inout rows)` и продолжить обработку в `for`. [Сравнение файлов](examples/working/compare_lines.lang) использует два одновременно открытых читателя. [Правила владения потоком](docs/implementation.md#пошаговое-чтение-потоков-adr-224).

**Реализация начата; [факториал](examples/working/factorial.lang), [кортеж с частным и остатком](examples/working/divmod.lang), [геометрия со структурами и записями](examples/working/geometry.lang), [деление с enum и match](examples/working/division.lang), [типизированные ошибки, generic типы, Option/Result и ?](examples/working/result.lang), [обобщённые функции](examples/working/generic_functions.lang), [методы и интерфейсы](examples/working/interfaces.lang), [параметрические интерфейсы](examples/working/generic_interfaces.lang), [функциональные контракты](examples/working/contracts.lang), [проверяемые типы и инварианты](examples/working/refinements.lang), [проверяемые преобразования](examples/working/conversions.lang), [fallible конструкторы](examples/working/checked_construction.lang), [Unicode Text/Bytes](examples/working/text_bytes.lang), [Char, индексирование и срезы](examples/working/sequences.lang), [фиксированные массивы](examples/working/arrays.lang), [новые формы конвейеров и образцов](examples/working/ergonomics.lang) и [изменяемые массивы](examples/working/indexed_updates.lang) уже выполняются интерпретатором, JIT и AOT.** [Текущее состояние C++ семантического ядра и инструкции сборки](docs/implementation.md). [Динамические списки](examples/working/lists.lang) также работают во всех трёх режимах, с типизированным `List[T]` runtime и проверяемым ABI. [Цикл for](examples/working/iteration.lang) обходит List, Array, Text и Bytes, включая деструктурирование и контроль Result. [enumerate](examples/working/enumerate.lang) нумерует элементы цикла с заданного номера. [Сохранённую нумерацию](examples/working/enumerated_values.lang) можно вернуть из функции и использовать повторно. [Пошаговый обход](examples/working/cursors.lang) позволяет продолжить цикл с позиции, полученной из next(). [Пользовательские итераторы и ленивый range](examples/working/iterators.lang) используют обычные обобщённые интерфейсы, без отдельного синтаксиса. [Временные заимствования и inout](examples/working/access.lang) проверяют логические места, инварианты и порядок вычислений во всех трёх режимах. [Defer и завершение областей](examples/working/deferred_cleanup.lang) работают при обычном и раннем выходе. [Явный take](examples/working/ownership.lang) проверяет перемещения и повторную инициализацию, с физической передачей владения при доказанном последнем использовании. [Неизменяемый Shared[T]](examples/working/shared.lang) сохраняет явную идентичность и позволяет получить независимый снимок значения, без tracing GC. [Проверяемые эффекты](examples/working/effects.lang) выводятся транзитивно, а явная верхняя граница проверяется компилятором; команда effects показывает итоговый контракт. [Функции первого класса](examples/working/callables.lang) уже поддерживают типизированные ссылки, generic-комбинаторы, динамический выбор и косвенные вызовы во всех трёх режимах. [Замыкания и лямбды](examples/working/closures.lang) поддерживают безопасные снимки захватов, возвращаемые функции и непосредственные стадии конвейера без обязательного выделения среды. [Явная точка входа](examples/working/entry.lang) поддерживает запуск через start/start-jit, аргументы ОС и переносимый ExitStatus; emit-entry создаёт объект с packed ABI. [Консольное CLI-приложение](examples/working/console.lang) уже печатает аргументы ОС с типизированными ошибками записи, общим runtime и проверяемым эффектом io в interpreter/JIT/AOT. [Текстовая CLI-утилита](examples/working/text_cli.lang) выбирает режим, обращается с Unicode, выводит результат и возвращает ExitStatus. **Самостоятельный AOT:** `new-lang build examples/working/text_cli.lang ./text-tool` создаёт обычный исполняемый файл без LLVM в runtime. [Корневой скрипт](examples/working/script.lang) работает без объявления @entry и выводит единую границу Result для постфиксного ?. [Форматированные строки](examples/working/formatted_text.lang) вычисляют поля как обычные выражения и форматируют Text, Char, Bool и целые числа. Syntax 1.0 остаётся целевой спецификацией; полноценный компилятор развивается по этапам.

Цель — исследовать, можно ли совместить читаемость Python, композицию Bash, безопасность Rust и низкоуровневый контроль без обязательного сборщика мусора и без постоянной борьбы с аннотациями времени жизни.

`build/compiler/new-lang repl` запускает интерактивный интерпретатор с сохранением привязок и объявлений. Команда [`:type выражение`](docs/tutorial/README.md#как-узнать-тип-без-запуска) показывает тип без выполнения кода. Команда [`:effects выражение`](docs/tutorial/README.md#какие-эффекты-возможны) показывает возможные эффекты вызова. [Импорты и справка REPL](docs/implementation.md#импорты-и-справка-repl-adr-187) доступны через `from std import list`, `:help list` и `:help list.map`. [Использование REPL](docs/implementation.md#интерактивный-интерпретатор-adr-146)

[Автодополнение](docs/implementation.md#автодополнение-repl-adr-190) работает по Tab в терминале с libedit. Команда `:complete префикс` доступна во всех сборках. [Предыдущая оценка после ADR 190](docs/readiness-190.md).

[Обычный запуск](docs/implementation.md#запуск-без-настройки-ресурсов-adr-333) не требует расчёта числа шагов. Попробуйте `build/compiler/new-lang start-jit examples/working/million_sum.lang`. Справка открывается через `new-lang --help`, синтаксис команды через `new-lang --help build`, все параметры через `new-lang --help all`.

[Лимиты списков, Text и Bytes](docs/implementation.md#лимиты-списков-и-двоичных-данных-adr-192) настраиваются при запуске и сборке. При [запуске функций и тестов](docs/implementation.md#локальные-вычисления-и-тесты-adr-334) действуют те же настройки, что и у приложений. В REPL команда `:limits` показывает текущие значения, `:limits list-elements 100` ограничивает длину списка, а `:limits list-elements off` снимает этот предел.

[Пример подсчёта строк и байтов](examples/working/wc.lang) использует `Bytes.count_byte(10)`. Запуск — `build/compiler/new-lang start examples/working/wc.lang README.md`. [Сравнение с системной wc](docs/benchmarks.md#подсчёт-строк-и-байтов).

[Ограничение размера файла](docs/tutorial/README.md#как-ограничить-размер-файла) через `files.read_text(path, max_bytes = 65536)` и `files.read_bytes` позволяет обработать `FileError.TooLarge` до разбора содержимого. При чтении целиком нужна память под весь файл. Для больших журналов используйте `files.lines(path)` или `files.chunks(path)`.

[Потоковое чтение файлов](docs/implementation.md#потоковое-чтение-файлов-adr-195) доступно через `files.lines(path)` и `files.chunks(path)`. [Размер блока](docs/implementation.md#автоматический-размер-блока-adr-336) выбирается автоматически.

[Чтение UTF-8](docs/implementation.md#потоковое-чтение-utf-8-adr-196) через `files.text_chunks(path)` возвращает блоки из целых скалярных значений Unicode. Запустите [пример](examples/working/utf8_check.lang) командой `build/compiler/new-lang start examples/working/utf8_check.lang README.md`.

[Стандартный ввод](docs/implementation.md#стандартный-ввод-и-конвейеры-ос-adr-197) читается блоками через `stdin.chunks()` и `stdin.text_chunks()`. Пример конвейера — `printf 'hello\n' | build/compiler/new-lang start examples/working/wc.lang`.

[Фильтр с таймаутом](examples/working/timed_filter.lang) использует `stdin.chunks(timeout_ms = 1000)` и обрабатывает [FileError.TimedOut](docs/implementation.md#таймаут-стандартного-ввода-adr-200).

[Нумератор строк](examples/working/number_lines.lang) читает UTF-8 через `files.lines(path)` и `stdin.lines()`. [Правила построчного чтения](docs/implementation.md#построчное-чтение-utf-8-adr-201)

Для потоков с ограниченным размером записи доступны [stdin.lines(max_bytes = 8192) и files.lines(path, max_bytes = 8192)](docs/implementation.md#ограничение-длины-входной-строки-adr-205).

[Экранированные строки JSON](docs/tutorial/README.md#как-читать-экранированные-строки-json) поддерживают пары суррогатов Unicode и проверку ошибок с байтовыми смещениями.

[Пропуск последовательности байтов](docs/tutorial/README.md#как-пропустить-пробелы-в-байтах) через `Bytes.skip_any` используется в парсере JSON для пропуска пробелов и чтения последовательностей цифр.

[Чтение файла JSON в структуру](docs/tutorial/README.md#как-разобрать-файл-сразу-в-структуру) через `json.deserialize_bytes::[T]` и запись в UTF-8 через `json.encode_bytes` показаны на примере списка пользователей.

[Чтение JSON из Bytes](docs/tutorial/README.md#как-отличить-ошибку-utf-8-от-ошибки-json) через `json.decode_bytes` позволяет отдельно обработать ошибку кодировки и ошибку разбора документа.

[Обработка журнала размером 2 ГиБ](docs/implementation.md#как-обработать-журнал-размером-2-гиб) показана на примере построчного чтения без дополнительных параметров.

[Пилотный анализатор JSON Lines](examples/working/log_summary.lang) считает записи по уровням из файла или stdin. [Формат записей, запуск и сравнение с Python](docs/implementation.md#сводка-журналов-json-lines-adr-202).

При чтении из канала анализатор принимает [--timeout-ms 500](docs/implementation.md#настраиваемый-таймаут-stdin-adr-206). Если очередная строка не поступила вовремя, он сообщает её номер и возвращает код 124.

Для выходного канала с одним писателем [--output-timeout-ms 500](docs/implementation.md#ограничение-ожидания-вывода-adr-207) ограничивает ожидание отправки данных в stdout и stderr. Флаг указывается перед исходным файлом в `start`, `start-jit`, `build` или перед именем каталога в `build-bundle`.

[Общий дедлайн](docs/implementation.md#дедлайн-выполнения-программы-adr-208) задаётся через `--wall-ms 5000` перед исходником в `start`, `start-jit`, `build` или перед каталогом в `build-bundle`. При истечении срока процесс принудительно завершается с кодом 124 без очистки средствами языка. Уже выполненные записи сохраняются.

При [записи файла](docs/implementation.md#сохранность-файла-при-прерывании-записи-adr-209) нехватка места и исчерпание дисковой квоты возвращают `FileError.NoSpace`. Прежняя версия файла сохраняется до успешной замены.

Если запись уже опубликована, но временный каталог убрать не удалось, [FileError.PublishedWithCleanupError](docs/implementation.md#проверка-временных-файлов-и-ошибки-очистки-adr-210) позволяет сообщить о проблеме без повторной записи.

Метод [Bytes.find_any](docs/implementation.md#поиск-байтов-в-наборе-adr-203) ищет первое совпадение с любым байтом набора. [Измерения на JSON Lines](docs/benchmarks.md#поиск-разделителей-json).

[Двоичный фильтр](examples/working/byte_filter.lang) копирует байты из stdin в stdout и сообщает их количество в stderr. [Правила вывода и общий лимит](docs/implementation.md#раздельный-и-двоичный-вывод-adr-198)

Для [интерактивного LLVM JIT](docs/implementation.md#llvm-jit-в-repl-adr-188) запустите `build/compiler/new-lang repl --jit`. Команды `:mode interpret` и `:mode jit` переключают режим с сохранением значений. Команда `:stats` показывает использование машинного кода и объём кеша. Для значений переменной длины JIT выделяет [буфер по фактическому размеру результата](docs/implementation.md#точный-размер-результата-jit-adr-193).

Запуск с [локальными модулями](docs/implementation.md#локальные-модули-и-перезагрузка-repl-adr-189) через `build/compiler/new-lang repl --root examples/working --jit` позволяет выполнить `from text_tools.stats import count_scalars`. Команда `:modules` показывает зависимости, а `:reload` применяет совместимые изменения с диска.

Многомодульные приложения используют локальные импорты и собираются в самостоятельные бинарники. [Пример с аргументами командной строки](examples/working/module_demo.lang)

`build/compiler/new-lang lock --check examples/packages/monitor/package.nlpkg` [сверяет версии и исходники зависимостей](docs/implementation.md#диапазоны-версий-и-фиксация-локальных-зависимостей-adr-261) с файлом фиксации. Команда `build/compiler/new-lang start --package examples/packages/monitor/package.nlpkg --locked examples/packages/monitor/main.lang` запускает пример с обязательной проверкой зависимостей.

[Размер локального проекта](docs/implementation.md#загрузка-пакетов-и-выбор-версий-adr-342) заранее задавать не требуется. С манифестом и без него компилятор читает исходники по мере необходимости. Для воспроизводимого выбора версий сохраните файл `.lock` вместе с проектом и используйте `--locked` при сборке.

`build/compiler/new-lang start --package examples/packages/compare/package.nlpkg examples/packages/compare/main.lang` запускает [две версии одной библиотеки](docs/implementation.md#изоляция-версий-пакетов-и-одноимённых-модулей-adr-260) в одной программе. Пример показывает, как изменилась обработка показания 101.

`build/compiler/new-lang start --package examples/packages/catalog/package.nlpkg --locked examples/packages/catalog/main.lang` запускает [пример выбора общей версии](docs/implementation.md#выбор-версий-из-локального-каталога-adr-262) для магазина и склада. Обе стороны используют один тип `Quote`.

`build/compiler/new-lang start --package examples/packages/preview/package.nlpkg --locked examples/packages/preview/main.lang` [сравнивает тарифы стабильной и предварительной версий библиотеки](docs/implementation.md#предварительные-версии-пакетов-adr-263) в одной программе.

`new-lang fetch package.nlpkg` [получает исходники Git-зависимостей](docs/implementation.md#зависимости-из-git-по-коммиту-adr-264) для указанных коммитов. После этого `new-lang lock package.nlpkg` фиксирует версии и контрольные суммы. Сборка с `--package package.nlpkg --locked` работает без сети и установленного Git.

[Загрузка больших зависимостей](docs/implementation.md#потоковая-загрузка-исходников-из-git-adr-343) выполняется автоматически. Во время обновления старый `.sources` остаётся доступен, пока формируется новый. Для временных объектов Git, загружаемых исходников и нового снимка нужно свободное место на диске.

Для [закрытого Git-репозитория](docs/implementation.md#закрытые-git-репозитории-по-https-adr-265) укажите `new-lang fetch --credential-helper https://git.example.org/team/tools.git /opt/team/bin/git-reader package.nlpkg`. Помощник выбирается по точному URL. Файл сертификатов для этого запуска можно задать через `--ca-file`.

[Реестр пакетов](docs/implementation.md#реестр-пакетов-с-индексом-в-git-adr-266) позволяет задать один Git-индекс в корневом манифесте и подключать пакеты по имени и диапазону версий через `dependency tools ^1.0.0 registry`.

Для [подготовки выпуска](docs/implementation.md#подготовка-выпуска-и-проверка-индекса-adr-267) используйте `new-lang registry-add registry.nlindex <git+https-url#commit>`. Перед добавлением нового выпуска компилятор [проверит его модули и зависимости](docs/implementation.md#проверка-выпуска-с-зависимостями-adr-268). Для [проверки генерации машинного кода](docs/implementation.md#нативная-проверка-библиотек-перед-публикацией-adr-269) на нескольких платформах повторите `--target <triple>` перед именем индекса. Команда `new-lang check-registry previous.nlindex registry.nlindex` проверяет без сети, что все прежние выпуски остались на своих адресах и коммитах.

Параметр [`registry-add --client example.lang`](docs/implementation.md#сборка-клиентских-примеров-перед-публикацией-adr-270) проверяет специализации обобщённых функций на локальной программе. По умолчанию программа линкуется во временном каталоге без запуска.

`build/compiler/new-lang check-release examples/api/v1/package.nlpkg examples/api/v2/package.nlpkg --client batch examples/api/client.lang` [проверяет повышение версии пакета](docs/implementation.md#проверка-версии-выпуска-пакета-adr-258) с учётом публичных модулей, специализаций и двоичных контрактов компонентов.

`build/compiler/new-lang check-api examples/api/v1/sensor.lang examples/api/v2/sensor.lang` [сравнивает публичные контракты](docs/implementation.md#сравнение-публичных-контрактов-модулей-adr-252) двух версий модуля. В этом примере компилятор обнаруживает новый тип ошибки при неизменной записи `Result[Int]` и возвращает код 3. Код 4 обозначает необходимость дополнительной проверки.

`build/compiler/new-lang check-api examples/api/v1/batch.lang examples/api/v2/batch.lang --client examples/api/client.lang` [проверяет один клиент с двумя версиями библиотеки](docs/implementation.md#сравнение-специализаций-по-коду-клиента-adr-253). В этом примере клиент компилируется с обеими версиями, но изменился выведенный тип ошибки для двух специализаций функции first. Команда возвращает код 3.

Чтобы [проверить несколько приложений](docs/implementation.md#проверка-нескольких-клиентов-и-общих-модулей-adr-254), добавьте к предыдущей команде `--client examples/api/status_client.lang`. Компилятор проверит оба приложения, включая случай, когда один клиент перестал компилироваться.

`build/compiler/new-lang check --session <файл>` сохраняет результаты проверки отдельных функций до завершения сессии. Повторный запуск проверки доступен по Enter. [Инкрементальная проверка модулей](docs/implementation.md#инкрементальная-проверка-модулей-adr-148)

`build/compiler/new-lang build --session <файл> <бинарник>` [пропускает построение LLVM IR и генерацию машинного кода](docs/implementation.md#проверка-функций-до-llvm-adr-170) для функций с неизменившимися зависимостями в пределах одной сессии. Отчёт показывает, сколько функций пришлось сгенерировать заново. Если бинарник и отслеживаемые зависимости линковки сохранились, [повторная сборка пропускает линковку](docs/implementation.md#пропуск-повторной-линковки-adr-168).

В `check --session` и `build --session` [--cache-bytes N](docs/implementation.md#бюджет-кеша-сессии-adr-211) задаёт общий предел кеша в памяти. По умолчанию доступны 8 МиБ. При `--cache-bytes 0` каждый запрос выполняется заново, включая линковку при сборке.

Команда [`:resources`](docs/implementation.md#ресурсы-сессии-и-отчёты-линковщика-adr-215) в обеих сессиях выводит одну строку JSON с размером кеша, текущей и пиковой памятью процесса и данными последней линковки. Команда не запускает сборку. При использовании Mach-O LLD сессия может передавать через каналы и архив, и отчёт зависимостей.

В сессии сборки машинный код и сведения о линковке занимают до половины бюджета. [Свободное место](docs/implementation.md#общий-бюджет-кеша-сборки-adr-213) доступно для повторного использования результатов семантического анализа.

Если объектный код не помещается целиком, сессия [сохраняет часть функций](docs/implementation.md#частичное-кеширование-функций-adr-212). На платформах с отчётом зависимостей линковщика повтор без правок может обойтись без генерации кода даже при частичном кеше.

Команда `build` по умолчанию оптимизирует весь достижимый код при `-O2`. Для сборки без проходов оптимизатора укажите `build -O0`. В работающей сессии `build --session` команды [`:opt -O0` и `:opt -O2`](docs/implementation.md#смена-оптимизации-в-сессии-сборки-adr-324) сразу запускают пересборку с новым уровнем. Для `build --session` на macOS с LLD 23 и Linux с memfd доступна [линковка без записи временного архива](docs/implementation.md#инкрементальная-сборка-без-записи-архива-adr-173).

`build/compiler/new-lang check-api examples/api/v1/sensor.lang examples/api/v2/sensor.lang --component read_count` [сравнивает контракты component v1 по исходникам](docs/implementation.md#сравнение-контрактов-загружаемых-компонентов-adr-256). Для этого примера команда возвращает код 3 из-за изменения типа ошибки.

`build-component` собирает выбранную функцию и её достижимые зависимости в загружаемую библиотеку. [`check-component`](docs/implementation.md#проверка-готового-компонента-без-загрузки-adr-257) сверяет её контракт с ожидаемой функцией без загрузки библиотеки. `run-component` вызывает её через проверяемый ABI. [Пример и политики выгрузки](docs/implementation.md#загружаемые-aot-компоненты-adr-150)

`build-bundle` собирает переносимый каталог с нативным `run` и библиотеками профилей. `run <профиль>` открывает одну выбранную библиотеку и передаёт ей аргументы. [Пример сборки и запуска](docs/implementation.md#пакет-с-выбором-профиля-при-запуске-adr-151)

`build-bundle --wall-ms 5000 --output-timeout-ms 500` задаёт общий дедлайн и время ожидания вывода для каждого запуска профиля. [Пример с двумя профилями и лимитами](docs/implementation.md#лимиты-выполнения-пакетов-профилей-adr-322)

`build-bundle --cpu-specialized` добавляет к пакету специализированные варианты. Диспетчер выбирает вариант при запуске, а `run --portable` явно выбирает базовый. [Специализация под CPU](docs/implementation.md#выбор-специализации-под-cpu-adr-152)

`Float[32]` и `Float[64]` доступны в интерпретаторе, JIT и AOT. [Среднее двух аргументов и деление](examples/working/floating.lang) · [Числовая семантика](docs/implementation.md#строгая-арифметика-float-adr-153)

`Text.parse_float::[Float[64]]()`, `Float.to_text()` и f-строки позволяют принимать и печатать дробные числа. [CLI-утилита среднего](examples/working/average_cli.lang) · [Правила разбора и форматирования](docs/implementation.md#преобразование-float-и-text-adr-154)

Функции `files.read_text`, `files.read_bytes`, `files.write_text` и `files.write_bytes` читают и записывают файлы с типизированными ошибками. При записи параметр [`sync_data = true`](docs/tutorial/README.md#как-проверить-запись-перед-заменой-файла) запрашивает синхронизацию данных до замены прежнего файла. [CLI-утилита копирования](examples/working/file_copy.lang) · [Правила файлового ввода-вывода](docs/implementation.md#чтение-и-запись-файлов-adr-155)

[Запуск внешней программы](docs/tutorial/README.md#как-запустить-внешнюю-программу) через `process.capture(path)` возвращает статус и раздельные потоки stdout и stderr. Аргументы, ввод и таймаут задаются по желанию. [Утилита записи логов](examples/working/capture_log.lang) · [Правила запуска](docs/implementation.md#запуск-внешних-программ-adr-156)

Аргумент `stdin` принимает байты, включая `stdout` предыдущего вызова. [Конвейер из двух внешних программ](examples/working/process_pipeline.lang) · [Пример запуска](docs/implementation.md#двоичный-ввод-внешней-программы-adr-157)

Для больших потоков `process.pipeline` соединяет программы каналами ОС. [Подсчёт байтов через wc](examples/working/stream_count.lang) · [Статусы, ошибки и лимиты](docs/implementation.md#потоковые-конвейеры-процессов-adr-158)

[Статистика по числам из файлов](examples/working/file_stats.lang) использует первые модули стандартной библиотеки на самом языке. [Импорт, обход строк и разбор целых чисел](docs/implementation.md#исходные-модули-стандартной-библиотеки-adr-159)

Флаг `--json` у [file_stats](examples/working/file_stats.lang) включает вывод отчёта через `std.json`. [Сериализация структур и настройка имён полей](docs/implementation.md#генерация-json-для-структур-adr-160)

Структуры поддерживают [значения полей по умолчанию](docs/implementation.md#значения-полей-по-умолчанию-adr-161). В [file_stats](examples/working/file_stats.lang) вызов `Stats()` создаёт новый аккумулятор с нулевыми счётчиками.

`component-session` с параметром `declared` использует [политику загрузки из @load](docs/implementation.md#политика-загрузки-компонента-в-исходном-коде-adr-162). [Пример с выгрузкой после простоя](examples/working/text_tools/stats.lang)

[Рабочий пример отчёта по двум файлам](examples/working/telemetry_report.lang) [разбирает аргументы через `match args`](docs/implementation.md#образцы-последовательностей-adr-176), [читает файлы параллельно](docs/implementation.md#параллельное-чтение-файлов-adr-165) и вычисляет минимум и максимум через присваивание `match` полям структуры. [Запуск и правила присваивания](docs/implementation.md#присваивание-match-полям-и-элементам-коллекций-adr-163)

[Обработка ошибок конвейера](examples/working/result_pipeline.lang) показывает, как [обработать ошибку внутри `do -> Result`](docs/implementation.md#локальный-возврат-из-do-adr-180) и перейти к следующему аргументу. [Комбинаторы Result](docs/implementation.md#локальная-обработка-ошибок-конвейера-adr-164)

[Сумма квадратов положительных чисел](examples/working/list_pipeline.lang) показывает, как разобрать аргументы командной строки и обработать список через [`std.list`](docs/implementation.md#конвейеры-над-списками-adr-181).

[Накопительная сумма](examples/working/running_total.lang) сохраняет исходные числа и обновляет итоги через [индексное присваивание списку](docs/implementation.md#индексная-запись-и-конкатенация-списков-adr-184).

[Подсчёт частот](examples/working/frequencies.lang) использует [словарь из std.collections](docs/implementation.md#словари-и-множества-adr-185) и выводит слова в порядке ключей.

[Коды HTTP](examples/working/status_codes.lang) используют [литерал словаря](docs/implementation.md#литералы-словарей-adr-186) с выводом типов ключей и значений.

[Плейлист с восстановлением](examples/working/playlist.lang) показывает, как сохранить список перед редактированием. [Копирование при записи](docs/implementation.md#копирование-списка-при-записи-adr-183) сохраняет прежнее содержимое для повторных откатов.

[Средний балл](examples/working/scores.lang) показывает [вычисление значений через `do` и `if/elif/else`](docs/implementation.md#блоки-if-и-do-со-значением-adr-179).

[Дни недели](examples/working/week.lang) демонстрируют [вложенный разбор аргументов и срезы массива](docs/implementation.md#вложенные-образцы-и-срезы-массивов-adr-178).

[Объединение аргументов](examples/working/join_args.lang) показывает обход [заимствованного остатка `*rest`](docs/implementation.md#заимствованный-остаток-последовательности-adr-177) без промежуточного списка.

[Размеры двух файлов](examples/working/file_sizes.lang) показывают, как вычислять выражения и обрабатывать ошибки внутри `spawn`. [Правила для задач](docs/implementation.md#выражения-в-задачах-adr-174)

[Параллельный подсчёт простых чисел](examples/working/parallel_primes.lang) запускает две пользовательские функции через `tasks.scope`. [Запуск и правила передачи данных](docs/implementation.md#вычислительные-задачи-adr-166)

[Вывод заметки с необязательной подписью](examples/working/show_note.lang) показывает [отдельную обработку ошибок каждой задачи](docs/implementation.md#ошибки-отдельных-задач-adr-171) в одной группе чтения файлов.

> **Простые задачи должны решаться просто, сложные — выразительно, а низкоуровневые — контролируемо. Во всех случаях язык должен оставаться безопасным, предсказуемым и объяснимым.**

Сначала проектируется формальное семантическое ядро. Внешняя форма спроектирована в [Syntax 1.0](docs/syntax.md): значимые отступы, function, val/var, тип после имени, словесная логика, квадратные generics, postfix ? и необязательный атрибут @entry для явной точки входа. Целевая грамматика проверяется на конечном корпусе примеров; компилятор и формальная семантика ещё разрабатываются.

## Документация

| Документ | Назначение |
|---|---|
| [Vision](docs/vision.md) | Философия и границы проекта |
| [Requirements](docs/requirements.md) | Свод согласованных требований с уточнениями по итогам исследования |
| [Language Specification](docs/language-specification.md) | Каркас нормативной семантики |
| [Syntax 1.0](docs/syntax.md) | Итоговая внешняя грамматика и примеры |
| [Syntax Coverage](docs/syntax-coverage.md) | Связь с требованиями и воспроизводимость проверки |
| [Аудит Syntax 1.0](docs/research/syntax-validation-audit.md), [итерация 2](docs/research/syntax-audit-round2.md), [итерация 3](docs/research/syntax-audit-round3.md), [итерация 4](docs/research/syntax-audit-round4.md), [итерация 5](docs/research/syntax-audit-round5.md), [итерация 6](docs/research/syntax-audit-round6.md), [итерация 7](docs/research/syntax-audit-round7.md), [итерация 8](docs/research/syntax-audit-round8.md), [итерация 9](docs/research/syntax-audit-round9.md), [итерация 10](docs/research/syntax-audit-round10.md), [итерация 11](docs/research/syntax-audit-round11.md), [итерация 12](docs/research/syntax-audit-round12.md), [итерация 13](docs/research/syntax-audit-round13.md), [итерация 14](docs/research/syntax-audit-round14.md), [итерация 15](docs/research/syntax-audit-round15.md), [итерация 16](docs/research/syntax-audit-round16.md), [итерация 17](docs/research/syntax-audit-round17.md), [итерация 18](docs/research/syntax-audit-round18.md), [итерация 19](docs/research/syntax-audit-round19.md), [итерация 20](docs/research/syntax-audit-round20.md), [итерация 21](docs/research/syntax-audit-round21.md), [итерация 22](docs/research/syntax-audit-round22.md), [итерация 23](docs/research/syntax-audit-round23.md), [итерация 24](docs/research/syntax-audit-round24.md), [итерация 25](docs/research/syntax-audit-round25.md), [итерация 26](docs/research/syntax-audit-round26.md), [итерация 27](docs/research/syntax-audit-round27.md), [итерация 28](docs/research/syntax-audit-round28.md), [итерация 29](docs/research/syntax-audit-round29.md), [итерация 30](docs/research/syntax-audit-round30.md), [итерация 31](docs/research/syntax-audit-round31.md), [итерация 32](docs/research/syntax-audit-round32.md), [итерация 33](docs/research/syntax-audit-round33.md), [итерация 34](docs/research/syntax-audit-round34.md), [итерация 35](docs/research/syntax-audit-round35.md), [итерация 36](docs/research/syntax-audit-round36.md), [итерация 37](docs/research/syntax-audit-round37.md), [итерация 38](docs/research/syntax-audit-round38.md), [итерация 39](docs/research/syntax-audit-round39.md), [итерация 40](docs/research/syntax-audit-round40.md), [итерация 41](docs/research/syntax-audit-round41.md), [итерация 42](docs/research/syntax-audit-round42.md), [итерация 43](docs/research/syntax-audit-round43.md), [итерация 44](docs/research/syntax-audit-round44.md), [итерация 45](docs/research/syntax-audit-round45.md), [итерация 46](docs/research/syntax-audit-round46.md), [итерация 47](docs/research/syntax-audit-round47.md), [итерация 48](docs/research/syntax-audit-round48.md), [итерация 49](docs/research/syntax-audit-round49.md), [итерация 50](docs/research/syntax-audit-round50.md), [итерация 51](docs/research/syntax-audit-round51.md), [итерация 52](docs/research/syntax-audit-round52.md), [итерация 53](docs/research/syntax-audit-round53.md), [итерация 54](docs/research/syntax-audit-round54.md), [итерация 55](docs/research/syntax-audit-round55.md), [итерация 56](docs/research/syntax-audit-round56.md) | Проверка против исследованных жалоб, контрпримеры и единый стиль имён |
| [Примеры](examples/README.md) | Демонстрационные консольные программы с аргументами и ожидаемыми результатами |
| [Type System](docs/type-system.md) | Типы, арифметика, generics, контракты |
| [Memory Model](docs/memory-model.md) | Владение, размещение и освобождение ресурсов |
| [Execution Model](docs/execution-model.md) | Вычисления, ошибки, конкурентность и жизненный цикл кода |
| [Compiler Architecture](docs/compiler-architecture.md) | IR, LLVM, инкрементальность, кеш, инструментарий |
| [Research](docs/research.md) | Методология, реестр свидетельств и результаты первого этапа |
| [ADR](docs/adr.md) | Реестр принятых решений и их последствий |
| [Roadmap](ROADMAP.md) | Этапы разработки и критерии готовности |
| [Benchmarks](docs/benchmarks.md) | Метрики и сценарии проверки |
| [Open Questions](docs/open-questions.md) | Нерешённые вопросы и исследовательские риски |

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
./research/final_syntax/run-check.sh --repl-status examples/number_stats.lang
./research/final_syntax/run-check.sh --lint-names examples/number_stats.lang
./research/final_syntax/run-check.sh --doc-map examples/number_stats.lang
./research/final_syntax/run-check.sh --scope-map examples/number_stats.lang
~~~

Контекстные стресс-тесты проверяют одни и те же выражения в нескольких областях вычисления; линтер не меняет идентификаторы и не делает стиль ошибкой синтаксиса. Затенение не предупреждение; информационный отчёт по запросу: ./research/final_syntax/run-check.sh --lint-names --show-shadowing <file>. Профиль Unicode зафиксирован в компактной таблице официальных данных; для сравнения хостов можно запустить PYTHON=python3.12 ./research/final_syntax/run-check.sh --unicode. В обычном запуске не загружаются исходные UCD-файлы. Для быстрой исследовательской проверки явных файлов: ./research/final_syntax/run-check.sh --engine deterministic examples/number_stats.lang; по умолчанию сохраняется независимый Earley-эталон. Проверка --repl-status сообщает структурное состояние перед интерактивным выполнением и формы ожидаемых токенов языка при ошибке разбора (JSON, программы не запускаются). --scope-map выводит лексические группы деклараций, sites всех альтернатив, связи, области и отложенные рёбра внешнего поиска (информационный JSON, не HIR resolver). Полная проверка включает более длительный дифференциальный и воспроизводимый генеративный аудит комбинаций и одношаговых изменений.

## Правила работы

- Утверждённые требования меняются только после согласования; гипотезы проверяются экспериментами.
- Документы не являются завершённой формальной спецификацией: неформализованные положения не выдаются за доказанные гарантии.
- Не вводить новый механизм языка без обоснования, если существующие примитивы или библиотека решают ту же задачу.
- Безопасность, корректность и предсказуемость предшествуют оптимизациям.
- Лимиты кеша, минимизация дисковых записей и работающая базовая инкрементальность — требования первого прототипа.
- Сложность раскрывается постепенно: простая программа без обязательного проекта, сложные механизмы доступны по необходимости, без изменения семантики.
