# Syntrel

[![CI](https://github.com/ASlava12/Syntrel/actions/workflows/ci.yml/badge.svg)](https://github.com/ASlava12/Syntrel/actions/workflows/ci.yml)

Syntrel — язык со статической типизацией, отступами и выводом типов. Программу можно запустить как скрипт, исследовать в REPL и собрать в отдельный исполняемый файл через LLVM. Расширение файлов — `.lsyn`.

```text
val temperatures = [-3, 0, 4, -1]
var days = 0
for temperature in temperatures:
    if temperature < 0:
        days += 1
console.write_line(f"Дней с морозом: {days}")?
```

Эта программа выведет `Дней с морозом: 2`. В [первом проекте](docs/tutorial/first-project.md) вы добавите ввод из терминала, обработку ошибок и три теста.

**Состояние проекта** — исследовательский прототип 0.3.2 в активной разработке. Подходит для обучения и контролируемых пилотов. Интерфейсы и форматы ещё меняются. [Что работает и где границы](ROADMAP.md) · [Изменения](CHANGELOG.md)

## 1. Получите компилятор

**Если вам передали готовый SDK** для вашей системы и архитектуры, откройте инструкцию в комплекте. Для установки нужны Python 3, файл `package-sdk.py` и архив `sdk.tar.gz` из доверенного источника. В терминале из папки с этими файлами выполните команды ниже, подставив контрольную сумму архива `sdk.tar.gz` из инструкции.

```sh
python3 package-sdk.py --install sdk.tar.gz --sha256 СУММА_SHA256 "$HOME/.syntrel"
export PATH="$HOME/.syntrel/current/bin:$PATH"
syntrel --help
```

Команда переключает текущую установку в `$HOME/.syntrel`. Повторяйте `export` в каждом новом терминале. Переходите к [шагу 2](#2-запустите-пример). Для сборки программ понадобится системный компилятор C++.

**Сборка из исходников**

Скачайте репозиторий с исходниками и примерами. Для этого понадобится Git.

```sh
git clone https://github.com/ASlava12/Syntrel.git
cd Syntrel
```

Если компилятор уже установлен, выполните `syntrel --help`. Видите в списке `syntrel init`? Переходите к шагу 2. Если команды нет, соберите текущую версию из исходников.

Для сборки нужны CMake 3.24+, компилятор C++20 и LLVM 23.1 с поддержкой AArch64 и X86. Для проверок нужен Python 3.

**macOS с Homebrew**. Потребуются инструменты разработчика Apple. Если команда `xcode-select -p` сообщает об их отсутствии, выполните `xcode-select --install` и дождитесь установки.

```sh
brew install cmake llvm
export PATH="$(brew --prefix llvm)/bin:$PATH"
llvm-config --version
```

**Linux**. Если LLVM 23 уже установлен из пакетов дистрибутива, укажите путь к его инструментам. Для сборки с нуля на Ubuntu смотрите [зависимости и настройку LLVM](compiler/tests/linux-sdk-builder.Dockerfile).

```sh
export PATH="/usr/lib/llvm-23/bin:$PATH"
llvm-config --version
```

**Сборка на обеих системах**. Убедитесь, что `llvm-config --version` показывает 23.1.x. На Linux с GCC замените `clang++` в команде ниже на `g++`.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER=clang++ -DLLVM_DIR="$(llvm-config --cmakedir)"
cmake --build build --target syntrel --parallel 4
export PATH="$PWD/build/compiler:$PATH"
syntrel --version
```

Путь действует в текущем терминале. В новом окне повторите последнюю команду `export` из корня репозитория. Если у вас есть готовый архив SDK для вашей платформы, можно [установить его без сборки компилятора](docs/implementation.md#установка-sdk-из-архива-adr-607).

## 2. Запустите пример

Если у вас установлен SDK, учебник и примеры уже есть в папке `share/syntrel/tutorial` внутри установки. Например, для установки в `$HOME/.syntrel` выполните

```sh
course="$HOME/.syntrel/current/share/syntrel/tutorial"
work=$(mktemp -d "$HOME/syntrel-course.XXXXXX")
cp "$course/examples/hello.lsyn" "$work/"
syntrel check "$work/hello.lsyn"
syntrel start "$work/hello.lsyn"
```

Меняйте свою копию `$work/hello.lsyn`. При обновлении SDK проверяется целостность всех файлов установки, включая примеры. Откройте `$course/README.md`, чтобы пройти курс без подключения к сети. Ссылки из дополнительных заметок на исходники компилятора и скрипты измерений ведут на GitHub.

Если вы собрали компилятор из исходников, из корня репозитория выполните

```sh
syntrel check docs/tutorial/examples/hello.lsyn
syntrel start docs/tutorial/examples/hello.lsyn
```

`syntrel check` проверяет код, а `syntrel start` печатает `Привет, Мир!`. Замените `"Мир"` на своё имя в рабочем файле и повторите запуск.

Чтобы создать свою программу в новой папке, выполните

```sh
syntrel init "$HOME/my-syntrel"
syntrel start "$HOME/my-syntrel"
```

Откройте `$HOME/my-syntrel/main.lsyn` и поменяйте `World` на своё имя. Если уже находитесь в папке для нового проекта, достаточно `syntrel init` и `syntrel start`. Команда `init` сохраняет существующие файлы.

### Попробуйте язык без файла

Запустите `syntrel repl` в терминале. В открывшейся консоли введите по одной строке.

```text
:help [10, 20].get
[10, 20].get(1)
[10, 20].get(2)
:quit
```

Первая строка покажет тип результата `Option[Int]`. Индексы начинаются с нуля, поэтому по индексу `1` вы получите `Some` со значением `20`, а по индексу `2` — `None`. В учебнике можно подробнее узнать [о методах списка](docs/tutorial/README.md#как-узнать-что-вернёт-метод-списка) и [требованиях интерфейсов](docs/tutorial/README.md#как-узнать-требования-интерфейса).

## 3. Пройдите практикум

| Шаг | Что сделать | Результат |
|---|---|---|
| 1 | [Написать первую утилиту](docs/tutorial/first-project.md) | Своя программа от одного файла до тестов и бинарника |
| 2 | [Пройти девять уроков](docs/tutorial/README.md) | Обработка измерений из аргументов и файлов, CSV, JSON, параллельность |
| 3 | [Решить упражнения](docs/tutorial/exercises.md) | Практика с контрактами, коллекциями и ошибками |
| 4 | [Выбрать пример](examples/README.md) | Чтение и изменение работающего кода |

Готовую версию первой программы можно проверить сразу

```sh
cd docs/tutorial/examples/weather
syntrel start . -3 0 4 -1
syntrel test
syntrel build . weather-app
./weather-app -3 0 4 -1
```

## Как найти готовую реализацию

```sh
syntrel find base64
syntrel find std.list sorted
syntrel find Map.put
syntrel find Option.map
syntrel find coap
syntrel find "посчитать частоту слов"
syntrel find --example "удалить дубликаты из списка"
```

Команда работает локально. Для функции или метода можно скопировать строку импорта в программу. Например, `Map.put` потребует `from std.collections import Map`. Методы ядра с пометкой `core` доступны сразу. Результат `profile` указывает на пример в каталоге `examples` репозитория или под `share/syntrel` в установленном SDK. Рядом приведены поддерживаемые операции и ограничения.

Если у результата есть пример, команда `syntrel find --example` с полным именем выводит готовую программу. Например, `syntrel find --example std.collections.unique` показывает, как убрать повторы с сохранением порядка. [Исходники примеров](examples/recipes) входят в сборку CLI.

## Как проверить контракт функции

Из корня репозитория выполните `syntrel prove docs/tutorial/examples/numbers.lsyn clamp`.
Экспериментальная команда проверяет границы результата для всех допустимых
входов этой функции. Используются обычные `requires` и `ensures`. Если
контракт нарушен, команда показывает контрпример. Если метод неприменим,
вы получите `E_PROOF_UNKNOWN`. [Возможности и ограничения](docs/implementation.md#проверка-скалярных-контрактов-adr-927).

Для фиксированного заголовка с `@derive(BinaryHeader)` укажите имя структуры.
Например, `syntrel prove examples/edge/http/http2/frame.lsyn Header`
проверяет девятибайтовый заголовок HTTP/2. [Что именно проверяется](docs/implementation.md#проверка-формата-по-имени-структуры-adr-982).
Замените `Header` на `Wire`, чтобы [проверить кадр с телом](docs/implementation.md#проверка-кадра-с-телом-adr-985).

Чтобы проверять контракт по мере редактирования, запустите
`syntrel prove --session docs/tutorial/examples/numbers.lsyn clamp`.
Сохраните изменения и нажмите Enter. Команда `:changes` покажет причины
повторной проверки, а `:quit` завершит
[сессию](docs/implementation.md#повторная-проверка-контрактов-в-памяти-adr-1027).
Кэш остаётся в памяти процесса.

## Как оценить бюджет функции

Команда `step-bound` оценивает число шагов и глубину вызовов без запуска программы.

```sh
syntrel step-bound docs/tutorial/examples/numbers.lsyn clamp
syntrel run --steps 15 docs/tutorial/examples/numbers.lsyn clamp 12 0 10
```

Для этой версии `clamp` первая команда даёт верхнюю границу в 15 шагов
и глубину 1. Вторая запускает функцию с этим бюджетом и выводит `10`.
Для функций с циклами оценка может зависеть от [аргументов вызывающего кода](docs/implementation.md#границы-аргументов-при-прямом-вызове-adr-1147).
Если оценка невозможна, компилятор укажет на проблемный участок кода.
[Как считаются шаги и где есть ограничения](docs/implementation.md#верхняя-граница-шагов-функции-adr-1134).

## Как найти дорогую операцию с данными

```sh
syntrel check --data-cost docs/tutorial/examples/data_cost.lsyn
syntrel start --data-cost docs/tutorial/examples/data_cost.lsyn
syntrel start-jit --data-cost docs/tutorial/examples/data_cost.lsyn
```

Первая команда показывает, где может понадобиться копия списка, без
запуска программы. Она также отмечает [повторное копирование в циклах](docs/tutorial/README.md#как-найти-повторное-копирование-в-цикле).
Если старый список читается внутри функции, план
может показать и вызов, и строку чтения. Ту же подсказку можно увидеть
при исчерпании бюджета списка. Вторая команда выводит в stderr
затраты в логических байтах. Для [вызовов стандартной библиотеки](docs/tutorial/README.md#как-различить-затраты-двух-вызовов-одной-функции)
видны строка вызова и операция внутри библиотеки. Третья команда показывает
[затраты по строкам при нативном запуске через JIT](docs/tutorial/README.md#как-сравнить-интерпретатор-и-jit).
Для списков, срезов и больших массивов видно, сколько новых буферов
потребовалось и сколько байт старых элементов пришлось скопировать.
Для Text и Bytes отчёт [различает копии и общие данные](docs/tutorial/README.md#как-отличить-копирование-строки-от-общего-буфера).
При ошибке индексации, вставки или удаления `start`, `start-jit` и приложение
`build` показывают индекс и длину без дополнительных флагов. Если ошибка
возникла в параллельной задаче, `--trace` покажет и место её вызова.
При исчерпании `--list-work-bytes` сообщение показывает цену операции и остаток бюджета в логических байтах.
Если для обновления нужно сохранить прежний список, подсказка укажет на найденное чтение, в том числе внутри вызываемой функции.
Когда другой список хранит прежнее значение, `check --data-cost` может показать и вызов функции, и строку, где она вложила аргумент в результат.
[Пример с условием](docs/tutorial/README.md#как-ветвление-меняет-стоимость-append) показывает, почему один и тот же `append` может потребовать 40 или 152 логических байта.
После запуска [профиль](docs/tutorial/README.md#как-увидеть-причину-копирования-в-профиле) группирует вызовы на одной строке по причине копирования и показывает связанные строки кода.
При `detach nonlocal` можно перейти от обновления списка к вызову, который его вернул, и к строке `return` в простой функции.
Если список передан через параметр, [профиль разделяет расходы по вызовам](docs/tutorial/README.md#как-сравнить-два-вызова-с-разными-списками).
Если функции передают список дальше, [план показывает цепочку вызовов](docs/tutorial/README.md#как-проследить-передачу-списка), а профиль разделяет расходы внешних вызовов.
При отказе по бюджету `argument passed here` указывает на вызов, передавший список через обёртки. Для просмотра промежуточных вызовов добавьте `--trace`.
Если в вызове [несколько списков](docs/tutorial/README.md#как-найти-нужный-аргумент), подсказка выделяет конкретный список, а профиль показывает расходы каждого аргумента отдельно.
Для [самостоятельного приложения](docs/tutorial/README.md#как-измерить-затраты-собранного-приложения)
используйте `syntrel build --data-cost`. [Как найти и устранить лишнюю копию](docs/tutorial/README.md#как-найти-лишнюю-копию-списка).

## Как посмотреть историю агента

[Пример на Syntrel](examples/ui/transcript.lsyn) читает по одному сообщению
JSON на строку. Из корня репозитория выполните

```sh
syntrel start examples/ui/transcript.lsyn < examples/ui/messages.jsonl > history.html
```

Откройте `history.html` в браузере. Введите `Option` и раскройте подробности
ответа. Страница работает без сервера. [Как собрать свою страницу через
`std.ui`](docs/tutorial/README.md#как-открыть-историю-агента-в-браузере).

## Как запустить локальный диалог

```sh
syntrel build examples/ui/dialog.lsyn dialog
./dialog
```

Откройте напечатанный адрес `http://127.0.0.1:…` в браузере.
По умолчанию программа показывает размер сообщения в байтах UTF-8.
Для подключения своего обработчика см. [пример обмена через stdin и
stdout](docs/tutorial/README.md#как-отправлять-сообщения-в-локальный-процесс).
Используйте диалог на доверенной машине. Все вкладки видят общую историю,
другие локальные процессы тоже могут обращаться к приложению.

Для потокового чтения из своей программы используйте
[`std.child.start`](docs/tutorial/README.md#как-читать-ответ-до-завершения-процесса).
При выходе из блока `with` работающий процесс будет остановлен.
В режиме `--worker` диалог показывает ответ по мере поступления.
Кнопка «Остановить» завершает процесс и оставляет полученный текст в истории.

## Куда дальше

- [Карта документации](docs/README.md) и [справочник по возможностям](docs/guide.md).
- [Приложения для Linux и роутеров](examples/portable/README.md#статическое-приложение-для-linux) — статическая сборка для 13 архитектур Linux через `syntrel build --target`.
- [Приложения для macOS](examples/portable/README.md#приложения-для-macos) — один исполняемый файл для Apple Silicon и Intel через `syntrel build --target macos-universal`.
- [Приложение Android на Kotlin](examples/portable/README.md#приложение-android-на-kotlin) — сборка AAR и вызов функций из Kotlin и Java.
- [Приложение iOS на SwiftUI](examples/portable/README.md#приложение-ios-на-swiftui) — сборка XCFramework, вызов из Swift и обработка переполнения.
- [Консольные программы Windows](examples/portable/README.md#консольное-приложение-для-windows) — сборка .exe для x64, ARM64 и x86, [файлы и stdin](examples/portable/README.md#копирование-файлов-в-windows), [журнал KV](examples/portable/README.md#журнал-kv-в-windows), [TCP и Edge](examples/portable/README.md#локальный-http-в-windows).
- [Консольные программы Android](examples/portable/README.md#консольное-приложение-для-android) — сборка через Android NDK для ARM64, ARMv7, x64 и x86.
- [Приложения для OpenBSD x64](examples/portable/README.md#приложения-для-openbsd-x64) — сборка и совместный запуск Edge и HTTP-клиента Syntrel.
- [WebAssembly для JavaScript и WASI](examples/portable/README.md#webassembly-для-javascript-и-wasi) — вызов функции из Node.js и запуск через Wasmtime.
- [Объекты для illumos и Solaris x64](examples/portable/README.md#illumos-и-solaris-x64) — вызов из C и проверка HTTP/2 в OmniOS.
- [AIX на PowerPC 64](examples/portable/README.md#aix-на-powerpc-64) — выпуск XCOFF64 и проверка машинного кода на POWER7 в QEMU.
- [Сборка для Plan 9](examples/portable/README.md#сборка-для-plan-9) — исполняемые файлы для AMD64, 386 и ARMv7.
- [Вызов Syntrel из C на BSD](examples/portable/README.md#объекты-для-bsd) — 15 профилей и проверка разбора WebSocket в OpenBSD x64.
- [Одна функция для пяти ОС](examples/portable/README.md) — сборка объектов для macOS, Windows, Linux, Android и iOS и вызов из C.
- [KV](examples/kv/README.md) — локальное хранилище с журналом, контрольными точками и TCP-сервером.
- [Edge](examples/edge/README.md) — экспериментальный веб-сервер с маршрутизацией и обновлением конфигурации.
- [Устройство компилятора](docs/compiler-architecture.md), [принятые решения](docs/adr.md) и [правила работы](docs/guide.md#правила-работы).

Для полного набора тестов вернитесь в корень репозитория и выполните

```sh
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure --parallel 4
```

В CI результаты тестов в основной ветке публикуются отдельно от статуса сборки. Для стабильного релиза прохождение тестов обязательно.
